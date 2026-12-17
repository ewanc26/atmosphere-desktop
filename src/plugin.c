/* Plugins: the loader and the protocol 1 host (plugin.h, docs/plugins.md).
 *
 * Each event starts a fresh plugin process: the request is written as one JSON line,
 * stdin is closed, one reply line is read from stdout, and the process must then exit
 * with status 0 within the same deadline. Any other outcome disables the plugin for the
 * rest of the session. The child gets an empty environment (PATH only) and only its
 * own stdin and stdout, so nothing of the daemon's (tokens, the bus, the keyring) is
 * inherited. */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <glib.h>
#include <json-glib/json-glib.h>

#include <wolfram/syntax.h>

#include "am-error.h"
#include "plugin.h"
#include "search.h"

#define MANIFEST_SUFFIX ".json"

/* The hooks a manifest lists, as bits. */
#define HOOK_NOTIFICATION (1u << 0)
#define HOOK_SEARCH (1u << 1)
#define HOOK_POST (1u << 2)

typedef struct
{
  gchar *name;
  gchar *path;
  guint hooks;            /* HOOK_* the manifest lists */
  gboolean disabled;      /* failed once: not asked again this session */
} AmPluginEntry;

struct _AmPlugins
{
  GPtrArray *entries;     /* AmPluginEntry *, in config order */
  guint timeout_ms;
  GMutex lock;            /* one hook at a time: the notification poll and the search share plugins */
};

static void
entry_free (gpointer data)
{
  AmPluginEntry *entry = data;

  if (entry == NULL)
    return;
  g_free (entry->name);
  g_free (entry->path);
  g_free (entry);
}

/* ----- the loader ------------------------------------------------------- */

gchar *
am_plugins_default_dir (void)
{
  return g_build_filename (g_get_user_data_dir (), "atmosphere-desktop", "plugins", NULL);
}

GStrv
am_plugins_enabled (GVariant *config)
{
  GVariant *value = NULL;
  GPtrArray *names = g_ptr_array_new ();
  gsize i;

  if (config != NULL)
    value = g_variant_lookup_value (config, "plugins", NULL);
  /* A config read from JSON holds the list as "av" (json_gvariant_deserialize makes every
   * array untyped), not "as": so each item is unboxed and the strings are taken from it. */
  if (value != NULL && g_variant_is_of_type (value, G_VARIANT_TYPE_ARRAY))
    for (i = 0; i < g_variant_n_children (value); i++)
      {
        GVariant *child = g_variant_get_child_value (value, i);
        GVariant *item = g_variant_is_of_type (child, G_VARIANT_TYPE_VARIANT)
          ? g_variant_get_variant (child) : g_variant_ref (child);

        if (g_variant_is_of_type (item, G_VARIANT_TYPE_STRING))
          g_ptr_array_add (names, g_strdup (g_variant_get_string (item, NULL)));
        g_variant_unref (item);
        g_variant_unref (child);
      }
  if (value != NULL)
    g_variant_unref (value);
  g_ptr_array_add (names, NULL);
  return (GStrv) g_ptr_array_free (names, FALSE);
}

/* A plain file name: letters, digits, '-', '_' and '.', not starting with '.', so it
 * can only name a file directly in the plugins directory. */
static gboolean
valid_name (const gchar *name)
{
  const gchar *p;

  if (name == NULL || *name == '\0' || *name == '.' || strstr (name, "..") != NULL)
    return FALSE;
  for (p = name; *p != '\0'; p++)
    if (!g_ascii_isalnum (*p) && *p != '-' && *p != '_' && *p != '.')
      return FALSE;
  return TRUE;
}

/* TRUE if the real location of path is inside the real location of dir. */
static gboolean
resolves_inside (const gchar *dir, const gchar *path)
{
  gchar *real_dir = realpath (dir, NULL);
  gchar *real_path = realpath (path, NULL);
  gboolean inside = FALSE;

  if (real_dir != NULL && real_path != NULL)
    {
      gsize n = strlen (real_dir);

      inside = strncmp (real_path, real_dir, n) == 0 && real_path[n] == '/';
    }
  free (real_dir);
  free (real_path);
  return inside;
}

/* A regular file the plugin may be run or read from: not a symlink out of dir, not
 * group- or world-writable, and executable when executable is set. */
