#include "notify.h"

#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>
#include <gio/gio.h>
#include <glib/gi18n.h>
#include <json-glib/json-glib.h>
#include <wolfram/actor_prefs_typed.h>
#include <wolfram/moderation.h>
#include <wolfram/muted_words.h>

#include "links.h"
#include "plugin.h"

#define GS_TIMEOUT_MS 5000        /* gsettings: 5 seconds, as Python's timeout=5 */
#define DBUS_TIMEOUT_MS 5000
#define DBUS_NOTIFY_TIMEOUT_MS 10000
#define REQUEST_LIMIT 50          /* listNotifications limit=50 */

/* Reason text, as REASONS. The text is translated where it is shown (reason_text). */
static const struct { const gchar *reason; const gchar *text; } REASONS[] = {
  {"like", N_("liked your post")},
  {"repost", N_("reposted your post")},
  {"follow", N_("followed you")},
  {"mention", N_("mentioned you")},
  {"reply", N_("replied to you")},
  {"quote", N_("quoted your post")},
  {"starterpack-joined", N_("joined via your starter pack")},
  {"like-via-repost", N_("liked your repost")},
  {"repost-via-repost", N_("reposted your repost")},
  {"verified", N_("verified your account")},
  {"unverified", N_("removed your verification")},
  {"subscribed-post", N_("posted")},
};

/* User-facing notification types (config keys) and the reasons they cover (TYPE_REASONS). */
static const struct { const gchar *name; const gchar *reasons[3]; } TYPE_REASONS[] = {
  {"replies", {"reply", NULL}},
  {"mentions", {"mention", NULL}},
  {"quotes", {"quote", NULL}},
  {"likes", {"like", "like-via-repost", NULL}},
  {"reposts", {"repost", "repost-via-repost", NULL}},
  {"follows", {"follow", "starterpack-joined", NULL}},
  {"posts", {"subscribed-post", NULL}},
  {"verification", {"verified", "unverified", NULL}},
};

/* Aimed at you, so normal urgency; everything else is low. */
static const gchar *NORMAL_URGENCY_REASONS[] = {"mention", "reply", "quote", NULL};

/* Reasons whose body is the record text, and whose link is the record itself. */
static const gchar *TEXT_REASONS[] = {"mention", "reply", "quote", "subscribed-post", NULL};
/* Reasons whose link is the profile of the author. */
static const gchar *PROFILE_REASONS[] = {"follow", "verified", "unverified", "starterpack-joined", NULL};

static const gchar *NOTIFY_BUS = "org.freedesktop.Notifications";
static const gchar *NOTIFY_PATH = "/org/freedesktop/Notifications";
static const gchar *NOTIFY_IFACE = "org.freedesktop.Notifications";

struct _AmNotifyCursor
{
  gchar *dir;        /* the state directory */
  gchar *path;       /* dir/notifications.json */
  gchar *lock_path;  /* path.lock */
  AmPlugins *plugins; /* not owned: the caller frees them after the cursor */
};

struct _AmNotifier
{
  GDBusConnection *bus;   /* shared with GIO; unreferenced in free */
  gboolean markup;        /* the server advertises body-markup */
  AmNotifyOpenFunc open_url;
  gpointer open_data;
  gchar *app_name;
  GHashTable *urls;       /* notification id -> link, for clicks */
  guint sub_action;
  guint sub_closed;
};

/* ----- small helpers ---------------------------------------------------- */

void
am_notify_item_clear (AmNotifyItem *item)
{
  if (item == NULL)
    return;
  g_clear_pointer (&item->summary, g_free);
  g_clear_pointer (&item->body, g_free);
  g_clear_pointer (&item->url, g_free);
  g_clear_pointer (&item->indexed_at, g_free);
  g_clear_pointer (&item->reason, g_free);
  g_clear_pointer (&item->icon_url, g_free);
}

static void
item_free (gpointer data)
{
  AmNotifyItem *item = data;

  if (item != NULL)
    {
      am_notify_item_clear (item);
      g_free (item);
    }
}

static AmNotifyItem *
item_new (void)
{
  return g_new0 (AmNotifyItem, 1);
}

static gboolean
str_in (const gchar *value, const gchar **list)
{
  gsize i;

  for (i = 0; list[i] != NULL; i++)
    if (strcmp (value, list[i]) == 0)
      return TRUE;
  return FALSE;
}

static const gchar *
reason_text (const gchar *reason)
{
  gsize i;

  for (i = 0; i < G_N_ELEMENTS (REASONS); i++)
    if (strcmp (reason, REASONS[i].reason) == 0)
      return _(REASONS[i].text);
  return reason;
}

/* Python's str.strip() for the Unicode whitespace in a display name. */
static gchar *
py_strip (const gchar *text)
{
  const gchar *start = text;
  const gchar *end = text + strlen (text);

  while (start < end && g_unichar_isspace (g_utf8_get_char (start)))
    start = g_utf8_next_char (start);
  while (end > start)
    {
      const gchar *prev = g_utf8_find_prev_char (start, end);

      if (!g_unichar_isspace (g_utf8_get_char (prev)))
        break;
      end = prev;
    }
  return g_strndup (start, (gsize) (end - start));
}

/* html.escape(text, quote=False): only &, < and >. */
static gchar *
escape_markup (const gchar *text)
{
  GString *out = g_string_new (NULL);
  const gchar *p;

  for (p = text; *p != '\0'; p++)
    {
      switch (*p)
        {
        case '&': g_string_append (out, "&amp;"); break;
        case '<': g_string_append (out, "&lt;"); break;
        case '>': g_string_append (out, "&gt;"); break;
        default: g_string_append_c (out, *p); break;
        }
    }
  return g_string_free (out, FALSE);
}

/* The first 300 code points, as body[:300]. */
static gchar *
truncate_body (const gchar *text)
{
  gchar *cut;

  if (g_utf8_strlen (text, -1) <= AM_NOTIFY_BODY_MAX)
    return g_strdup (text);
  cut = g_utf8_offset_to_pointer (text, AM_NOTIFY_BODY_MAX);
  return g_strndup (text, (gsize) (cut - text));
}

/* Stable insertion sort by indexed_at (Python's sorted is stable). The
 * comparison is a string comparison, as Python's. */
static void
sort_by_indexed_at (GPtrArray *items)
{
  guint i, j;

  for (i = 1; i < items->len; i++)
    {
      gpointer current = items->pdata[i];

      for (j = i; j > 0; j--)
        {
          AmNotifyItem *prev = items->pdata[j - 1];
          AmNotifyItem *cur = current;

          if (strcmp (prev->indexed_at, cur->indexed_at) <= 0)
            break;
          items->pdata[j] = items->pdata[j - 1];
        }
      items->pdata[j] = current;
    }
}

/* The dictionary member key, or NULL when it is missing or not of type. */
static GVariant *
dget (GVariant *dict, const gchar *key, const GVariantType *type)
{
  if (dict == NULL)
    return NULL;
  return g_variant_lookup_value (dict, key, type);
}

/* A boolean member; FALSE when missing or not a boolean. */
static gboolean
dbool (GVariant *dict, const gchar *key)
{
  GVariant *value = dget (dict, key, G_VARIANT_TYPE_BOOLEAN);
  gboolean out = FALSE;

  if (value != NULL)
    {
      out = g_variant_get_boolean (value);
      g_variant_unref (value);
    }
  return out;
}

/* A string member, as a new string; NULL when missing or not a string (isinstance str). */
static gchar *
dstr (GVariant *dict, const gchar *key)
{
  GVariant *value = dget (dict, key, G_VARIANT_TYPE_STRING);
  gchar *out;

  if (value == NULL)
    return NULL;
  out = g_strdup (g_variant_get_string (value, NULL));
  g_variant_unref (value);
  return out;
}

static gboolean
is_dict (GVariant *value)
{
  return value != NULL && g_variant_is_of_type (value, G_VARIANT_TYPE_VARDICT);
}

static gboolean
set_invalid (GError **error, const gchar *message)
{
  g_set_error_literal (error, AM_ERROR, AM_ERROR_INVALID_INPUT, message);
  return FALSE;
}

/* ----- state file -------------------------------------------------------- */

/* The state as a JSON object. Anything unreadable or not an object is an empty one (_read). */
static JsonObject *
state_read (AmNotifyCursor *cursor)
{
  gchar *data = NULL;
  gsize len = 0;
  JsonObject *obj = NULL;

  if (g_file_get_contents (cursor->path, &data, &len, NULL))
    {
      JsonParser *parser = json_parser_new ();

      if (json_parser_load_from_data (parser, data, (gssize) len, NULL))
        {
          JsonNode *root = json_parser_get_root (parser);

          if (root != NULL && JSON_NODE_HOLDS_OBJECT (root))
            obj = json_object_ref (json_node_get_object (root));
        }
      g_object_unref (parser);
    }
  g_free (data);
  return obj != NULL ? obj : json_object_new ();
}

