#define _DEFAULT_SOURCE  /* O_NOFOLLOW and O_CLOEXEC are POSIX, not C11 */

#include "queue.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

#define QUEUE_DIRNAME "queue"
#define ITEM_SUFFIX ".json"
#define ITEM_ID_MAX 64
#define BACKOFF_BASE_SECONDS 60
#define BACKOFF_MAX_SECONDS (6 * 60 * 60)
#define BACKOFF_MAX_SHIFT 20

/* ---- lifecycle ------------------------------------------------------------ */

void
am_queue_item_free (AmQueueItem *item)
{
  if (item == NULL)
    return;
  g_free (item->id);
  g_free (item->text);
  g_free (item->created);
  g_free (item->key);
  g_free (item->status);
  g_free (item->last_error);
  g_free (item);
}

/* ---- paths and checks ----------------------------------------------------- */

static gboolean
id_valid (const gchar *id)
{
  gsize i;
  gsize len;

  if (id == NULL)
    return FALSE;
  len = strlen (id);
  if (len == 0 || len > ITEM_ID_MAX)
    return FALSE;
  for (i = 0; i < len; i++)
    if (!g_ascii_isalnum (id[i]) && id[i] != '-' && id[i] != '_')
      return FALSE;
  return TRUE;
}

static gboolean
state_dir_ok (const gchar *state_dir, GError **error)
{
  if (state_dir != NULL && *state_dir != '\0')
    return TRUE;
  g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "no state directory");
  return FALSE;
}

static gboolean
id_ok (const gchar *id, GError **error)
{
  if (id_valid (id))
    return TRUE;
  g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT,
               "a queue id is 1 to %d letters, digits, '-' or '_'", ITEM_ID_MAX);
  return FALSE;
}

static gchar *
queue_dir (const gchar *state_dir)
{
  return g_build_filename (state_dir, QUEUE_DIRNAME, NULL);
}

static gchar *
item_path (const gchar *state_dir, const gchar *id)
{
  gchar *dir = queue_dir (state_dir);
  gchar *name = g_strconcat (id, ITEM_SUFFIX, NULL);
  gchar *path = g_build_filename (dir, name, NULL);

  g_free (dir);
  g_free (name);
  return path;
}

static gchar *
now_iso (void)
{
  GDateTime *now = g_date_time_new_now_utc ();
  gchar *text = g_date_time_format_iso8601 (now);

  g_date_time_unref (now);
  return text;
}

/* ---- JSON ----------------------------------------------------------------- */

static void
add_string_member (JsonBuilder *b, const gchar *name, const gchar *value)
{
  json_builder_set_member_name (b, name);
  json_builder_add_string_value (b, value);
}

static gchar *
item_to_json (const AmQueueItem *q, gsize *len)
{
  JsonBuilder *b = json_builder_new ();
  JsonGenerator *gen = json_generator_new ();
  JsonNode *root;
  gchar *data;

  json_builder_begin_object (b);
  add_string_member (b, "id", q->id);
  add_string_member (b, "text", q->text);
  add_string_member (b, "created", q->created);
  add_string_member (b, "key", q->key);
  json_builder_set_member_name (b, "attempts");
  json_builder_add_int_value (b, (gint64) q->attempts);
  json_builder_set_member_name (b, "next_attempt");
  json_builder_add_int_value (b, q->next_attempt);
  add_string_member (b, "status", q->status);
  add_string_member (b, "last_error", q->last_error != NULL ? q->last_error : "");
  json_builder_end_object (b);

  root = json_builder_get_root (b);
  json_generator_set_root (gen, root);
  json_generator_set_pretty (gen, TRUE);
  data = json_generator_to_data (gen, len);
  json_node_free (root);
  g_object_unref (gen);
  g_object_unref (b);
  return data;
}

/* A string member, or NULL when it is missing or not a string. */
static gchar *
object_string (JsonObject *o, const gchar *name)
{
  JsonNode *n;

  if (!json_object_has_member (o, name))
    return NULL;
  n = json_object_get_member (o, name);
  if (!JSON_NODE_HOLDS_VALUE (n) || json_node_get_value_type (n) != G_TYPE_STRING)
    return NULL;
  return g_strdup (json_node_get_string (n));
}