static gboolean
check_file (const gchar *dir, const gchar *path, gboolean executable, GError **error)
{
  struct stat link_st, st;
  gchar *base = g_path_get_basename (path);
  gboolean ok = FALSE;

  if (lstat (path, &link_st) != 0)
    g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s is missing", base);
  else if (S_ISLNK (link_st.st_mode) && !resolves_inside (dir, path))
    g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s is a symbolic link out of the plugins directory", base);
  else if (stat (path, &st) != 0)
    g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s cannot be read", base);
  else if (!S_ISREG (st.st_mode))
    g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s is not a regular file", base);
  else if (st.st_mode & (S_IWGRP | S_IWOTH))
    g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s is group- or world-writable", base);
  else if (executable && !(st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
    g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s is not executable", base);
  else
    ok = TRUE;

  g_free (base);
  return ok;
}

static gboolean
is_protocol_one (JsonNode *node)
{
  return node != NULL && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_INT64 &&
         json_node_get_int (node) == AM_PLUGIN_PROTOCOL;
}

/* Reads the manifest of name: it must name the plugin, declare protocol 1 and list
 * its hooks. Hooks this host does not know are ignored; so are other fields. */
static gboolean
read_manifest (const gchar *path, const gchar *name, guint *hooks_out, GError **error)
{
  gchar *contents = NULL;
  gsize len = 0;
  JsonParser *parser = NULL;
  JsonNode *root, *node;
  JsonObject *obj;
  JsonArray *hooks;
  gboolean ok = FALSE;
  guint i;

  *hooks_out = 0;
  if (!g_file_get_contents (path, &contents, &len, error))
    return FALSE;
  if (len > AM_PLUGIN_MANIFEST_MAX)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the manifest is larger than %d bytes", AM_PLUGIN_MANIFEST_MAX);
      goto out;
    }
  parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, contents, (gssize) len, error))
    goto out;
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the manifest is not a JSON object");
      goto out;
    }
  obj = json_node_get_object (root);
  node = json_object_get_member (obj, "name");
  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) || json_node_get_value_type (node) != G_TYPE_STRING ||
      strcmp (json_node_get_string (node), name) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the manifest does not name the plugin %s", name);
      goto out;
    }
  if (!is_protocol_one (json_object_get_member (obj, "protocol")))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "unsupported protocol version (only %d)", AM_PLUGIN_PROTOCOL);
      goto out;
    }
  node = json_object_get_member (obj, "hooks");
  if (node == NULL || !JSON_NODE_HOLDS_ARRAY (node))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the manifest has no hooks list");
      goto out;
    }
  hooks = json_node_get_array (node);
  for (i = 0; i < json_array_get_length (hooks); i++)
    {
      JsonNode *hook = json_array_get_element (hooks, i);
      const gchar *hook_name;

      if (hook == NULL || !JSON_NODE_HOLDS_VALUE (hook) || json_node_get_value_type (hook) != G_TYPE_STRING)
        continue;
      hook_name = json_node_get_string (hook);
      if (strcmp (hook_name, AM_PLUGIN_HOOK_NOTIFICATION) == 0)
        *hooks_out |= HOOK_NOTIFICATION;
      else if (strcmp (hook_name, AM_PLUGIN_HOOK_SEARCH) == 0)
        *hooks_out |= HOOK_SEARCH;
      else if (strcmp (hook_name, AM_PLUGIN_HOOK_POST) == 0)
        *hooks_out |= HOOK_POST;
    }
  ok = TRUE;

out:
  if (parser != NULL)
    g_object_unref (parser);
  g_free (contents);
  return ok;
}

static AmPluginEntry *
load_entry (const gchar *dir, const gchar *name, GError **error)
{
  gchar *path, *manifest;
  AmPluginEntry *entry = NULL;
  guint hooks = 0;

  if (!valid_name (name))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "not a plugin file name");
      return NULL;
    }
  path = g_build_filename (dir, name, NULL);
  manifest = g_strconcat (path, MANIFEST_SUFFIX, NULL);
  if (check_file (dir, path, TRUE, error) && check_file (dir, manifest, FALSE, error) &&
      read_manifest (manifest, name, &hooks, error))
    {
      entry = g_new0 (AmPluginEntry, 1);
      entry->name = g_strdup (name);
      entry->path = g_strdup (path);
      entry->hooks = hooks;
    }
  g_free (manifest);
  g_free (path);
  return entry;
}