static gboolean
atomic_write (const gchar *path, const guint8 *data, gsize len, guint mode, GError **error)
{
  gchar *dir = g_path_get_dirname (path);
  gchar *base = g_path_get_basename (path);
  gchar *tmpl = g_strdup_printf ("%s/.%s.XXXXXX", dir, base);
  gint fd;
  gboolean ok = FALSE;

  if (g_mkdir_with_parents (dir, 0777) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot create %s: %s", dir, g_strerror (errno));
      goto out;
    }
  fd = g_mkstemp (tmpl);
  if (fd < 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot write %s: %s", path, g_strerror (errno));
      goto out;
    }
  if (write (fd, data, len) != (ssize_t) len || fchmod (fd, mode) != 0 || close (fd) != 0 ||
      rename (tmpl, path) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot write %s: %s", path, g_strerror (errno));
      unlink (tmpl);
      goto out;
    }
  ok = TRUE;
out:
  g_free (tmpl);
  g_free (base);
  g_free (dir);
  return ok;
}

static gboolean
state_write (AmNotifyCursor *cursor, JsonObject *obj, GError **error)
{
  JsonGenerator *gen = json_generator_new ();
  JsonNode *node = json_node_new (JSON_NODE_OBJECT);
  gsize len = 0;
  gchar *data;
  gboolean ok;

  json_node_set_object (node, obj);
  json_generator_set_root (gen, node);
  data = json_generator_to_data (gen, &len);
  ok = atomic_write (cursor->path, (const guint8 *) data, len, 0600, error);
  g_free (data);
  json_node_free (node);
  g_object_unref (gen);
  return ok;
}

/* Take the lock on lock_path and return its descriptor, or -1 with error set.
 * flock(2) conflicts between descriptors of one process, unlike fcntl locks. */
static gint
lock_acquire (AmNotifyCursor *cursor, GError **error)
{
  gint fd;

  if (g_mkdir_with_parents (cursor->dir, 0777) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot create %s: %s", cursor->dir, g_strerror (errno));
      return -1;
    }
  fd = open (cursor->lock_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
  if (fd < 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot open %s: %s", cursor->lock_path, g_strerror (errno));
      return -1;
    }
  while (flock (fd, LOCK_EX) != 0)
    if (errno != EINTR)
      {
        g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot lock %s: %s", cursor->lock_path, g_strerror (errno));
        close (fd);
        return -1;
      }
  return fd;
}

static void
lock_release (gint fd)
{
  if (fd >= 0)
    close (fd);  /* releases the flock */
}

/* ----- cursor ------------------------------------------------------------ */

AmNotifyCursor *
am_notify_cursor_new (const gchar *state_dir, GError **error)
{
  AmNotifyCursor *cursor;

  if (state_dir == NULL || *state_dir == '\0')
    {
      set_invalid (error, "no state directory");
      return NULL;
    }
  cursor = g_new0 (AmNotifyCursor, 1);
  cursor->dir = g_strdup (state_dir);
  cursor->path = g_build_filename (state_dir, AM_NOTIFY_STATE_FILE, NULL);
  cursor->lock_path = g_strconcat (cursor->path, ".lock", NULL);
  return cursor;
}

void
am_notify_cursor_set_plugins (AmNotifyCursor *cursor, AmPlugins *plugins)
{
  if (cursor != NULL)
    cursor->plugins = plugins;
}

void
am_notify_cursor_free (AmNotifyCursor *cursor)
{
  if (cursor == NULL)
    return;
  g_free (cursor->dir);
  g_free (cursor->path);
  g_free (cursor->lock_path);
  g_free (cursor);
}

gchar *
am_notify_cursor_load (AmNotifyCursor *cursor, GError **error)
{
  JsonObject *state;
  gchar *value = NULL;

  (void) error;
  if (cursor == NULL)
    return NULL;
  state = state_read (cursor);
  if (json_object_has_member (state, "notified_until") &&
      JSON_NODE_HOLDS_VALUE (json_object_get_member (state, "notified_until")) &&
      json_node_get_value_type (json_object_get_member (state, "notified_until")) == G_TYPE_STRING)
    value = g_strdup (json_object_get_string_member (state, "notified_until"));
  json_object_unref (state);
  return value;
}

gboolean
am_notify_cursor_save (AmNotifyCursor *cursor, const gchar *value, gboolean end_hold, GError **error)
{
  JsonObject *state;
  gboolean ok;

  if (cursor == NULL)
    {
      set_invalid (error, "no cursor");
      return FALSE;
    }
  state = state_read (cursor);
  json_object_set_string_member (state, "notified_until", value);
  if (end_hold)
    json_object_remove_member (state, "held");
  ok = state_write (cursor, state, error);
  json_object_unref (state);
  return ok;
}

gchar *
am_notify_cursor_account (AmNotifyCursor *cursor, GError **error)
{
  JsonObject *state;
  gchar *did = NULL;

  (void) error;
  if (cursor == NULL)
    return NULL;
  state = state_read (cursor);
  if (json_object_has_member (state, "did") &&
      JSON_NODE_HOLDS_VALUE (json_object_get_member (state, "did")) &&
      json_node_get_value_type (json_object_get_member (state, "did")) == G_TYPE_STRING)
    did = g_strdup (json_object_get_string_member (state, "did"));
  json_object_unref (state);
  return did;
}

/* Build an item from a state object, with the keys Item(**i) accepts (no others). */
static gboolean
item_from_state (JsonObject *obj, AmNotifyItem *item)
{
  static const gchar *const KEYS[] = {"summary", "body", "url", "indexed_at", "reason", "icon_url", NULL};
  GList *members, *l;
  gboolean ok = TRUE;

  members = json_object_get_members (obj);
  for (l = members; l != NULL; l = l->next)
    if (!g_strv_contains (KEYS, l->data))
      ok = FALSE;
  g_list_free (members);
  if (!ok)
    return FALSE;

#define STR_OR_NULL(key, field, required) do { \
    if (json_object_has_member (obj, key)) { \
      JsonNode *n = json_object_get_member (obj, key); \
      if (JSON_NODE_HOLDS_NULL (n)) field = NULL; \
      else if (JSON_NODE_HOLDS_VALUE (n) && json_node_get_value_type (n) == G_TYPE_STRING) \
        field = g_strdup (json_node_get_string (n)); \
      else return FALSE; \
    } else if (required) return FALSE; \
  } while (0)

  STR_OR_NULL ("summary", item->summary, TRUE);
  STR_OR_NULL ("body", item->body, TRUE);
  STR_OR_NULL ("url", item->url, TRUE);
  STR_OR_NULL ("indexed_at", item->indexed_at, TRUE);
  STR_OR_NULL ("reason", item->reason, FALSE);
  STR_OR_NULL ("icon_url", item->icon_url, FALSE);
#undef STR_OR_NULL
  if (item->reason == NULL)
    item->reason = g_strdup ("");
  return item->summary != NULL && item->body != NULL && item->indexed_at != NULL;
}

static JsonObject *
item_to_state (const AmNotifyItem *item)
{
  JsonObject *obj = json_object_new ();

  json_object_set_string_member (obj, "summary", item->summary);
  json_object_set_string_member (obj, "body", item->body);
  if (item->url != NULL)
    json_object_set_string_member (obj, "url", item->url);
  else
    json_object_set_null_member (obj, "url");
  json_object_set_string_member (obj, "indexed_at", item->indexed_at);
  json_object_set_string_member (obj, "reason", item->reason);
  if (item->icon_url != NULL)
    json_object_set_string_member (obj, "icon_url", item->icon_url);
  else
    json_object_set_null_member (obj, "icon_url");
  return obj;
}

/* A JSON number as a double; FALSE for anything else. */
static gboolean
node_number (JsonNode *node, gdouble *value)
{
  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node))
    return FALSE;
  if (json_node_get_value_type (node) == G_TYPE_INT64)
    *value = (gdouble) json_node_get_int (node);
  else if (json_node_get_value_type (node) == G_TYPE_DOUBLE)
    *value = json_node_get_double (node);
  else
    return FALSE;
  return TRUE;
}

/* The held state (load_held): counts and items, or empty when unusable. Items
 * are kept only if their reason has a count, as load_held filters them. */