/* An integer member; FALSE when it is missing or not an integer. */
static gboolean
object_int (JsonObject *o, const gchar *name, gint64 *value)
{
  JsonNode *n;

  if (!json_object_has_member (o, name))
    return FALSE;
  n = json_object_get_member (o, name);
  if (!JSON_NODE_HOLDS_VALUE (n) || json_node_get_value_type (n) != G_TYPE_INT64)
    return FALSE;
  *value = json_node_get_int (n);
  return TRUE;
}

static gboolean
status_valid (const gchar *status)
{
  return g_strcmp0 (status, AM_QUEUE_QUEUED) == 0 || g_strcmp0 (status, AM_QUEUE_FAILED) == 0;
}

static AmQueueItem *
item_from_json (const gchar *data, gsize len, const gchar *expected_id, GError **error)
{
  JsonParser *parser = json_parser_new ();
  JsonNode *root;
  JsonObject *o;
  AmQueueItem *q = NULL;
  gint64 attempts = -1;
  gint64 next = 0;

  if (!json_parser_load_from_data (parser, data, (gssize) len, error))
    goto out;
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "a queued post is a JSON object");
      goto out;
    }
  o = json_node_get_object (root);
  q = g_new0 (AmQueueItem, 1);
  q->id = object_string (o, "id");
  q->text = object_string (o, "text");
  q->created = object_string (o, "created");
  q->key = object_string (o, "key");
  q->status = object_string (o, "status");
  q->last_error = object_string (o, "last_error");
  if (q->last_error != NULL && *q->last_error == '\0')
    g_clear_pointer (&q->last_error, g_free);
  if (q->id == NULL || q->text == NULL || q->created == NULL || q->key == NULL || q->status == NULL
      || g_strcmp0 (q->id, expected_id) != 0 || !status_valid (q->status)
      || !object_int (o, "attempts", &attempts) || attempts < 0
      || !object_int (o, "next_attempt", &next))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "the queue file is not a queued post with its own id");
      goto fail;
    }
  q->attempts = (guint) attempts;
  q->next_attempt = next;
  g_object_unref (parser);
  return q;

fail:
  am_queue_item_free (q);
  q = NULL;
out:
  g_object_unref (parser);
  return q;
}

/* ---- files ---------------------------------------------------------------- */

/* Read a queue file, refusing anything that is not a plain file the owner alone can read.
 * O_NOFOLLOW makes a symlink an error rather than a read through it. */
static gboolean
read_item_file (const gchar *path, const gchar *id, gchar **data, gsize *len, GError **error)
{
  struct stat st;
  GString *buf;
  gchar chunk[4096];
  gint fd;

  fd = open (path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot read queued post %s: %s", id, g_strerror (errno));
      return FALSE;
    }
  if (fstat (fd, &st) != 0 || !S_ISREG (st.st_mode))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "queued post %s is not a regular file", id);
      close (fd);
      return FALSE;
    }
  if ((st.st_mode & (S_IRGRP | S_IROTH)) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED,
                   "queued post %s is readable by other users, so it is not read (chmod 600 it)", id);
      close (fd);
      return FALSE;
    }
  buf = g_string_new (NULL);
  for (;;)
    {
      ssize_t n = read (fd, chunk, sizeof chunk);

      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0)
        {
          g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot read queued post %s: %s", id, g_strerror (errno));
          g_string_free (buf, TRUE);
          close (fd);
          return FALSE;
        }
      if (n == 0)
        break;
      g_string_append_len (buf, chunk, n);
    }
  close (fd);
  *len = buf->len;
  *data = g_string_free (buf, FALSE);
  return TRUE;
}

static gboolean
write_all (gint fd, const gchar *data, gsize len)
{
  gsize off = 0;

  while (off < len)
    {
      ssize_t w = write (fd, data + off, len - off);

      if (w < 0 && errno == EINTR)
        continue;
      if (w <= 0)
        return FALSE;
      off += (gsize) w;
    }
  return TRUE;
}

/* Write to a temporary file in the same directory, then rename it over path. The temporary
 * name starts with a dot and does not end in .json, so a listing never sees it. */