gboolean
am_plugin_name_valid (const gchar *name)
{
  return valid_name (name);
}

gboolean
am_plugins_has (const gchar *dir, const gchar *name)
{
  gchar *path, *manifest;
  gboolean found;

  if (!valid_name (name))
    return FALSE;
  path = g_build_filename (dir, name, NULL);
  manifest = g_strconcat (path, MANIFEST_SUFFIX, NULL);
  found = g_file_test (path, G_FILE_TEST_EXISTS) && g_file_test (manifest, G_FILE_TEST_EXISTS);
  g_free (manifest);
  g_free (path);
  return found;
}

void
am_plugin_info_free (gpointer data)
{
  AmPluginInfo *info = data;

  if (info == NULL)
    return;
  g_free (info->file);
  g_free (info->name);
  g_free (info->hooks);
  g_free (info->refusal);
  g_free (info);
}

/* The manifest's name and protocol, for display. Only parsed: nothing in it is trusted. */
static void
read_summary (const gchar *manifest, AmPluginInfo *info)
{
  gchar *contents = NULL;
  gsize len = 0;
  JsonParser *parser;
  JsonNode *root, *node;

  if (!g_file_get_contents (manifest, &contents, &len, NULL) || len > AM_PLUGIN_MANIFEST_MAX)
    {
      g_free (contents);
      return;
    }
  parser = json_parser_new ();
  if (json_parser_load_from_data (parser, contents, (gssize) len, NULL))
    {
      root = json_parser_get_root (parser);
      if (root != NULL && JSON_NODE_HOLDS_OBJECT (root))
        {
          node = json_object_get_member (json_node_get_object (root), "name");
          if (node != NULL && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_STRING)
            {
              g_free (info->name);
              info->name = g_strdup (json_node_get_string (node));
            }
          node = json_object_get_member (json_node_get_object (root), "protocol");
          if (node != NULL && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_INT64)
            info->protocol = (gint) json_node_get_int (node);
        }
    }
  g_object_unref (parser);
  g_free (contents);
}

static gchar *
hook_names (guint hooks)
{
  GString *out = g_string_new (NULL);
  const gchar *names[] = { AM_PLUGIN_HOOK_NOTIFICATION, AM_PLUGIN_HOOK_SEARCH, AM_PLUGIN_HOOK_POST };
  guint bits[] = { HOOK_NOTIFICATION, HOOK_SEARCH, HOOK_POST };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (names); i++)
    if (hooks & bits[i])
      {
        if (out->len > 0)
          g_string_append (out, ", ");
        g_string_append (out, names[i]);
      }
  return g_string_free (out, FALSE);
}

static AmPluginInfo *
inspect_one (const gchar *dir, const gchar *stem)
{
  AmPluginInfo *info = g_new0 (AmPluginInfo, 1);
  gchar *path = g_build_filename (dir, stem, NULL);
  gchar *manifest = g_strconcat (path, MANIFEST_SUFFIX, NULL);
  GError *error = NULL;
  guint hooks = 0;

  info->file = g_strdup (stem);
  info->name = g_strdup (stem);
  info->protocol = -1;
  info->hooks = g_strdup ("");
  if (!valid_name (stem))
    info->refusal = g_strdup ("not a plugin file name");
  else
    {
      read_summary (manifest, info);
      if (!check_file (dir, path, TRUE, &error) || !check_file (dir, manifest, FALSE, &error) ||
          !read_manifest (manifest, stem, &hooks, &error))
        {
          info->refusal = g_strdup (error->message);
          g_clear_error (&error);
        }
      else
        {
          g_free (info->hooks);
          info->hooks = hook_names (hooks);
        }
    }
  g_free (manifest);
  g_free (path);
  return info;
}

static gint
compare_stems (gconstpointer a, gconstpointer b)
{
  return strcmp (*(gchar * const *) a, *(gchar * const *) b);
}