static void
held_read (JsonObject *state, GHashTable *counts, GPtrArray *items, gdouble *since)
{
  JsonObject *held;
  JsonArray *list;
  GPtrArray *parsed;
  guint i;
  gboolean ok = TRUE;

  *since = -1;
  if (!json_object_has_member (state, "held") || !JSON_NODE_HOLDS_OBJECT (json_object_get_member (state, "held")))
    return;
  held = json_object_get_object_member (state, "held");
  if (!json_object_has_member (held, "since") || !JSON_NODE_HOLDS_VALUE (json_object_get_member (held, "since")))
    return;
  if (!json_object_has_member (held, "items") || !JSON_NODE_HOLDS_ARRAY (json_object_get_member (held, "items")))
    return;
  list = json_object_get_array_member (held, "items");
  parsed = g_ptr_array_new_with_free_func (item_free);
  for (i = 0; ok && i < json_array_get_length (list); i++)
    {
      JsonNode *node = json_array_get_element (list, i);
      AmNotifyItem *item = item_new ();

      if (!JSON_NODE_HOLDS_OBJECT (node) || !item_from_state (json_node_get_object (node), item))
        ok = FALSE;
      g_ptr_array_add (parsed, item);
    }
  if (!ok)
    {
      g_ptr_array_unref (parsed);
      return;
    }
  if (!json_object_has_member (held, "counts") || !JSON_NODE_HOLDS_OBJECT (json_object_get_member (held, "counts")))
    {
      g_ptr_array_unref (parsed);
      return;
    }
  {
    JsonObject *raw = json_object_get_object_member (held, "counts");
    GList *members = json_object_get_members (raw), *l;

    for (l = members; ok && l != NULL; l = l->next)
      {
        const gchar *reason = l->data;
        guint k;
        gboolean known = FALSE;

        for (k = 0; k < parsed->len; k++)
          if (strcmp (((AmNotifyItem *) parsed->pdata[k])->reason, reason) == 0)
            known = TRUE;
        if (!known)
          continue;
        {
          gdouble count = 0;

          if (!node_number (json_object_get_member (raw, reason), &count))
            ok = FALSE;
          else
            g_hash_table_replace (counts, g_strdup (reason), GUINT_TO_POINTER ((guint) count));
        }
      }
    g_list_free (members);
  }
  if (!ok || !node_number (json_object_get_member (held, "since"), since))
    {
      g_hash_table_remove_all (counts);
      g_ptr_array_unref (parsed);
      *since = -1;
      return;
    }
  for (i = 0; i < parsed->len; i++)
    {
      AmNotifyItem *item = parsed->pdata[i];

      if (g_hash_table_contains (counts, item->reason))
        g_ptr_array_add (items, item);
      else
        item_free (item);
      parsed->pdata[i] = NULL;  /* moved or freed: parsed must not free it again */
    }
  g_ptr_array_unref (parsed);
}

gboolean
am_notify_cursor_load_held (AmNotifyCursor *cursor, GHashTable **counts, GPtrArray **items,
                            gdouble *since, GError **error)
{
  JsonObject *state;

  (void) error;
  *counts = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  *items = g_ptr_array_new_with_free_func (item_free);
  *since = -1;
  if (cursor == NULL)
    return FALSE;
  state = state_read (cursor);
  held_read (state, *counts, *items, since);
  json_object_unref (state);
  return *since >= 0;
}

/* Save the cursor and record a hold seen now, with what is waiting (save_held). */
static gboolean
state_save_held (AmNotifyCursor *cursor, const gchar *value, GHashTable *counts, GPtrArray *items, GError **error)
{
  JsonObject *state = state_read (cursor);
  JsonObject *held = json_object_new ();
  JsonObject *counts_obj = json_object_new ();
  JsonArray *list = json_array_new ();
  GHashTableIter iter;
  gpointer key, val;
  guint i;
  gboolean ok;

  g_hash_table_iter_init (&iter, counts);
  while (g_hash_table_iter_next (&iter, &key, &val))
    json_object_set_int_member (counts_obj, key, GPOINTER_TO_UINT (val));
  for (i = 0; i < items->len; i++)
    json_array_add_object_element (list, item_to_state (items->pdata[i]));
  json_object_set_double_member (held, "since", (gdouble) g_get_real_time () / G_USEC_PER_SEC);
  json_object_set_object_member (held, "counts", counts_obj);
  json_object_set_array_member (held, "items", list);
  json_object_set_string_member (state, "notified_until", value);
  json_object_set_object_member (state, "held", held);
  /* The setters take ownership of what they are given. */
  ok = state_write (cursor, state, error);
  json_object_unref (state);
  return ok;
}

gboolean
am_notify_cursor_bind (AmNotifyCursor *cursor, const gchar *did, GError **error)
{
  JsonObject *state;
  gchar *stored;
  gboolean ok = TRUE;

  if (did == NULL || *did == '\0')
    return TRUE;
  stored = am_notify_cursor_account (cursor, error);
  if (stored != NULL && strcmp (stored, did) == 0)
    {
      g_free (stored);
      return TRUE;
    }
  /* State from before accounts were recorded is kept and adopted; another
   * account's state is dropped. */
  state = (stored == NULL) ? state_read (cursor) : json_object_new ();
  json_object_set_string_member (state, "did", did);
  ok = state_write (cursor, state, error);
  json_object_unref (state);
  g_free (stored);
  return ok;
}

gboolean
am_notify_cursor_reset (AmNotifyCursor *cursor, GError **error)
{
  gint fd;
  JsonObject *state;
  gboolean ok = TRUE;

  fd = lock_acquire (cursor, error);
  if (fd < 0)
    return FALSE;
  state = state_read (cursor);
  if (json_object_get_size (state) > 0)
    ok = atomic_write (cursor->path, (const guint8 *) "{}", 2, 0600, error);
  json_object_unref (state);
  lock_release (fd);
  return ok;
}

/* ----- describing notifications ------------------------------------------ */

gboolean
am_notify_describe (GVariant *notification, const gchar *web_client, AmNotifyItem *item, GError **error)
{
  GVariant *author = NULL, *record = NULL;
  gchar *handle = NULL, *name = NULL, *who = NULL, *reason = NULL, *indexed = NULL;
  gchar *text = NULL, *target = NULL, *did = NULL, *avatar = NULL, *stripped = NULL;
  gchar *url = NULL;
  gboolean ok = FALSE;

  (void) error;
  if (!is_dict (notification))
    return FALSE;
  author = dget (notification, "author", G_VARIANT_TYPE_VARDICT);
  handle = dstr (author, "handle");
  name = dstr (author, "displayName");
  stripped = py_strip (name != NULL ? name : "");
  if (*stripped != '\0')
    who = g_strdup (stripped);
  else if (handle != NULL && *handle != '\0')
    who = g_strdup_printf ("@%s", handle);
  else
    who = g_strdup ("Someone");

  reason = dstr (notification, "reason");
  indexed = dstr (notification, "indexedAt");
  if (reason == NULL || indexed == NULL)
    goto out;

  record = dget (notification, "record", G_VARIANT_TYPE_VARDICT);
  text = dstr (record, "text");
  if (text == NULL)
    text = g_strdup ("");

  if (str_in (reason, TEXT_REASONS))
    {
      target = dstr (notification, "uri");
      item->body = truncate_body (text);
    }
  else
    {
      target = dstr (notification, "reasonSubject");
      item->body = g_strdup ("");
    }

  did = dstr (author, "did");
  if (str_in (reason, PROFILE_REASONS) && did != NULL)
    url = am_links_profile_url (did, web_client, NULL);
  else if (target != NULL)
    url = am_links_web_url (target, web_client, NULL);
  /* A link that cannot be built (ValueError) is no link at all. */

  avatar = dstr (author, "avatar");
  item->summary = g_strdup_printf ("%s %s", who, reason_text (reason));
  item->url = url;
  url = NULL;
  item->indexed_at = indexed;
  indexed = NULL;
  item->reason = reason;
  reason = NULL;
  if (avatar != NULL && g_str_has_prefix (avatar, "https://"))
    item->icon_url = g_strdup (avatar);
  ok = TRUE;
out:
  g_clear_pointer (&author, g_variant_unref);
  g_clear_pointer (&record, g_variant_unref);
  g_free (handle);
  g_free (name);
  g_free (stripped);
  g_free (who);
  g_free (reason);
  g_free (indexed);
  g_free (text);
  g_free (target);
  g_free (did);
  g_free (avatar);
  g_free (url);
  return ok;
}

gboolean
am_notify_summary_item (const GPtrArray *items, const gchar *web_client, gint count, const gchar *reason,
                        AmNotifyItem *item, GError **error)
{
  guint start, i;
  GString *body = g_string_new (NULL);
  GPtrArray *seen = g_ptr_array_new ();
  gchar *base;
  AmNotifyItem *last;

  if (items == NULL || items->len == 0)
    {
      g_string_free (body, TRUE);
      g_ptr_array_unref (seen);
      return set_invalid (error, "no notifications to summarise");
    }
  if (count < 0)
    count = (gint) items->len;
  start = items->len > 3 ? items->len - 3 : 0;
  for (i = start; i < items->len; i++)
    {
      AmNotifyItem *one = items->pdata[i];
      gboolean dup = FALSE;
      guint k;

      for (k = 0; k < seen->len; k++)
        if (strcmp (seen->pdata[k], one->summary) == 0)
          dup = TRUE;
      if (dup)
        continue;
      g_ptr_array_add (seen, one->summary);
      if (body->len > 0)
        g_string_append (body, ", ");
      g_string_append (body, one->summary);
    }
  g_string_append (body, "\xe2\x80\xa6");  /* the ellipsis of Python's "…" */

  base = g_strdup (web_client != NULL ? web_client : "");
  {
    gsize n = strlen (base);

    while (n > 0 && base[n - 1] == '/')
      base[--n] = '\0';
  }
  last = items->pdata[items->len - 1];
  item->summary = g_strdup_printf (ngettext ("%d new notification", "%d new notifications", (gulong) count),
                                   count);
  item->body = g_string_free (body, FALSE);
  item->url = g_strconcat (base, "/notifications", NULL);
  item->indexed_at = g_strdup (last->indexed_at);
  item->reason = g_strdup (reason != NULL ? reason : "");
  item->icon_url = NULL;
  g_free (base);
  g_ptr_array_unref (seen);
  return TRUE;
}

