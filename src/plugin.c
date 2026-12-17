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

#include "am-error.h"
#include "plugin.h"

#define MANIFEST_SUFFIX ".json"

typedef struct
{
  gchar *name;
  gchar *path;
  gboolean notification;  /* the manifest lists the notification hook */
  gboolean disabled;      /* failed once: not asked again this session */
} AmPluginEntry;

struct _AmPlugins
{
  GPtrArray *entries;     /* AmPluginEntry *, in config order */
  guint timeout_ms;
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
  GStrv names;

  if (config != NULL)
    value = g_variant_lookup_value (config, "plugins", G_VARIANT_TYPE_STRING_ARRAY);
  if (value == NULL)
    return g_new0 (gchar *, 1);
  names = g_variant_dup_strv (value, NULL);
  g_variant_unref (value);
  return names;
}

/* A plain file name: letters, digits, '-', '_' and '.', not starting with '.', so it
 * can only name a file directly in the plugins directory. */
static gboolean
valid_name (const gchar *name)
{
  const gchar *p;

  if (name == NULL || *name == '\0' || *name == '.')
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
read_manifest (const gchar *path, const gchar *name, gboolean *notification, GError **error)
{
  gchar *contents = NULL;
  gsize len = 0;
  JsonParser *parser = NULL;
  JsonNode *root, *node;
  JsonObject *obj;
  JsonArray *hooks;
  gboolean ok = FALSE;
  guint i;

  *notification = FALSE;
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

      if (hook != NULL && JSON_NODE_HOLDS_VALUE (hook) && json_node_get_value_type (hook) == G_TYPE_STRING &&
          strcmp (json_node_get_string (hook), AM_PLUGIN_HOOK_NOTIFICATION) == 0)
        *notification = TRUE;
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
  gboolean notification = FALSE;

  if (!valid_name (name))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "not a plugin file name");
      return NULL;
    }
  path = g_build_filename (dir, name, NULL);
  manifest = g_strconcat (path, MANIFEST_SUFFIX, NULL);
  if (check_file (dir, path, TRUE, error) && check_file (dir, manifest, FALSE, error) &&
      read_manifest (manifest, name, &notification, error))
    {
      entry = g_new0 (AmPluginEntry, 1);
      entry->name = g_strdup (name);
      entry->path = g_strdup (path);
      entry->notification = notification;
    }
  g_free (manifest);
  g_free (path);
  return entry;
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
  g_ptr_array_unref (plugins->entries);
  g_free (plugins);
}

guint
am_plugins_active (const AmPlugins *plugins)
{
  guint i, n = 0;

  if (plugins == NULL)
    return 0;
  for (i = 0; i < plugins->entries->len; i++)
    if (!((AmPluginEntry *) plugins->entries->pdata[i])->disabled)
      n++;
  return n;
}

gboolean
am_plugins_is_active (const AmPlugins *plugins, const gchar *name)
{
  AmPluginEntry *entry = plugins != NULL ? find_entry (plugins, name) : NULL;

  return entry != NULL && !entry->disabled;
}

/* ----- the protocol ----------------------------------------------------- */

/* The request: one JSON object and a newline. Only these members are ever sent. */
static gchar *
encode_notification (const AmPluginNotification *notification)
{
  JsonObject *obj = json_object_new ();
  JsonNode *root = json_node_new (JSON_NODE_OBJECT);
  JsonGenerator *gen = json_generator_new ();
  gchar *data, *line;

  json_object_set_int_member (obj, "protocol", AM_PLUGIN_PROTOCOL);
  json_object_set_string_member (obj, "hook", AM_PLUGIN_HOOK_NOTIFICATION);
  if (notification->kind != NULL)
    json_object_set_string_member (obj, "kind", notification->kind);
  else
    json_object_set_null_member (obj, "kind");
  if (notification->author != NULL)
    json_object_set_string_member (obj, "author", notification->author);
  else
    json_object_set_null_member (obj, "author");
  if (notification->text != NULL)
    json_object_set_string_member (obj, "text", notification->text);
  else
    json_object_set_null_member (obj, "text");

  json_node_take_object (root, obj);
  json_generator_set_root (gen, root);
  data = json_generator_to_data (gen, NULL);
  line = g_strconcat (data, "\n", NULL);

  g_free (data);
  json_node_free (root);
  g_object_unref (gen);
  return line;
}

/* The reply: "protocol": 1 and "decision": "keep" or "drop". Other members are ignored. */
static gboolean
parse_decision (const gchar *line, gsize len, gboolean *keep, GError **error)
{
  JsonParser *parser = json_parser_new ();
  JsonObject *obj;
  JsonNode *node;
  gboolean ok = FALSE;

  if (!json_parser_load_from_data (parser, line, (gssize) len, error))
    goto out;
  if (json_parser_get_root (parser) == NULL || !JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the reply is not a JSON object");
      goto out;
    }
  obj = json_node_get_object (json_parser_get_root (parser));
  if (!is_protocol_one (json_object_get_member (obj, "protocol")))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the reply has an unsupported protocol version");
      goto out;
    }
  node = json_object_get_member (obj, "decision");
  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) || json_node_get_value_type (node) != G_TYPE_STRING)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the reply has no decision");
      goto out;
    }
  if (strcmp (json_node_get_string (node), "keep") == 0)
    *keep = TRUE;
  else if (strcmp (json_node_get_string (node), "drop") == 0)
    *keep = FALSE;
  else
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the decision is neither keep nor drop");
      goto out;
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

gboolean
am_plugins_notification_keep (AmPlugins *plugins, const AmPluginNotification *notification)
{
  gchar *request;
  guint i;
  gboolean keep = TRUE;

  if (plugins == NULL || notification == NULL)
    return TRUE;
  request = encode_notification (notification);
  for (i = 0; i < plugins->entries->len && keep; i++)
    {
      AmPluginEntry *entry = plugins->entries->pdata[i];
      gchar *reply = NULL;
      GError *error = NULL;

      if (entry->disabled || !entry->notification)
        continue;
      if (!run_event (entry->path, request, plugins->timeout_ms, &reply, &error) ||
          !parse_decision (reply, strlen (reply), &keep, &error))
        {
          g_message ("atmosphere-desktop: plugin %s disabled for this session: %s", entry->name, error->message);
          g_clear_error (&error);
          entry->disabled = TRUE;
          keep = TRUE;
        }
      g_free (reply);
    }
  g_free (request);
  return keep;
}