GPtrArray *
am_plugins_inspect (const gchar *dir)
{
  GPtrArray *infos = g_ptr_array_new_with_free_func (am_plugin_info_free);
  GPtrArray *stems = g_ptr_array_new_with_free_func (g_free);
  GDir *handle;
  const gchar *file;
  guint i;

  handle = g_dir_open (dir, 0, NULL);
  if (handle == NULL)
    {
      g_ptr_array_unref (stems);
      return infos;
    }
  while ((file = g_dir_read_name (handle)) != NULL)
    if (g_str_has_suffix (file, MANIFEST_SUFFIX))
      g_ptr_array_add (stems, g_strndup (file, strlen (file) - strlen (MANIFEST_SUFFIX)));
  g_dir_close (handle);

  g_ptr_array_sort (stems, compare_stems);
  for (i = 0; i < stems->len; i++)
    g_ptr_array_add (infos, inspect_one (dir, stems->pdata[i]));
  g_ptr_array_unref (stems);
  return infos;
}

static AmPluginEntry *
find_entry (const AmPlugins *plugins, const gchar *name)
{
  guint i;

  for (i = 0; i < plugins->entries->len; i++)
    {
      AmPluginEntry *entry = plugins->entries->pdata[i];

      if (g_strcmp0 (entry->name, name) == 0)
        return entry;
    }
  return NULL;
}

AmPlugins *
am_plugins_load (const gchar *dir, const gchar * const *enabled, guint timeout_ms)
{
  AmPlugins *plugins = g_new0 (AmPlugins, 1);
  guint i;

  plugins->entries = g_ptr_array_new_with_free_func (entry_free);
  plugins->timeout_ms = timeout_ms > 0 ? timeout_ms : AM_PLUGIN_TIMEOUT_MS;
  g_mutex_init (&plugins->lock);
  for (i = 0; enabled != NULL && enabled[i] != NULL; i++)
    {
      GError *error = NULL;
      AmPluginEntry *entry;

      if (find_entry (plugins, enabled[i]) != NULL)
        continue;
      entry = load_entry (dir, enabled[i], &error);
      if (entry == NULL)
        {
          g_message ("atmosphere-desktop: plugin %s not loaded: %s", enabled[i], error->message);
          g_error_free (error);
          continue;
        }
      g_ptr_array_add (plugins->entries, entry);
    }
  return plugins;
}

void
am_plugins_free (AmPlugins *plugins)
{
  if (plugins == NULL)
    return;
  g_mutex_clear (&plugins->lock);
  g_ptr_array_unref (plugins->entries);
  g_free (plugins);
}

guint
am_plugins_active (AmPlugins *plugins)
{
  guint i, n = 0;

  if (plugins == NULL)
    return 0;
  g_mutex_lock (&plugins->lock);
  for (i = 0; i < plugins->entries->len; i++)
    if (!((AmPluginEntry *) plugins->entries->pdata[i])->disabled)
      n++;
  g_mutex_unlock (&plugins->lock);
  return n;
}

gboolean
am_plugins_is_active (AmPlugins *plugins, const gchar *name)
{
  AmPluginEntry *entry;
  gboolean active;

  if (plugins == NULL)
    return FALSE;
  g_mutex_lock (&plugins->lock);
  entry = find_entry (plugins, name);
  active = entry != NULL && !entry->disabled;
  g_mutex_unlock (&plugins->lock);
  return active;
}

void
am_plugin_row_free (gpointer data)
{
  AmPluginRow *row = data;

  if (row == NULL)
    return;
  g_free (row->title);
  g_free (row->subtitle);
  g_free (row->uri);
  g_free (row);
}

/* ----- the protocol ----------------------------------------------------- */

/* Sets a string member, or null for NULL. */
static void
set_string_or_null (JsonObject *obj, const gchar *member, const gchar *value)
{
  if (value != NULL)
    json_object_set_string_member (obj, member, value);
  else
    json_object_set_null_member (obj, member);
}

/* Serialises obj (taken) as one JSON line with its newline. */
static gchar *
encode_line (JsonObject *obj)
{
  JsonNode *root = json_node_new (JSON_NODE_OBJECT);
  JsonGenerator *gen = json_generator_new ();
  gchar *data, *line;

  json_node_take_object (root, obj);
  json_generator_set_root (gen, root);
  data = json_generator_to_data (gen, NULL);
  line = g_strconcat (data, "\n", NULL);

  g_free (data);
  json_node_free (root);
  g_object_unref (gen);
  return line;
}