guint8
am_notify_urgency_for (const gchar *reason)
{
  return (reason != NULL && str_in (reason, NORMAL_URGENCY_REASONS)) ? 1 : 0;
}

GStrv
am_notify_muted_reasons (GVariant *config)
{
  GPtrArray *out = g_ptr_array_new ();
  GVariant *types = dget (config, "notification_types", G_VARIANT_TYPE_VARDICT);
  gsize i;

  if (types != NULL)
    for (i = 0; i < G_N_ELEMENTS (TYPE_REASONS); i++)
      {
        GVariant *flag = dget (types, TYPE_REASONS[i].name, G_VARIANT_TYPE_BOOLEAN);
        gsize k;

        if (flag != NULL && !g_variant_get_boolean (flag))
          for (k = 0; TYPE_REASONS[i].reasons[k] != NULL; k++)
            g_ptr_array_add (out, g_strdup (TYPE_REASONS[i].reasons[k]));
        g_clear_pointer (&flag, g_variant_unref);
      }
  g_clear_pointer (&types, g_variant_unref);
  g_ptr_array_add (out, NULL);
  return (GStrv) g_ptr_array_free (out, FALSE);
}

/* int(text) for "  7 ", "+07" and the like; FALSE for anything else. */
static gboolean
parse_int_text (const gchar *text, gint *value)
{
  const gchar *p = text;
  gboolean negative = FALSE;
  gint64 n = 0;
  gboolean digits = FALSE;

  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f' || *p == '\v')
    p++;
  if (*p == '+' || *p == '-')
    negative = (*p++ == '-');
  for (; g_ascii_isdigit (*p); p++)
    {
      digits = TRUE;
      n = n * 10 + (*p - '0');
      if (n > G_MAXINT32)
        return FALSE;
    }
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f' || *p == '\v')
    p++;
  if (!digits || *p != '\0')
    return FALSE;
  *value = (gint) (negative ? -n : n);
  return TRUE;
}

/* "HH:MM" as seconds from midnight (_parse_hhmm); FALSE when unusable. */
static gboolean
parse_hhmm (GVariant *value, gint *seconds)
{
  const gchar *text;
  gchar **parts;
  gint hour, minute;
  gboolean ok = FALSE;

  if (value == NULL || !g_variant_is_of_type (value, G_VARIANT_TYPE_STRING))
    return FALSE;
  text = g_variant_get_string (value, NULL);
  parts = g_strsplit (text, ":", -1);
  if (g_strv_length (parts) == 2 && parse_int_text (parts[0], &hour) && parse_int_text (parts[1], &minute) &&
      hour >= 0 && hour <= 23 && minute >= 0 && minute <= 59)
    {
      *seconds = hour * 3600 + minute * 60;
      ok = TRUE;
    }
  g_strfreev (parts);
  return ok;
}

gboolean
am_notify_quiet_hours (GVariant *config, gint *start, gint *end)
{
  GVariant *qh = dget (config, "quiet_hours", G_VARIANT_TYPE_VARDICT);
  GVariant *enabled, *s = NULL, *e = NULL;
  gboolean ok = FALSE;

  if (qh == NULL)
    return FALSE;
  enabled = dget (qh, "enabled", G_VARIANT_TYPE_BOOLEAN);
  if (enabled != NULL && !g_variant_get_boolean (enabled))
    goto out;
  s = dget (qh, "start", G_VARIANT_TYPE_STRING);
  e = dget (qh, "end", G_VARIANT_TYPE_STRING);
  {
    gint a = 0, b = 0;

    if (parse_hhmm (s, &a) && parse_hhmm (e, &b) && a != b)
      {
        *start = a;
        *end = b;
        ok = TRUE;
      }
  }
out:
  g_clear_pointer (&enabled, g_variant_unref);
  g_clear_pointer (&s, g_variant_unref);
  g_clear_pointer (&e, g_variant_unref);
  g_clear_pointer (&qh, g_variant_unref);
  return ok;
}

gboolean
am_notify_in_quiet_hours (GVariant *config, GDateTime *now)
{
  gint start, end, now_s;
  GDateTime *local = NULL;

  if (!am_notify_quiet_hours (config, &start, &end))
    return FALSE;
  if (now == NULL)
    now = local = g_date_time_new_now_local ();
  now_s = g_date_time_get_hour (now) * 3600 + g_date_time_get_minute (now) * 60 +
          (gint) g_date_time_get_seconds (now);
  g_clear_pointer (&local, g_date_time_unref);
  if (start < end)
    return start <= now_s && now_s < end;
  return now_s >= start || now_s < end;  /* crosses midnight */
}

/* Run gsettings get SCHEMA KEY and read a boolean: 1, 0, or -1 when it cannot be
 * told (a missing schema, an error or a timeout). gsettings is spawned as Python
 * spawns it, and killed after GS_TIMEOUT_MS. */
typedef struct {
  gboolean done;
  gchar *out;
} GsettingsRun;

static void
gsettings_done (GObject *source, GAsyncResult *result, gpointer data)
{
  GsettingsRun *run = data;
  GError *error = NULL;

  g_subprocess_communicate_utf8_finish (G_SUBPROCESS (source), result, &run->out, NULL, &error);
  g_clear_error (&error);
  run->done = TRUE;
}

typedef struct {
  GSubprocess *proc;
  GCancellable *cancel;
} GsettingsKill;

static gboolean
gsettings_timeout (gpointer data)
{
  GsettingsKill *kill = data;

  g_cancellable_cancel (kill->cancel);
  g_subprocess_send_signal (kill->proc, SIGKILL);
  return G_SOURCE_REMOVE;
}

static gint
gsettings_bool (const gchar *schema, const gchar *key)
{
  GError *error = NULL;
  GSubprocess *proc;
  GMainContext *ctx;
  GsettingsRun run = {FALSE, NULL};
  GsettingsKill kill;
  GSource *timer;
  gint result = -1;

  proc = g_subprocess_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                           &error, "gsettings", "get", schema, key, NULL);
  if (proc == NULL)
    {
      g_clear_error (&error);
      return -1;
    }
  ctx = g_main_context_new ();
  g_main_context_push_thread_default (ctx);
  kill.proc = proc;
  kill.cancel = g_cancellable_new ();
  g_subprocess_communicate_utf8_async (proc, NULL, kill.cancel, gsettings_done, &run);
  timer = g_timeout_source_new (GS_TIMEOUT_MS);
  g_source_set_callback (timer, gsettings_timeout, &kill, NULL);
  g_source_attach (timer, ctx);
  while (!run.done)
    g_main_context_iteration (ctx, TRUE);
  g_source_destroy (timer);
  g_source_unref (timer);
  g_subprocess_wait (proc, NULL, NULL);
  if (g_subprocess_get_if_exited (proc) && g_subprocess_get_exit_status (proc) == 0 && run.out != NULL)
    {
      gchar *text = g_strstrip (run.out);

      if (strcmp (text, "true") == 0)
        result = 1;
      else if (strcmp (text, "false") == 0)
        result = 0;
    }
  g_free (run.out);
  g_object_unref (kill.cancel);
  g_object_unref (proc);
  g_main_context_pop_thread_default (ctx);
  g_main_context_unref (ctx);
  return result;
}

gboolean
am_notify_desktop_dnd (gint inhibited, const gchar *server_name, const gchar *server_vendor)
{
  if (inhibited >= 0)
    return inhibited != 0;
  if ((server_name != NULL && strcmp (server_name, "gnome-shell") == 0) ||
      (server_vendor != NULL && strcmp (server_vendor, "gnome-shell") == 0) ||
      (server_vendor != NULL && strcmp (server_vendor, "GNOME") == 0))
    return gsettings_bool ("org.gnome.desktop.notifications", "show-banners") == 0;
  return FALSE;
}

/* ----- polling ----------------------------------------------------------- */

/* The notifications of a listNotifications reply that are dicts (notes). */
static GPtrArray *
notes_of (GVariant *res)
{
  GPtrArray *notes = g_ptr_array_new_with_free_func ((GDestroyNotify) g_variant_unref);
  GVariant *list = dget (res, "notifications", G_VARIANT_TYPE ("av"));
  gsize i;

  if (list == NULL)
    return notes;
  for (i = 0; i < g_variant_n_children (list); i++)
    {
      GVariant *child = g_variant_get_child_value (list, i);
      GVariant *inner = g_variant_get_variant (child);

      g_variant_unref (child);
      if (is_dict (inner))
        g_ptr_array_add (notes, inner);
      else
        g_variant_unref (inner);
    }
  g_variant_unref (list);
  return notes;
}

/* The newest indexedAt, or NULL (newest). New string. Python's max() of the
 * stamps; an empty stamp counts as none (top or EPOCH). */