static gboolean
write_atomic (const gchar *path, const gchar *data, gsize len, GError **error)
{
  gchar *dir = g_path_get_dirname (path);
  gchar *base = g_path_get_basename (path);
  gchar *tmpl = g_strdup_printf ("%s/.%s.XXXXXX", dir, base);
  gboolean ok;
  gint fd;
  gint saved = 0;

  fd = g_mkstemp (tmpl);
  if (fd < 0)
    {
      saved = errno;
      ok = FALSE;
    }
  else
    {
      ok = write_all (fd, data, len) && fchmod (fd, 0600) == 0 && fsync (fd) == 0;
      if (!ok)
        saved = errno;
      if (close (fd) != 0 && ok)
        {
          ok = FALSE;
          saved = errno;
        }
      if (ok && rename (tmpl, path) != 0)
        {
          ok = FALSE;
          saved = errno;
        }
      if (!ok)
        g_unlink (tmpl);
    }
  if (!ok)
    g_set_error (error, AM_ERROR, AM_ERROR_LOCAL_WRITE, "cannot write %s: %s", path, g_strerror (saved));
  g_free (tmpl);
  g_free (base);
  g_free (dir);
  return ok;
}

/* Save an item under state_dir, creating the 0700 directory if needed. */
static gboolean
item_save (const gchar *state_dir, const AmQueueItem *q, GError **error)
{
  gchar *dir;
  gchar *path;
  gchar *data;
  gsize len = 0;
  gboolean ok;

  dir = queue_dir (state_dir);
  /* The directory is 0700 whether it is new or was made looser by hand. */
  if (g_mkdir_with_parents (dir, 0700) != 0 || g_chmod (dir, 0700) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_LOCAL_WRITE, "cannot create %s: %s", dir, g_strerror (errno));
      g_free (dir);
      return FALSE;
    }
  g_free (dir);
  data = item_to_json (q, &len);
  path = item_path (state_dir, q->id);
  ok = write_atomic (path, data, len, error);
  g_free (path);
  g_free (data);
  return ok;
}

/* ---- the public API ------------------------------------------------------- */

AmQueueItem *
am_queue_add (const gchar *state_dir, const gchar *text, GError **error)
{
  AmQueueItem *q;

  if (!state_dir_ok (state_dir, error))
    return NULL;
  if (text == NULL || !g_utf8_validate (text, -1, NULL))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "the queued text is not valid UTF-8");
      return NULL;
    }
  q = g_new0 (AmQueueItem, 1);
  q->id = g_uuid_string_random ();
  q->key = g_uuid_string_random ();
  q->text = g_strdup (text);
  q->created = now_iso ();
  q->next_attempt = g_get_real_time () / G_USEC_PER_SEC;
  q->status = g_strdup (AM_QUEUE_QUEUED);
  if (!item_save (state_dir, q, error))
    {
      am_queue_item_free (q);
      return NULL;
    }
  return q;
}

AmQueueItem *
am_queue_load (const gchar *state_dir, const gchar *id, GError **error)
{
  gchar *path;
  gchar *data = NULL;
  gsize len = 0;
  AmQueueItem *q = NULL;

  if (!state_dir_ok (state_dir, error) || !id_ok (id, error))
    return NULL;
  path = item_path (state_dir, id);
  if (read_item_file (path, id, &data, &len, error))
    q = item_from_json (data, len, id, error);
  g_free (path);
  g_free (data);
  return q;
}

/* Oldest first, then by id. */
static gint
compare_oldest_first (gconstpointer a, gconstpointer b)
{
  const AmQueueItem *x = *(AmQueueItem *const *) a;
  const AmQueueItem *y = *(AmQueueItem *const *) b;
  gint c = strcmp (x->created, y->created);

  return c != 0 ? c : strcmp (x->id, y->id);
}

GPtrArray *
am_queue_list (const gchar *state_dir, GError **error)
{
  GPtrArray *items = g_ptr_array_new_with_free_func ((GDestroyNotify) am_queue_item_free);
  gchar *dir;
  GDir *d;
  const gchar *name;

  if (!state_dir_ok (state_dir, error))
    {
      g_ptr_array_unref (items);
      return NULL;
    }
  dir = queue_dir (state_dir);
  if (!g_file_test (dir, G_FILE_TEST_IS_DIR))
    {
      g_free (dir);
      return items;
    }
  d = g_dir_open (dir, 0, error);
  if (d == NULL)
    {
      g_free (dir);
      g_ptr_array_unref (items);
      return NULL;
    }
  while ((name = g_dir_read_name (d)) != NULL)
    {
      gchar *id;
      AmQueueItem *q;
      GError *local = NULL;

      if (!g_str_has_suffix (name, ITEM_SUFFIX))
        continue;
      id = g_strndup (name, strlen (name) - strlen (ITEM_SUFFIX));
      if (!id_valid (id))
        {
          g_free (id);
          continue;
        }
      q = am_queue_load (state_dir, id, &local);
      if (q == NULL)
        {
          g_printerr ("atmosphere-desktop: skipped queued post %s: %s\n", id, local->message);
          g_error_free (local);
        }
      else
        g_ptr_array_add (items, q);
      g_free (id);
    }
  g_dir_close (d);
  g_free (dir);
  g_ptr_array_sort (items, compare_oldest_first);
  return items;
}