/* The request: one JSON object and a newline. Only these members are ever sent. */
static gchar *
encode_notification (const AmPluginNotification *notification)
{
  JsonObject *obj = json_object_new ();

  json_object_set_int_member (obj, "protocol", AM_PLUGIN_PROTOCOL);
  json_object_set_string_member (obj, "hook", AM_PLUGIN_HOOK_NOTIFICATION);
  set_string_or_null (obj, "kind", notification->kind);
  set_string_or_null (obj, "author", notification->author);
  set_string_or_null (obj, "text", notification->text);
  return encode_line (obj);
}

/* The request for the search hook: the query after the @ prefix, and nothing else. */
static gchar *
encode_search (const gchar *query)
{
  JsonObject *obj = json_object_new ();

  json_object_set_int_member (obj, "protocol", AM_PLUGIN_PROTOCOL);
  json_object_set_string_member (obj, "hook", AM_PLUGIN_HOOK_SEARCH);
  json_object_set_string_member (obj, "query", query);
  return encode_line (obj);
}

/* The request for the post hook: the kind, the record's text and its URI. Nothing else:
 * no DID of the session account, no token, no session. */
static gchar *
encode_post (const AmPluginPost *post)
{
  JsonObject *obj = json_object_new ();

  json_object_set_int_member (obj, "protocol", AM_PLUGIN_PROTOCOL);
  json_object_set_string_member (obj, "hook", AM_PLUGIN_HOOK_POST);
  set_string_or_null (obj, "kind", post->kind);
  set_string_or_null (obj, "text", post->text);
  set_string_or_null (obj, "uri", post->uri);
  return encode_line (obj);
}

/* Parses a reply line as a JSON object with "protocol": 1. Returns the object, borrowed from
 * parser (which the caller frees), or NULL with error set. */
static JsonObject *
parse_reply (JsonParser *parser, const gchar *line, GError **error)
{
  JsonNode *root;
  JsonObject *obj;

  if (!json_parser_load_from_data (parser, line, (gssize) strlen (line), error))
    return NULL;
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the reply is not a JSON object");
      return NULL;
    }
  obj = json_node_get_object (root);
  if (!is_protocol_one (json_object_get_member (obj, "protocol")))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the reply has an unsupported protocol version");
      return NULL;
    }
  return obj;
}

/* The member name as a string, or NULL if it is missing or not a string. */
static const gchar *
string_member (JsonObject *obj, const gchar *name)
{
  JsonNode *node = json_object_get_member (obj, name);

  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) || json_node_get_value_type (node) != G_TYPE_STRING)
    return NULL;
  return json_node_get_string (node);
}

/* The reply to the notification hook: "decision" is "keep" or "drop". */
static gboolean
parse_decision (const gchar *line, gboolean *keep, GError **error)
{
  JsonParser *parser = json_parser_new ();
  JsonObject *obj;
  const gchar *decision;
  gboolean ok = FALSE;

  obj = parse_reply (parser, line, error);
  if (obj == NULL)
    goto out;
  decision = string_member (obj, "decision");
  if (decision != NULL && strcmp (decision, "keep") == 0)
    {
      *keep = TRUE;
      ok = TRUE;
    }
  else if (decision != NULL && strcmp (decision, "drop") == 0)
    {
      *keep = FALSE;
      ok = TRUE;
    }
  else if (decision == NULL)
    g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the reply has no decision");
  else
    g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the decision is neither keep nor drop");

out:
  g_object_unref (parser);
  return ok;
}

/* The reply to the post hook: "status" is "ok" or "error". An "error" is a valid answer
 * (logged by the caller); anything else is a failure. */
static gboolean
parse_status (const gchar *line, gboolean *ok_status, GError **error)
{
  JsonParser *parser = json_parser_new ();
  JsonObject *obj;
  const gchar *status;
  gboolean ok = FALSE;

  obj = parse_reply (parser, line, error);
  if (obj == NULL)
    goto out;
  status = string_member (obj, "status");
  if (status != NULL && strcmp (status, "ok") == 0)
    {
      *ok_status = TRUE;
      ok = TRUE;
    }
  else if (status != NULL && strcmp (status, "error") == 0)
    {
      *ok_status = FALSE;
      ok = TRUE;
    }
  else
    g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the reply has no status of ok or error");

out:
  g_object_unref (parser);
  return ok;
}