static gchar *
newest_of (GPtrArray *notes)
{
  gchar *top = NULL;
  guint i;

  for (i = 0; i < notes->len; i++)
    {
      gchar *stamp = dstr (notes->pdata[i], "indexedAt");

      if (stamp != NULL && (top == NULL || strcmp (stamp, top) > 0))
        {
          g_free (top);
          top = stamp;
        }
      else
        g_free (stamp);
    }
  if (top != NULL && *top == '\0')
    g_clear_pointer (&top, g_free);
  return top;
}

/* ----- muted and blocked accounts ---------------------------------------- */

#define ACCOUNTS_PAGE_LIMIT 100
#define ACCOUNTS_MAX_PAGES 100

struct _AmNotifyAccounts
{
  GHashTable *mutes;   /* DIDs the user mutes (keys) */
  GHashTable *blocks;  /* DIDs the user blocks (keys) */
  wf_muted_list words; /* the user's muted words (mutedWordsPref) */
  gint64 fetched_us;   /* monotonic time of the last complete fetch */
  gboolean loaded;     /* a complete fetch has succeeded at least once */
};

AmNotifyAccounts *
am_notify_accounts_new (void)
{
  AmNotifyAccounts *accounts = g_new0 (AmNotifyAccounts, 1);

  accounts->mutes = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  accounts->blocks = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  return accounts;
}

gboolean
am_notify_accounts_loaded (const AmNotifyAccounts *accounts)
{
  return accounts != NULL && accounts->loaded;
}

void
am_notify_accounts_free (AmNotifyAccounts *accounts)
{
  if (accounts == NULL)
    return;
  g_hash_table_unref (accounts->mutes);
  g_hash_table_unref (accounts->blocks);
  g_free (accounts);
}

/* Every DID under key in one of the user's list endpoints, page by page (getMutes or
 * getBlocks, through the AppView). A new set, or NULL with error set. A list longer
 * than ACCOUNTS_MAX_PAGES is an error, never a silently partial filter. */
static GHashTable *
fetch_dids (AmSession *session, const gchar *nsid, const gchar *key, GError **error)
{
  GHashTable *dids = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  gchar *cursor = NULL;
  gint page;

  for (page = 0; page < ACCOUNTS_MAX_PAGES; page++)
    {
      GVariantBuilder builder;
      AmCallOptions options = {0};
      GVariant *params, *res, *list;
      gsize i;
      gchar *next;

      g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
      g_variant_builder_add (&builder, "{sv}", "limit", g_variant_new_int32 (ACCOUNTS_PAGE_LIMIT));
      if (cursor != NULL)
        g_variant_builder_add (&builder, "{sv}", "cursor", g_variant_new_string (cursor));
      params = g_variant_ref_sink (g_variant_builder_end (&builder));
      options.appview = TRUE;
      res = am_session_call (session, nsid, params, NULL, &options, error);
      g_variant_unref (params);
      if (res == NULL)
        {
          g_free (cursor);
          g_hash_table_unref (dids);
          return NULL;
        }

      list = dget (res, key, G_VARIANT_TYPE ("av"));
      for (i = 0; list != NULL && i < g_variant_n_children (list); i++)
        {
          GVariant *child = g_variant_get_child_value (list, i);
          GVariant *inner = g_variant_get_variant (child);

          if (is_dict (inner))
            {
              gchar *did = dstr (inner, "did");

              if (did != NULL && *did != '\0')
                g_hash_table_add (dids, did);
              else
                g_free (did);
            }
          g_variant_unref (inner);
          g_variant_unref (child);
        }
      if (list != NULL)
        g_variant_unref (list);

      next = dstr (res, "cursor");
      g_variant_unref (res);
      g_free (cursor);
      cursor = next;
      if (cursor == NULL || *cursor == '\0')
        {
          g_free (cursor);
          return dids;
        }
    }

  g_free (cursor);
  g_hash_table_unref (dids);
  g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s: more than %d pages", nsid, ACCOUNTS_MAX_PAGES);
  return NULL;
}

/* The user's muted words, read from app.bsky.actor.getPreferences through the AppView
 * and parsed by libwolfram (wf_actor_parse_preferences, then wf_muted_list_from_prefs).
 * The response is a GVariant here, so it is serialised back to JSON for the parser.
 * FALSE with error set when the call or the parse fails. */
static gboolean
fetch_muted_words (AmSession *session, wf_muted_list *list, GError **error)
{
  GVariantBuilder builder;
  AmCallOptions options = {0};
  GVariant *params, *res;
  gchar *json;
  gsize len = 0;
  wf_actor_preferences prefs;
  wf_status status;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  params = g_variant_ref_sink (g_variant_builder_end (&builder));
  options.appview = TRUE;
  res = am_session_call (session, "app.bsky.actor.getPreferences", params, NULL, &options, error);
  g_variant_unref (params);
  if (res == NULL)
    return FALSE;

  json = json_gvariant_serialize_data (res, &len);
  g_variant_unref (res);
  if (json == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "app.bsky.actor.getPreferences: unreadable reply");
      return FALSE;
    }

  memset (&prefs, 0, sizeof prefs);
  status = wf_actor_parse_preferences (json, len, &prefs);
  g_free (json);
  if (status != WF_OK)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "app.bsky.actor.getPreferences: unreadable preferences");
      return FALSE;
    }

  wf_muted_list_from_prefs (list, &prefs, g_get_real_time () / G_USEC_PER_SEC);
  wf_actor_preferences_free (&prefs);
  return TRUE;
}

void
am_notify_accounts_reset (AmNotifyAccounts *accounts)
{
  if (accounts == NULL)
    return;
  g_hash_table_remove_all (accounts->mutes);
  g_hash_table_remove_all (accounts->blocks);
  wf_muted_list_clear (&accounts->words);
  accounts->fetched_us = 0;
  accounts->loaded = FALSE;
}

gboolean
am_notify_accounts_refresh (AmNotifyAccounts *accounts, AmSession *session, gint64 now_us, GError **error)
{
  GHashTable *mutes, *blocks;
  wf_muted_list words;

  if (accounts == NULL || session == NULL)
    {
      set_invalid (error, "accounts refresh needs an account list and a session");
      return FALSE;
    }

  mutes = fetch_dids (session, "app.bsky.graph.getMutes", "mutes", error);
  if (mutes == NULL)
    return FALSE;
  blocks = fetch_dids (session, "app.bsky.graph.getBlocks", "blocks", error);
  if (blocks == NULL)
    {
      g_hash_table_unref (mutes);
      return FALSE;
    }
  if (!fetch_muted_words (session, &words, error))
    {
      g_hash_table_unref (mutes);
      g_hash_table_unref (blocks);
      return FALSE;
    }

  g_hash_table_unref (accounts->mutes);
  g_hash_table_unref (accounts->blocks);
  accounts->mutes = mutes;
  accounts->blocks = blocks;
  accounts->words = words;
  accounts->fetched_us = now_us;
  accounts->loaded = TRUE;
  return TRUE;
}

gboolean
am_notify_accounts_refresh_if_due (AmNotifyAccounts *accounts, AmSession *session, gint64 now_us, GError **error)
{
  if (accounts == NULL || session == NULL)
    {
      set_invalid (error, "accounts refresh needs an account list and a session");
      return FALSE;
    }
  if (accounts->loaded && now_us - accounts->fetched_us < (gint64) AM_NOTIFY_ACCOUNTS_REFRESH_SECONDS * G_USEC_PER_SEC)
    return TRUE;
  return am_notify_accounts_refresh (accounts, session, now_us, error);
}

/* A flag in the author's viewer state: a true boolean, or a non-empty URI (blocking). */
static gboolean
viewer_flag (GVariant *viewer, const gchar *key)
{
  GVariant *value;
  gboolean set = FALSE;

  value = dget (viewer, key, G_VARIANT_TYPE_BOOLEAN);
  if (value != NULL)
    {
      set = g_variant_get_boolean (value);
      g_variant_unref (value);
      return set;
    }
  value = dget (viewer, key, G_VARIANT_TYPE_STRING);
  if (value != NULL)
    {
      set = *g_variant_get_string (value, NULL) != '\0';
      g_variant_unref (value);
    }
  return set;
}

/* Whether the notification's author is muted, blocked by or blocking the user (the
 * author's viewer state, or the lists). libwolfram decides it: the author is a
 * notification subject, and only its mute and block causes are read. Labels and muted
 * words are not passed, so they play no part here (#7). */
/* A malloc'd copy: libwolfram frees label strings with free(). */
static char *
label_dup (const char *text)
{
  size_t len = strlen (text) + 1;
  char *copy = malloc (len);

  if (copy != NULL)
    memcpy (copy, text, len);
  return copy;
}

/* The labels on the author's profile view, as libwolfram labels (strings are
 * malloc'd; free the array with wf_mod_labels_free). A missing or odd list gives none. */