gboolean
am_queue_discard (const gchar *state_dir, const gchar *id, GError **error)
{
  gchar *path;
  gboolean ok;

  if (!state_dir_ok (state_dir, error) || !id_ok (id, error))
    return FALSE;
  path = item_path (state_dir, id);
  ok = g_unlink (path) == 0;
  if (!ok)
    g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot discard queued post %s: %s", id, g_strerror (errno));
  g_free (path);
  return ok;
}

gint64
am_queue_backoff_seconds (guint attempts)
{
  guint shift = attempts > 0 ? attempts - 1 : 0;
  gint64 delay;

  if (shift > BACKOFF_MAX_SHIFT)
    shift = BACKOFF_MAX_SHIFT;
  delay = (gint64) BACKOFF_BASE_SECONDS << shift;
  return delay > BACKOFF_MAX_SECONDS ? BACKOFF_MAX_SECONDS : delay;
}

/* Authentication: the session or its keyring entry is refused or missing. Retrying cannot
 * help, so the run stops. */
static gboolean
is_auth_failure (const GError *error)
{
  return error->domain == AM_ERROR &&
         (error->code == AM_ERROR_AUTH || error->code == AM_ERROR_OAUTH ||
          error->code == AM_ERROR_ACCOUNT_INACTIVE || error->code == AM_ERROR_KEYRING ||
          error->code == AM_ERROR_UNAVAILABLE);
}

/* Network or temporary failure: the same post may succeed later. */
static gboolean
is_transient_failure (const GError *error)
{
  return error->domain == AM_ERROR && (error->code == AM_ERROR_NETWORK || error->code == AM_ERROR_TEMPORARY);
}

gboolean
am_queue_flush (const gchar *state_dir, AmQueueSendFunc send, gpointer user_data, gint64 now,
                AmQueueFlushResult *result, GError **error)
{
  GPtrArray *items;
  guint i;

  memset (result, 0, sizeof *result);
  if (!state_dir_ok (state_dir, error))
    return FALSE;
  items = am_queue_list (state_dir, error);
  if (items == NULL)
    return FALSE;

  for (i = 0; i < items->len && !result->stopped_auth; i++)
    {
      AmQueueItem *q = g_ptr_array_index (items, i);
      gchar *uri = NULL;
      GError *local = NULL;

      if (g_strcmp0 (q->status, AM_QUEUE_QUEUED) != 0 || q->next_attempt > now)
        continue;

      if (send (q, &uri, user_data, &local))
        {
          g_free (uri);
          if (!am_queue_discard (state_dir, q->id, error))
            {
              /* Sent but still queued: the next flush sends it again with the same key. */
              goto fail;
            }
          result->sent++;
          continue;
        }

      if (local == NULL)
        g_set_error_literal (&local, AM_ERROR, AM_ERROR_FAILED, "the send failed without a reason");
      q->attempts++;
      g_free (q->last_error);
      q->last_error = g_strdup (local->message);
      if (is_auth_failure (local))
        result->stopped_auth = TRUE;
      else if (is_transient_failure (local))
        {
          q->next_attempt = now + am_queue_backoff_seconds (q->attempts);
          result->retried++;
        }
      else
        {
          g_free (q->status);
          q->status = g_strdup (AM_QUEUE_FAILED);
          result->rejected++;
        }
      g_clear_error (&local);
      if (!item_save (state_dir, q, error))
        goto fail;
    }
  g_ptr_array_unref (items);
  return TRUE;

fail:
  g_ptr_array_unref (items);
  return FALSE;
}

gboolean
am_queue_count_waiting (const gchar *state_dir, guint *count, GError **error)
{
  GPtrArray *items = am_queue_list (state_dir, error);
  guint i;

  if (items == NULL)
    return FALSE;
  *count = 0;
  for (i = 0; i < items->len; i++)
    {
      const AmQueueItem *q = g_ptr_array_index (items, i);

      *count += g_strcmp0 (q->status, AM_QUEUE_QUEUED) == 0;
    }
  g_ptr_array_unref (items);
  return TRUE;
}