/* The reply to the search hook: "results", an array of rows. A row with no usable title
 * or URI is dropped; a reply that is not an object with a results array is a failure. Rows
 * are appended to rows (AmPluginRow *). */
static gboolean
parse_search (const gchar *line, GPtrArray *rows, GError **error)
{
  JsonParser *parser = json_parser_new ();
  JsonObject *obj;
  JsonNode *node;
  JsonArray *results;
  gboolean ok = FALSE;
  guint i;

  obj = parse_reply (parser, line, error);
  if (obj == NULL)
    goto out;
  node = json_object_get_member (obj, "results");
  if (node == NULL || !JSON_NODE_HOLDS_ARRAY (node))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the reply has no results array");
      goto out;
    }
  results = json_node_get_array (node);
  for (i = 0; i < json_array_get_length (results); i++)
    {
      JsonNode *item = json_array_get_element (results, i);
      JsonObject *row_obj;
      const gchar *title, *subtitle, *uri;
      AmPluginRow *row;
      wf_syntax_aturi parsed;

      if (item == NULL || !JSON_NODE_HOLDS_OBJECT (item))
        continue;
      row_obj = json_node_get_object (item);
      title = string_member (row_obj, "title");
      subtitle = string_member (row_obj, "subtitle");
      uri = string_member (row_obj, "uri");
      if (title == NULL || *title == '\0' || uri == NULL || !g_utf8_validate (title, -1, NULL) ||
          !g_utf8_validate (uri, -1, NULL) || (subtitle != NULL && !g_utf8_validate (subtitle, -1, NULL)))
        continue;
      if (!wf_syntax_aturi_parse (uri, &parsed))
        continue;
      wf_syntax_aturi_free (&parsed);

      row = g_new0 (AmPluginRow, 1);
      row->title = g_strdup (title);
      row->subtitle = g_strdup (subtitle != NULL ? subtitle : "");
      row->uri = g_strdup (uri);
      g_ptr_array_add (rows, row);
    }
  ok = TRUE;

out:
  g_object_unref (parser);
  return ok;
}

/* Waits until fd is ready for events, or the deadline passes: 1 ready, 0 timed out, -1 error. */
static gint
wait_fd (gint fd, gshort events, gint64 deadline)
{
  for (;;)
    {
      gint64 left_ms = (deadline - g_get_monotonic_time ()) / 1000;
      struct pollfd pfd = { fd, events, 0 };
      gint r;

      if (left_ms <= 0)
        return 0;
      r = poll (&pfd, 1, (gint) MIN (left_ms, G_MAXINT));
      if (r > 0)
        return 1;
      if (r == 0)
        return 0;
      if (errno != EINTR)
        return -1;
    }
}

/* SIGPIPE is blocked while the request is written, so a plugin that has already exited
 * fails the write with EPIPE instead of killing the daemon. The signal is then taken
 * back from this thread's queue. */
static void
consume_sigpipe (void)
{
  sigset_t pending, only;
  struct timespec zero = { 0, 0 };

  sigpending (&pending);
  if (sigismember (&pending, SIGPIPE))
    {
      sigemptyset (&only);
      sigaddset (&only, SIGPIPE);
      sigtimedwait (&only, NULL, &zero);
    }
}

/* Runs path once with request on stdin. On success reply is the first line the plugin
 * wrote and the plugin exited 0 within timeout_ms. Anything else is an error, and the
 * plugin is killed and reaped. */