static void
author_labels (GVariant *author, wf_mod_label **labels, size_t *count)
{
  GVariant *list = dget (author, "labels", G_VARIANT_TYPE ("av"));
  size_t n = 0;
  guint i;

  *labels = NULL;
  *count = 0;
  if (list == NULL)
    return;
  *labels = calloc (g_variant_n_children (list) + 1, sizeof **labels);
  if (*labels == NULL)
    {
      g_variant_unref (list);
      return;
    }
  for (i = 0; i < g_variant_n_children (list); i++)
    {
      GVariant *child = g_variant_get_child_value (list, i);
      GVariant *item = g_variant_get_variant (child);
      gchar *src = dstr (item, "src");
      gchar *uri = dstr (item, "uri");
      gchar *val = dstr (item, "val");
      gchar *cts = dstr (item, "cts");

      if (val != NULL)
        {
          wf_mod_label *label = &(*labels)[n++];
          label->src = src ? label_dup (src) : label_dup ("");
          label->uri = uri ? label_dup (uri) : label_dup ("");
          label->val = label_dup (val);
          label->cts = cts ? label_dup (cts) : label_dup ("");
          label->neg = dbool (item, "neg");
        }
      g_free (src);
      g_free (uri);
      g_free (val);
      g_free (cts);
      g_variant_unref (item);
      g_variant_unref (child);
    }
  *count = n;
  g_variant_unref (list);
}

static gboolean
author_hidden (GVariant *notification, const AmNotifyAccounts *accounts, const wf_mod_opts *moderation)
{
  GVariant *author = dget (notification, "author", G_VARIANT_TYPE_VARDICT);
  GVariant *viewer = dget (author, "viewer", G_VARIANT_TYPE_VARDICT);
  gchar *did = dstr (author, "did");
  gchar *handle = dstr (author, "handle");
  gboolean listed_mute = FALSE, listed_block = FALSE, hidden = FALSE;
  wf_mod_subject_post subject;
  wf_mod_decision decision;
  wf_mod_opts none;
  wf_mod_label *labels = NULL;
  size_t label_count = 0;

  if (did != NULL && accounts != NULL)
    {
      listed_mute = g_hash_table_contains (accounts->mutes, did);
      listed_block = g_hash_table_contains (accounts->blocks, did);
    }
  author_labels (author, &labels, &label_count);

  memset (&subject, 0, sizeof subject);
  memset (&decision, 0, sizeof decision);
  memset (&none, 0, sizeof none);
  subject.uri = "";
  subject.author.did = did != NULL ? did : "";
  subject.author.handle = handle;
  /* decide_account reads only whether these are set. The block record URI is not
   * in the lists, so a fixed non-empty value stands for "blocking". */
  subject.author.viewer.muted = (listed_mute || viewer_flag (viewer, "muted")) ? "true" : NULL;
  subject.author.viewer.blocking = (listed_block || viewer_flag (viewer, "blocking")) ? "block" : NULL;
  subject.author.viewer.blocked_by = viewer_flag (viewer, "blockedBy") ? "true" : NULL;

  subject.author.labels = labels;
  subject.author.label_count = label_count;

  /* Mutes and blocks need no preferences, so they apply even without them (zeroed
   * options). Without preferences, an author with labels is left out, since a warned
   * label must never reach the lock screen; unlabelled authors still show. */
  if (wf_mod_decide_notification (&decision, &subject, moderation != NULL ? moderation : &none) == WF_OK)
    {
      wf_mod_ui ui;

      hidden = wf_mod_decision_muted (&decision) || wf_mod_decision_blocked (&decision);
      if (moderation == NULL)
        hidden = hidden || label_count > 0;
      else if (wf_mod_decision_ui (&decision, WF_MOD_CTX_CONTENT_LIST, &ui) == WF_OK)
        {
          /* A blur or a filter drops the item: warned text is never shown in a notification. */
          hidden = hidden || ui.filter_count > 0 || ui.blur_count > 0;
          wf_mod_ui_free (&ui);
        }
      else
        hidden = hidden || label_count > 0;
    }
  else
    hidden = label_count > 0;
  wf_mod_decision_free (&decision);
  wf_mod_labels_free (labels, label_count);

  g_free (did);
  g_free (handle);
  if (viewer != NULL)
    g_variant_unref (viewer);
  if (author != NULL)
    g_variant_unref (author);
  return hidden;
}

/* Whether the notification's record text matches one of the user's muted words
 * (wf_muted_list_match, rules in muted_words.h: case-insensitive; a single word
 * matches whole words only). Only the record text is matched, so a notification
 * without one (like, repost, follow) is never hidden this way. Hashtag (tag)
 * words are not matched: the facets are not read here. An author the viewer follows
 * is exempt from exclude-following words (viewer.following). */
static gboolean
muted_word_hidden (GVariant *notification, const AmNotifyAccounts *accounts)
{
  GVariant *record = dget (notification, "record", G_VARIANT_TYPE_VARDICT);
  GVariant *author = dget (notification, "author", G_VARIANT_TYPE_VARDICT);
  GVariant *viewer = dget (author, "viewer", G_VARIANT_TYPE_VARDICT);
  gchar *text = dstr (record, "text");
  gboolean hidden;

  hidden = wf_muted_list_match (&accounts->words, text, NULL, 0, viewer_flag (viewer, "following"));

  g_free (text);
  if (viewer != NULL)
    g_variant_unref (viewer);
  if (author != NULL)
    g_variant_unref (author);
  if (record != NULL)
    g_variant_unref (record);
  return hidden;
}

/* Whether the enabled plugins keep the notification (plugin.h). Asked last, after the
 * mute, block, word and type checks, so a plugin only ever sees what would be shown,
 * and it can only drop. */
static gboolean
plugins_keep (AmPlugins *plugins, GVariant *notification, const AmNotifyItem *item)
{
  GVariant *record, *author;
  gchar *text, *handle;
  AmPluginNotification event;
  gboolean keep;

  if (plugins == NULL)
    return TRUE;
  record = dget (notification, "record", G_VARIANT_TYPE_VARDICT);
  author = dget (notification, "author", G_VARIANT_TYPE_VARDICT);
  text = dstr (record, "text");
  handle = dstr (author, "handle");
  event.kind = item->reason;
  event.author = handle;
  event.text = text;
  keep = am_plugins_notification_keep (plugins, &event);

  g_free (handle);
  g_free (text);
  if (author != NULL)
    g_variant_unref (author);
  if (record != NULL)
    g_variant_unref (record);
  return keep;
}

/* Notifications newer than the cursor, oldest first (new_items). Those of muted or
 * blocked accounts, and those matching a muted word, are left out here, before they
 * can be shown or held. Enabled plugins may drop more (plugins_keep). */
static GPtrArray *
new_items (GPtrArray *notes, const gchar *cursor, const gchar *web_client, const gchar * const *muted,
           const AmNotifyAccounts *accounts, const wf_mod_opts *moderation, AmPlugins *plugins)
{
  GPtrArray *items = g_ptr_array_new_with_free_func (item_free);
  guint i;

  for (i = 0; i < notes->len; i++)
    {
      AmNotifyItem *item = item_new ();

      if (author_hidden (notes->pdata[i], accounts, moderation) ||
          (accounts != NULL && muted_word_hidden (notes->pdata[i], accounts)))
        {
          item_free (item);
          continue;
        }
      if (am_notify_describe (notes->pdata[i], web_client, item, NULL) &&
          (muted == NULL || !g_strv_contains (muted, item->reason)) &&
          (cursor == NULL || strcmp (item->indexed_at, cursor) > 0) &&
          plugins_keep (plugins, notes->pdata[i], item))
        g_ptr_array_add (items, item);
      else
        item_free (item);
    }
  sort_by_indexed_at (items);
  return items;
}

/* The summary of several notifications (summary_item), owned by the caller's item. */
static gboolean
show_summary (GPtrArray *waiting, const gchar *web_client, gint count, const gchar *reason,
              AmNotifyShowFunc show, gpointer show_data, GError **error)
{
  AmNotifyItem summary = {0};
  gboolean ok;

  if (!am_notify_summary_item (waiting, web_client, count, reason, &summary, error))
    return FALSE;
  ok = show (&summary, show_data, error);
  am_notify_item_clear (&summary);
  return ok;
}

/* The new held list (Python's latest/waiting in a hold): waiting then items, the
 * last three of each reason kept, grouped by reason in the order each reason was
 * first seen, then sorted by indexed_at. Both arrays give up every item: the
 * kept ones are returned, the rest are freed, and the sources end up empty. */
static GPtrArray *
hold_merge (GPtrArray *waiting, GPtrArray *items)
{
  GPtrArray *all = g_ptr_array_new ();
  GPtrArray *merged = g_ptr_array_new_with_free_func (item_free);
  GPtrArray *reasons = g_ptr_array_new ();   /* borrowed reason strings, first seen first */
  gboolean *keep;
  guint i, r, n;

  for (i = 0; i < waiting->len; i++)
    g_ptr_array_add (all, waiting->pdata[i]);
  for (i = 0; i < items->len; i++)
    g_ptr_array_add (all, items->pdata[i]);
  keep = g_new0 (gboolean, all->len + 1);
  for (i = 0; i < all->len; i++)
    {
      AmNotifyItem *item = all->pdata[i];
      guint later = 0;

      for (n = i + 1; n < all->len; n++)
        if (strcmp (((AmNotifyItem *) all->pdata[n])->reason, item->reason) == 0)
          later++;
      keep[i] = later < 3;
      for (r = 0; r < reasons->len; r++)
        if (strcmp (reasons->pdata[r], item->reason) == 0)
          break;
      if (r == reasons->len)
        g_ptr_array_add (reasons, item->reason);
    }
  for (r = 0; r < reasons->len; r++)
    for (i = 0; i < all->len; i++)
      {
        AmNotifyItem *item = all->pdata[i];

        if (keep[i] && strcmp (reasons->pdata[r], item->reason) == 0)
          g_ptr_array_add (merged, item);
      }
  for (i = 0; i < all->len; i++)
    if (!keep[i])
      item_free (all->pdata[i]);
  /* Ownership has moved: clear the sources so unref frees nothing twice. */
  for (i = 0; i < waiting->len; i++)
    waiting->pdata[i] = NULL;
  for (i = 0; i < items->len; i++)
    items->pdata[i] = NULL;
  sort_by_indexed_at (merged);
  g_free (keep);
  g_ptr_array_unref (reasons);
  g_ptr_array_unref (all);
  return merged;
}

/* The shared body of poll, run under the lock (_poll). Returns the count, or -1. */
static gint
poll_with_notes (GPtrArray *notes, AmNotifyCursor *cursor, const gchar *web_client,
                 AmNotifyShowFunc show, gpointer show_data, const gchar * const *muted,
                 const AmNotifyAccounts *accounts, const wf_mod_opts *moderation, gboolean hold,
                 gboolean drop, GError **error)
{
  gchar *last = am_notify_cursor_load (cursor, error);
  gchar *top = newest_of (notes);
  gchar *newest_seen = NULL;
  GHashTable *counts = NULL;
  GPtrArray *waiting = NULL, *items = NULL;
  gdouble since = -1;
  gboolean fresh;
  guint held = 0, total;
  gint result = -1;
  GHashTableIter iter;
  gpointer key, val;

  if (last == NULL)
    {
      /* First run: start from the newest existing notification, or the epoch for an
       * account with none. Nothing is shown. */
      if (am_notify_cursor_save (cursor, top != NULL ? top : AM_NOTIFY_EPOCH, FALSE, error))
        result = 0;
      goto out;
    }

  items = new_items (notes, last, web_client, muted, accounts, moderation, cursor->plugins);
  newest_seen = (top != NULL && strcmp (top, last) > 0) ? g_strdup (top) : g_strdup (last);
  am_notify_cursor_load_held (cursor, &counts, &waiting, &since, NULL);
  /* A type may have been turned off since it was held. */
  if (muted != NULL)
    {
      guint i;

      g_hash_table_iter_init (&iter, counts);
      while (g_hash_table_iter_next (&iter, &key, &val))
        if (g_strv_contains (muted, key))
          g_hash_table_iter_remove (&iter);
      for (i = 0; i < waiting->len;)
        if (g_strv_contains (muted, ((AmNotifyItem *) waiting->pdata[i])->reason))
          g_ptr_array_remove_index (waiting, i);
        else
          i++;
    }

  if (hold)
    {
      guint i;

      if (drop)
        {
          g_hash_table_remove_all (counts);
          g_ptr_array_set_size (waiting, 0);
        }
      else
        {
          for (i = 0; i < items->len; i++)
            {
              AmNotifyItem *item = items->pdata[i];
              guint n = GPOINTER_TO_UINT (g_hash_table_lookup (counts, item->reason));

              g_hash_table_replace (counts, g_strdup (item->reason), GUINT_TO_POINTER (n + 1));
            }
          {
            GPtrArray *merged = hold_merge (waiting, items);

            g_ptr_array_unref (waiting);
            waiting = merged;
          }
        }
      result = (gint) items->len;
      if (!state_save_held (cursor, newest_seen, counts, waiting, error))
        result = -1;
      goto out;
    }

  fresh = since >= 0 && (gdouble) g_get_real_time () / G_USEC_PER_SEC - since < AM_NOTIFY_HOLD_FRESH_SECONDS;
  if (drop && fresh)
    {
      g_ptr_array_set_size (items, 0);
      g_hash_table_remove_all (counts);
      g_ptr_array_set_size (waiting, 0);
    }
  g_hash_table_iter_init (&iter, counts);
  while (g_hash_table_iter_next (&iter, &key, &val))
    held += GPOINTER_TO_UINT (val);
  total = held + items->len;
  {
    guint i;

    /* waiting += items; the items array gives its pointers up. */
    for (i = 0; i < items->len; i++)
      {
        g_ptr_array_add (waiting, items->pdata[i]);
        items->pdata[i] = NULL;
      }
  }

  if (total > 1 && (held > 0 || fresh))
    {
      /* However few, what was held comes out as a single quiet notification. */
      if (!show_summary (waiting, web_client, (gint) total, "", show, show_data, error))
        goto out;
    }
  else if (total > AM_NOTIFY_MAX_INDIVIDUAL)
    {
      const gchar *urgent = "";
      guint i;

      for (i = 0; i < waiting->len && urgent[0] == '\0'; i++)
        {
          const gchar *reason = ((AmNotifyItem *) waiting->pdata[i])->reason;

          if (str_in (reason, NORMAL_URGENCY_REASONS))
            urgent = reason;
        }
      if (!show_summary (waiting, web_client, (gint) total, urgent, show, show_data, error))
        goto out;
    }
  else
    {
      guint i;

      for (i = 0; i < waiting->len; i++)
        {
          AmNotifyItem *item = waiting->pdata[i];

          if (!show (item, show_data, error))
            goto out;
          /* Advance as each one is shown, so a server that fails part-way never
           * makes the earlier ones repeat. */
          if (held == 0 && !am_notify_cursor_save (cursor, item->indexed_at, FALSE, error))
            goto out;
        }
    }
  /* Only now, so a failed show keeps what was held for the next try. */
  if ((since >= 0 || strcmp (newest_seen, last) != 0) &&
      !am_notify_cursor_save (cursor, newest_seen, TRUE, error))
    goto out;
  result = (gint) total;

out:
  g_free (last);
  g_free (top);
  g_free (newest_seen);
  if (counts != NULL)
    g_hash_table_unref (counts);
  if (waiting != NULL)
    g_ptr_array_unref (waiting);
  if (items != NULL)
    g_ptr_array_unref (items);
  return result;
}

gint
am_notify_poll (AmSession *session, AmNotifyCursor *cursor, const gchar *web_client,
                AmNotifyShowFunc show, gpointer show_data, const gchar * const *muted,
                AmNotifyAccounts *accounts, gboolean hold, gboolean drop, const gchar *did, GError **error)
{
  gint fd;
  GVariant *params, *res;
  GVariantBuilder builder;
  AmCallOptions options = {0};
  GPtrArray *notes;
  gchar *account;
  gint result;
  GError *refresh_error = NULL;
  wf_mod_opts moderation;
  gboolean have_moderation = FALSE;

  if (session == NULL || cursor == NULL || show == NULL)
    {
      set_invalid (error, "poll needs a session, a cursor and a show function");
      return -1;
    }

  /* The mute and block lists come first, off the lock. Stale lists are used when a
   * refresh fails; lists that have never loaded fail the poll, so a blocked account's
   * notification is never shown because its list could not be read. */
  if (accounts != NULL &&
      !am_notify_accounts_refresh_if_due (accounts, session, g_get_monotonic_time (), &refresh_error))
    {
      if (!accounts->loaded)
        {
          g_propagate_error (error, refresh_error);
          return -1;
        }
      g_clear_error (&refresh_error);
    }

  /* Bind and, when holding, record the hold, under the lock. The lock is released
   * before the network, so a command never waits on a slow server. */
  fd = lock_acquire (cursor, error);
  if (fd < 0)
    return -1;
  if (!am_notify_cursor_bind (cursor, did, error))
    {
      lock_release (fd);
      return -1;
    }
  if (hold)
    {
      /* mark_hold: record the hold now, so it is on file even if the fetch fails. */
      GHashTable *counts = NULL;
      GPtrArray *waiting = NULL;
      gdouble since = -1;
      gchar *value = am_notify_cursor_load (cursor, NULL);

      am_notify_cursor_load_held (cursor, &counts, &waiting, &since, NULL);
      if (value != NULL)
        state_save_held (cursor, value, counts, waiting, NULL);
      g_free (value);
      g_hash_table_unref (counts);
      g_ptr_array_unref (waiting);
    }
  lock_release (fd);

  /* The label moderation options come first, off the lock: the subscribed labelers
   * they name go out with the notification query (atproto-accept-labelers). A failure
   * is not a poll failure: the poll goes on with no preferences, and new_items then
   * leaves out authors that carry labels. */
  if (am_session_moderation_load (session, &moderation, &refresh_error))
    have_moderation = TRUE;
  else
    {
      g_message ("label moderation preferences unavailable: %s", refresh_error->message);
      g_clear_error (&refresh_error);
    }
  am_session_set_accept_labelers (session, have_moderation ? &moderation : NULL);

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", "limit", g_variant_new_int32 (REQUEST_LIMIT));
  params = g_variant_ref_sink (g_variant_builder_end (&builder));
  options.appview = TRUE;
  res = am_session_call (session, "app.bsky.notification.listNotifications", params, NULL, &options, error);
  g_variant_unref (params);
  if (res == NULL)
    {
      if (have_moderation)
        am_moderation_opts_free (&moderation);
      return -1;
    }

  notes = notes_of (res);
  g_variant_unref (res);

  fd = lock_acquire (cursor, error);
  if (fd < 0)
    {
      g_ptr_array_unref (notes);
      if (have_moderation)
        am_moderation_opts_free (&moderation);
      return -1;
    }
  account = am_notify_cursor_account (cursor, NULL);
  if (did != NULL && *did != '\0' && g_strcmp0 (account, did) != 0)
    {
      /* The state was reset or taken over while the fetch was out: discard it. */
      g_free (account);
      lock_release (fd);
      g_ptr_array_unref (notes);
      if (have_moderation)
        am_moderation_opts_free (&moderation);
      return 0;
    }
  g_free (account);
  result = poll_with_notes (notes, cursor, web_client, show, show_data, muted, accounts,
                            have_moderation ? &moderation : NULL, hold, drop, error);
  if (have_moderation)
    am_moderation_opts_free (&moderation);
  lock_release (fd);
  g_ptr_array_unref (notes);
  return result;
}