static gboolean
run_event (const gchar *path, const gchar *request, guint timeout_ms, gchar **reply, GError **error)
{
  gchar *argv[] = { (gchar *) path, NULL };
  gchar *envp[] = { "PATH=/usr/bin:/bin", NULL };
  GPid pid = 0;
  gint in_fd = -1, out_fd = -1, status = 0;
  gint64 deadline = g_get_monotonic_time () + (gint64) timeout_ms * 1000;
  gsize sent = 0, len = strlen (request), line_len = 0;
  GByteArray *buf = g_byte_array_new ();
  sigset_t block, old;
  gboolean blocked = FALSE, exited = FALSE, ok = FALSE;

  *reply = NULL;
  if (!g_spawn_async_with_pipes (NULL, argv, envp, G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDERR_TO_DEV_NULL,
                                 NULL, NULL, &pid, &in_fd, &out_fd, NULL, error))
    {
      g_byte_array_free (buf, TRUE);
      return FALSE;
    }
  fcntl (in_fd, F_SETFL, fcntl (in_fd, F_GETFL) | O_NONBLOCK);
  sigemptyset (&block);
  sigaddset (&block, SIGPIPE);
  pthread_sigmask (SIG_BLOCK, &block, &old);
  blocked = TRUE;

  while (sent < len)
    {
      gssize n = write (in_fd, request + sent, len - sent);
      gint r;

      if (n > 0)
        {
          sent += (gsize) n;
          continue;
        }
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && errno == EAGAIN)
        {
          r = wait_fd (in_fd, POLLOUT, deadline);
          if (r == 1)
            continue;
          g_set_error (error, AM_ERROR, AM_ERROR_FAILED, r == 0 ? "timed out" : "cannot write the request");
          goto out;
        }
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot write the request");
      goto out;
    }
  close (in_fd);
  in_fd = -1;

  for (;;)
    {
      guint8 chunk[512];
      gssize n;
      gint r = wait_fd (out_fd, POLLIN, deadline);

      if (r == 0)
        {
          g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "timed out");
          goto out;
        }
      if (r < 0)
        {
          g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot read the reply");
          goto out;
        }
      n = read (out_fd, chunk, sizeof chunk);
      if (n < 0 && (errno == EINTR || errno == EAGAIN))
        continue;
      if (n < 0)
        {
          g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot read the reply");
          goto out;
        }
      if (n == 0)
        break;
      g_byte_array_append (buf, chunk, (guint) n);
      if (buf->len > AM_PLUGIN_REPLY_MAX)
        {
          g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the reply is larger than %d bytes", AM_PLUGIN_REPLY_MAX);
          goto out;
        }
      if (memchr (chunk, '\n', (gsize) n) != NULL)
        break;
    }
  if (buf->len == 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "no reply");
      goto out;
    }
  {
    guint8 *nl = memchr (buf->data, '\n', buf->len);

    line_len = nl != NULL ? (gsize) (nl - buf->data) : buf->len;
  }
  if (line_len == 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "empty reply");
      goto out;
    }
  if (memchr (buf->data, '\0', line_len) != NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the reply holds a NUL byte");
      goto out;
    }

  for (;;)
    {
      pid_t w = waitpid (pid, &status, WNOHANG);

      if (w == pid)
        {
          exited = TRUE;
          break;
        }
      if (w < 0 && errno != EINTR)
        {
          g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot wait for the plugin");
          goto out;
        }
      if (g_get_monotonic_time () >= deadline)
        {
          g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "timed out after the reply");
          goto out;
        }
      g_usleep (5000);
    }
  if (!WIFEXITED (status) || WEXITSTATUS (status) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the plugin exited abnormally");
      goto out;
    }
  *reply = g_strndup ((const gchar *) buf->data, line_len);
  ok = TRUE;

out:
  if (blocked)
    {
      consume_sigpipe ();
      pthread_sigmask (SIG_SETMASK, &old, NULL);
    }
  if (in_fd >= 0)
    close (in_fd);
  if (out_fd >= 0)
    close (out_fd);
  if (!exited)
    {
      kill (pid, SIGKILL);
      waitpid (pid, NULL, 0);
    }
  g_spawn_close_pid (pid);
  g_byte_array_free (buf, TRUE);
  return ok;
}

/* A plugin that failed is disabled for the session, and the failure is logged with the
 * plugin's name only: a plugin never writes to the daemon's log. */
static void
disable_entry (AmPluginEntry *entry, GError *error)
{
  g_message ("atmosphere-desktop: plugin %s disabled for this session: %s", entry->name, error->message);
  g_clear_error (&error);
  entry->disabled = TRUE;
}

/* Runs entry once with request and returns its reply line, or NULL after disabling the
 * plugin. The reply is checked by the caller, which disables the plugin on a bad one. */