/* ----- desktop notifications --------------------------------------------- */

static void on_action_invoked (GDBusConnection *conn, const gchar *sender, const gchar *path,
                               const gchar *iface, const gchar *signal, GVariant *params, gpointer data);
static void on_notification_closed (GDBusConnection *conn, const gchar *sender, const gchar *path,
                                    const gchar *iface, const gchar *signal, GVariant *params, gpointer data);

static gboolean
server_has_markup (GDBusConnection *bus)
{
  GVariant *reply;
  const gchar **caps = NULL;
  gboolean found = FALSE;
  gsize i;

  reply = g_dbus_connection_call_sync (bus, NOTIFY_BUS, NOTIFY_PATH, NOTIFY_IFACE, "GetCapabilities", NULL,
                                       G_VARIANT_TYPE ("(as)"), G_DBUS_CALL_FLAGS_NONE, DBUS_TIMEOUT_MS,
                                       NULL, NULL);
  if (reply == NULL)
    return FALSE;
  g_variant_get (reply, "(^a&s)", &caps);
  for (i = 0; caps != NULL && caps[i] != NULL; i++)
    if (strcmp (caps[i], "body-markup") == 0)
      found = TRUE;
  g_free (caps);
  g_variant_unref (reply);
  return found;
}

AmNotifier *
am_notifier_new (AmNotifyOpenFunc open_url, gpointer open_data, const gchar *app_name, GError **error)
{
  AmNotifier *n;
  GDBusConnection *bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, error);

  if (bus == NULL)
    return NULL;
  n = g_new0 (AmNotifier, 1);
  n->bus = bus;
  n->open_url = open_url;
  n->open_data = open_data;
  n->app_name = g_strdup (app_name != NULL ? app_name : AM_NOTIFY_APP_NAME);
  n->urls = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, g_free);
  n->markup = server_has_markup (bus);
  n->sub_action = g_dbus_connection_signal_subscribe (bus, NOTIFY_BUS, NOTIFY_IFACE, "ActionInvoked",
                                                      NOTIFY_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                                      on_action_invoked, n, NULL);
  n->sub_closed = g_dbus_connection_signal_subscribe (bus, NOTIFY_BUS, NOTIFY_IFACE, "NotificationClosed",
                                                      NOTIFY_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                                      on_notification_closed, n, NULL);
  return n;
}

void
am_notifier_free (AmNotifier *notifier)
{
  if (notifier == NULL)
    return;
  g_dbus_connection_signal_unsubscribe (notifier->bus, notifier->sub_action);
  g_dbus_connection_signal_unsubscribe (notifier->bus, notifier->sub_closed);
  g_hash_table_destroy (notifier->urls);
  g_free (notifier->app_name);
  g_object_unref (notifier->bus);
  g_free (notifier);
}

gboolean
am_notifier_do_not_disturb (AmNotifier *notifier)
{
  GVariant *reply;
  gint inhibited = -1;
  const gchar *name = NULL, *vendor = NULL, *version = NULL, *spec = NULL;
  gboolean result;

  reply = g_dbus_connection_call_sync (notifier->bus, NOTIFY_BUS, NOTIFY_PATH,
                                       "org.freedesktop.DBus.Properties", "Get",
                                       g_variant_new ("(ss)", NOTIFY_IFACE, "Inhibited"),
                                       G_VARIANT_TYPE ("(v)"), G_DBUS_CALL_FLAGS_NONE, DBUS_TIMEOUT_MS,
                                       NULL, NULL);
  if (reply != NULL)
    {
      GVariant *value = g_variant_get_child_value (reply, 0);
      GVariant *inner = g_variant_get_variant (value);

      if (g_variant_is_of_type (inner, G_VARIANT_TYPE_BOOLEAN))
        inhibited = g_variant_get_boolean (inner) ? 1 : 0;
      else
        inhibited = 0;
      g_variant_unref (inner);
      g_variant_unref (value);
      g_variant_unref (reply);
      return am_notify_desktop_dnd (inhibited, NULL, NULL);
    }

  reply = g_dbus_connection_call_sync (notifier->bus, NOTIFY_BUS, NOTIFY_PATH, NOTIFY_IFACE,
                                       "GetServerInformation", NULL, G_VARIANT_TYPE ("(ssss)"),
                                       G_DBUS_CALL_FLAGS_NONE, DBUS_TIMEOUT_MS, NULL, NULL);
  if (reply == NULL)
    return FALSE;
  g_variant_get (reply, "(&s&s&s&s)", &name, &vendor, &version, &spec);
  result = am_notify_desktop_dnd (-1, name, vendor);
  g_variant_unref (reply);
  return result;
}

gboolean
am_notifier_show (AmNotifier *notifier, const AmNotifyItem *item, GError **error)
{
  const gchar *none[] = {NULL};
  const gchar *actions[] = {"default", "Open", NULL};
  gboolean has_url = item->url != NULL && *item->url != '\0';
  gchar *body;
  GVariantBuilder hints;
  GVariant *reply;
  guint32 nid = 0;

  body = notifier->markup ? escape_markup (item->body != NULL ? item->body : "")
                          : g_strdup (item->body != NULL ? item->body : "");
  g_variant_builder_init (&hints, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&hints, "{sv}", "desktop-entry", g_variant_new_string (AM_NOTIFY_DESKTOP_ENTRY));
  g_variant_builder_add (&hints, "{sv}", "category", g_variant_new_string ("im.received"));
  g_variant_builder_add (&hints, "{sv}", "urgency", g_variant_new_byte (am_notify_urgency_for (item->reason)));

  reply = g_dbus_connection_call_sync (
      notifier->bus, NOTIFY_BUS, NOTIFY_PATH, NOTIFY_IFACE, "Notify",
      g_variant_new ("(susss^as@a{sv}i)", notifier->app_name, 0u, "", item->summary, body,
                     has_url ? actions : none, g_variant_builder_end (&hints), (gint32) -1),
      G_VARIANT_TYPE ("(u)"), G_DBUS_CALL_FLAGS_NONE, DBUS_NOTIFY_TIMEOUT_MS, NULL, error);
  g_free (body);
  if (reply == NULL)
    return FALSE;
  g_variant_get (reply, "(u)", &nid);
  g_variant_unref (reply);
  if (has_url)
    g_hash_table_replace (notifier->urls, GUINT_TO_POINTER (nid), g_strdup (item->url));
  return TRUE;
}

static void
on_action_invoked (GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
                   const gchar *signal, GVariant *params, gpointer data)
{
  AmNotifier *n = data;
  guint32 nid = 0;
  const gchar *action = NULL;
  gchar *url;
  GError *error = NULL;

  (void) conn; (void) sender; (void) path; (void) iface; (void) signal;
  g_variant_get (params, "(u&s)", &nid, &action);
  url = g_hash_table_lookup (n->urls, GUINT_TO_POINTER (nid));
  if (url != NULL)
    {
      /* The entry is taken out before the link opens, as Python's pop does. */
      gchar *owned = g_strdup (url);

      g_hash_table_remove (n->urls, GUINT_TO_POINTER (nid));
      if (strcmp (action, "default") == 0 && n->open_url != NULL &&
          !n->open_url (owned, n->open_data, &error))
        {
          g_warning ("opening a notification link failed: %s", error->message);
          g_clear_error (&error);
        }
      g_free (owned);
    }
}

static void
on_notification_closed (GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
                        const gchar *signal, GVariant *params, gpointer data)
{
  AmNotifier *n = data;
  guint32 nid = 0, reason = 0;

  (void) conn; (void) sender; (void) path; (void) iface; (void) signal;
  g_variant_get (params, "(uu)", &nid, &reason);
  g_hash_table_remove (n->urls, GUINT_TO_POINTER (nid));
}