static gchar *
ask (AmPlugins *plugins, AmPluginEntry *entry, const gchar *request)
{
  gchar *reply = NULL;
  GError *error = NULL;

  if (run_event (entry->path, request, plugins->timeout_ms, &reply, &error))
    return reply;
  disable_entry (entry, error);
  return NULL;
}

gboolean
am_plugins_notification_keep (AmPlugins *plugins, const AmPluginNotification *notification)
{
  gchar *request;
  guint i;
  gboolean keep = TRUE;

  if (plugins == NULL || notification == NULL)
    return TRUE;
  request = encode_notification (notification);
  g_mutex_lock (&plugins->lock);
  for (i = 0; i < plugins->entries->len && keep; i++)
    {
      AmPluginEntry *entry = plugins->entries->pdata[i];
      gchar *reply;
      GError *error = NULL;

      if (entry->disabled || !(entry->hooks & HOOK_NOTIFICATION))
        continue;
      reply = ask (plugins, entry, request);
      if (reply == NULL)
        {
          keep = TRUE;
          continue;
        }
      if (!parse_decision (reply, &keep, &error))
        {
          disable_entry (entry, error);
          keep = TRUE;
        }
      g_free (reply);
    }
  g_mutex_unlock (&plugins->lock);
  g_free (request);
  return keep;
}

GPtrArray *
am_plugins_search (AmPlugins *plugins, const gchar *terms)
{
  GPtrArray *rows = g_ptr_array_new_with_free_func (am_plugin_row_free);
  g_autofree gchar *query = am_search_query_from (terms);
  guint i;

  /* Only a query the user marked with @ reaches a plugin: with no query, none is run. */
  if (plugins == NULL || query == NULL)
    return rows;
  g_mutex_lock (&plugins->lock);
  for (i = 0; i < plugins->entries->len && rows->len < AM_SEARCH_LIMIT; i++)
    {
      AmPluginEntry *entry = plugins->entries->pdata[i];
      g_autofree gchar *request = NULL;
      g_autofree gchar *reply = NULL;
      g_autoptr (GPtrArray) found = NULL;
      GError *error = NULL;
      guint j;

      if (entry->disabled || !(entry->hooks & HOOK_SEARCH))
        continue;
      request = encode_search (query);
      reply = ask (plugins, entry, request);
      if (reply == NULL)
        continue;
      found = g_ptr_array_new_with_free_func (am_plugin_row_free);
      if (!parse_search (reply, found, &error))
        {
          disable_entry (entry, error);
          continue;
        }
      /* Config order, the first row for a URI wins, and the total is AM_SEARCH_LIMIT. */
      for (j = 0; j < found->len && rows->len < AM_SEARCH_LIMIT; j++)
        {
          AmPluginRow *row = g_ptr_array_index (found, j);
          guint k, dup = 0;

          for (k = 0; k < rows->len; k++)
            if (g_strcmp0 (((AmPluginRow *) g_ptr_array_index (rows, k))->uri, row->uri) == 0)
              dup = 1;
          if (!dup)
            g_ptr_array_add (rows, g_steal_pointer (&g_ptr_array_index (found, j)));
        }
    }
  g_mutex_unlock (&plugins->lock);
  return rows;
}

void
am_plugins_post (AmPlugins *plugins, const AmPluginPost *post)
{
  gchar *request;
  guint i;

  if (plugins == NULL || post == NULL)
    return;
  request = encode_post (post);
  g_mutex_lock (&plugins->lock);
  for (i = 0; i < plugins->entries->len; i++)
    {
      AmPluginEntry *entry = plugins->entries->pdata[i];
      gchar *reply;
      gboolean ok = FALSE;
      GError *error = NULL;

      if (entry->disabled || !(entry->hooks & HOOK_POST))
        continue;
      reply = ask (plugins, entry, request);
      if (reply == NULL)
        continue;
      if (!parse_status (reply, &ok, &error))
        disable_entry (entry, error);
      else if (!ok)
        g_message ("atmosphere-desktop: plugin %s reported an error after a post", entry->name);
      g_free (reply);
    }
  g_mutex_unlock (&plugins->lock);
  g_free (request);
}
