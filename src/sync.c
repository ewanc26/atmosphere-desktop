/* One-way sync: the public AT Protocol profile to the local account. See the Python sync module's
 * module comment for the rules; the C port keeps them. The module is handed only the
 * read side of the atproto client and the AccountsService setters, so nothing here
 * can write to a repository. */
#define _DEFAULT_SOURCE  /* lstat, symlink, fchmod and flock are POSIX, not C11 */

#include "sync.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <gio/gio.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <json-glib/json-glib.h>

#define STATE_DIR_NAME "atmosphere-desktop"
#define LEGACY_STATE_DIR_NAME "atproto-user-sync"
#define LOCK_NAME "lock"
#define STATE_NAME "state.json"
#define AVATAR_NAME "avatar"
#define FACE_NAME ".face"
#define FACE_ICON_NAME ".face.icon"
#define FACE_BACKUP_NAME ".face.before-atmosphere-desktop"
#define FACE_LEGACY_BACKUP_NAME ".face.before-atproto-user-sync"
#define TAIL_BYTES 64

/* lstat(2) succeeds: the path exists, or is a symlink even when dangling. */
static gboolean
lstat_exists (const gchar *path)
{
  struct stat st;

  return lstat (path, &st) == 0;
}

/* JPEG and PNG signatures. */
static const guint8 JPEG_MAGIC[] = { 0xff, 0xd8, 0xff };
static const guint8 PNG_MAGIC[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };

/* Bidirectional overrides and isolates, removed from names (_BIDI). */
static const gunichar BIDI_CHARS[] = {
  0x202a, 0x202b, 0x202c, 0x202d, 0x202e, 0x2066, 0x2067, 0x2068, 0x2069, 0x200e, 0x200f
};

/* ---- paths ------------------------------------------------------------- */

static gchar *
home_dir (void)
{
  const gchar *home = g_getenv ("HOME");

  return home != NULL && *home != '\0' ? g_strdup (home) : g_strdup (g_get_home_dir ());
}

AmSyncPaths *
am_sync_paths_default (GError **error)
{
  AmSyncPaths *paths;
  const gchar *xdg = g_getenv ("XDG_STATE_HOME");
  gchar *home = home_dir ();
  gchar *base = (xdg != NULL && *xdg != '\0') ? g_strdup (xdg) : g_build_filename (home, ".local", "state", NULL);
  gchar *state = g_build_filename (base, STATE_DIR_NAME, NULL);
  gchar *legacy = g_build_filename (base, LEGACY_STATE_DIR_NAME, NULL);

  (void) error;
  paths = g_new0 (AmSyncPaths, 1);
  /* Renamed from atproto-user-sync: keep existing state in place. */
  if (!g_file_test (state, G_FILE_TEST_EXISTS) && g_file_test (legacy, G_FILE_TEST_EXISTS))
    {
      g_free (state);
      state = g_strdup (legacy);
    }
  paths->state_dir = state;
  paths->home = home;
  g_free (base);
  g_free (legacy);
  return paths;
}

void
am_sync_paths_free (AmSyncPaths *paths)
{
  if (paths == NULL)
    return;
  g_free (paths->state_dir);
  g_free (paths->home);
  g_free (paths);
}

gchar *
am_sync_paths_state_file (const AmSyncPaths *paths)
{
  return g_build_filename (paths->state_dir, STATE_NAME, NULL);
}

gchar *
am_sync_paths_avatar_file (const AmSyncPaths *paths)
{
  return g_build_filename (paths->state_dir, AVATAR_NAME, NULL);
}

gchar *
am_sync_paths_lock_file (const AmSyncPaths *paths)
{
  return g_build_filename (paths->state_dir, LOCK_NAME, NULL);
}

gchar *
am_sync_paths_face (const AmSyncPaths *paths)
{
  return g_build_filename (paths->home, FACE_NAME, NULL);
}

gchar *
am_sync_paths_face_icon (const AmSyncPaths *paths)
{
  return g_build_filename (paths->home, FACE_ICON_NAME, NULL);
}

/* ---- results and hashing ------------------------------------------------ */

void
am_sync_result_init (AmSyncResult *result)
{
  result->changes = g_ptr_array_new_with_free_func (g_free);
  result->errors = g_ptr_array_new_with_free_func ((GDestroyNotify) g_error_free);
  result->warnings = g_ptr_array_new_with_free_func (g_free);
  result->handle = NULL;
}

void
am_sync_result_clear (AmSyncResult *result)
{
  if (result == NULL)
    return;
  g_clear_pointer (&result->changes, g_ptr_array_unref);
  g_clear_pointer (&result->errors, g_ptr_array_unref);
  g_clear_pointer (&result->warnings, g_ptr_array_unref);
  g_clear_pointer (&result->handle, g_free);
}

gchar *
am_sync_sha256 (const guint8 *data, gsize len)
{
  return g_compute_checksum_for_data (G_CHECKSUM_SHA256, data, len);
}

gchar *
am_sync_file_sha256 (const gchar *path, GError **error)
{
  gchar *text = NULL;
  gsize len = 0;
  gchar *digest = NULL;
  GError *local = NULL;

  if (!g_file_get_contents (path, &text, &len, &local))
    {
      if (g_error_matches (local, G_FILE_ERROR, G_FILE_ERROR_NOENT))
        {
          g_error_free (local);
          return g_strdup (AM_SYNC_MISSING);
        }
      g_propagate_error (error, local);
      return NULL;
    }
  digest = am_sync_sha256 ((const guint8 *) text, len);
  g_free (text);
  return digest;
}

/* A file error carrying the bare strerror text, as Python's OSError.strerror. */
static void
set_errno_error (GError **error, const gchar *path, gint err)
{
  if (path != NULL)
    g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err), "%s: %s", path, g_strerror (err));
  else
    g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err), "%s", g_strerror (err));
}

static gboolean
write_all (gint fd, const guint8 *data, gsize len)
{
  while (len > 0)
    {
      ssize_t n = write (fd, data, len);

      if (n < 0)
        {
          if (errno == EINTR)
            continue;
          return FALSE;
        }
      data += n;
      len -= (gsize) n;
    }
  return TRUE;
}

gboolean
am_sync_atomic_write (const gchar *path, const guint8 *data, gsize len, guint mode, GError **error)
{
  gchar *dir = g_path_get_dirname (path);
  gchar *base = g_path_get_basename (path);
  gchar *tmpl = g_strdup_printf ("%s/.%s.XXXXXX", dir, base);
  gint fd;
  gint err = 0;

  if (g_mkdir_with_parents (dir, 0755) != 0)
    {
      set_errno_error (error, dir, errno);
      goto out;
    }
  fd = g_mkstemp (tmpl);
  if (fd < 0)
    {
      set_errno_error (error, dir, errno);
      goto out;
    }
  if (!write_all (fd, data, len))
    err = errno;
  if (err == 0 && fchmod (fd, (mode_t) mode) != 0)
    err = errno;
  if (close (fd) != 0 && err == 0)
    err = errno;
  if (err == 0 && rename (tmpl, path) != 0)
    err = errno;
  if (err != 0)
    {
      unlink (tmpl);
      set_errno_error (error, path, err);
      goto out;
    }
  g_free (dir);
  g_free (base);
  g_free (tmpl);
  return TRUE;

out:
  g_free (dir);
  g_free (base);
  g_free (tmpl);
  return FALSE;
}

/* ---- state ------------------------------------------------------------- */

/* A state value: a string, or NULL for JSON null. */
static GVariant *
state_value (const gchar *value)
{
  return g_variant_new_maybe (G_VARIANT_TYPE_STRING, value != NULL ? g_variant_new_string (value) : NULL);
}

/* The state as a dictionary, from the JSON object in text. Anything that is not an
 * object loads as empty. Only string and null values are kept (the keys this tool
 * writes). */
static GVariant *
state_from_text (const gchar *text, gsize len)
{
  GVariantDict dict;
  JsonParser *parser = json_parser_new ();
  JsonNode *root;

  g_variant_dict_init (&dict, NULL);
  if (text != NULL && json_parser_load_from_data (parser, text, (gssize) len, NULL))
    {
      root = json_parser_get_root (parser);
      if (root != NULL && JSON_NODE_HOLDS_OBJECT (root))
        {
          GList *members = json_object_get_members (json_node_get_object (root));
          GList *l;

          for (l = members; l != NULL; l = l->next)
            {
              JsonNode *node = json_object_get_member (json_node_get_object (root), l->data);

              if (JSON_NODE_HOLDS_NULL (node))
                g_variant_dict_insert_value (&dict, l->data, state_value (NULL));
              else if (JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_STRING)
                g_variant_dict_insert_value (&dict, l->data, state_value (json_node_get_string (node)));
            }
          g_list_free (members);
        }
    }
  g_object_unref (parser);
  return g_variant_dict_end (&dict);
}

/* The state as indented JSON with sorted keys and a final newline (json.dumps with
 * indent=2, sort_keys=True). New string. */
static gchar *
state_to_json (GVariant *state)
{
  JsonObject *object = json_object_new ();
  JsonNode *node = json_node_new (JSON_NODE_OBJECT);
  JsonGenerator *gen = json_generator_new ();
  GVariantIter iter;
  const gchar *key;
  GVariant *value;
  GList *keys = NULL;
  GList *l;
  gchar *text;
  gsize len;

  g_variant_iter_init (&iter, state);
  while (g_variant_iter_next (&iter, "{&sv}", &key, &value))
    {
      keys = g_list_prepend (keys, g_strdup (key));
      g_variant_unref (value);
    }
  keys = g_list_sort (keys, (GCompareFunc) strcmp);
  for (l = keys; l != NULL; l = l->next)
    {
      GVariant *maybe = g_variant_lookup_value (state, l->data, G_VARIANT_TYPE ("ms"));
      GVariant *child = maybe != NULL ? g_variant_get_maybe (maybe) : NULL;

      if (child != NULL)
        json_object_set_string_member (object, l->data, g_variant_get_string (child, NULL));
      else
        json_object_set_null_member (object, l->data);
      g_clear_pointer (&child, g_variant_unref);
      g_clear_pointer (&maybe, g_variant_unref);
    }
  g_list_free_full (keys, g_free);
  json_node_take_object (node, object);

  json_generator_set_pretty (gen, TRUE);
  json_generator_set_indent (gen, 2);
  json_generator_set_root (gen, node);
  text = json_generator_to_data (gen, &len);
  text = g_realloc (text, len + 2);
  text[len++] = '\n';
  text[len] = '\0';
  g_object_unref (gen);
  json_node_free (node);
  return text;
}

/* Read the state file (load_state). A missing or unreadable file is empty. */
GVariant *
am_sync_load_state (const AmSyncPaths *paths, GError **error)
{
  gchar *path = am_sync_paths_state_file (paths);
  gchar *text = NULL;
  gsize len = 0;
  GVariant *state;

  (void) error;
  if (!g_file_get_contents (path, &text, &len, NULL))
    {
      state = state_from_text (NULL, 0);
    }
  else
    {
      state = state_from_text (text, len);
    }
  g_free (text);
  g_free (path);
  return state;
}

gboolean
am_sync_save_state (const AmSyncPaths *paths, GVariant *state, GError **error)
{
  gchar *path = am_sync_paths_state_file (paths);
  gchar *text = state_to_json (state);
  gboolean ok = am_sync_atomic_write (path, (const guint8 *) text, strlen (text), 0600, error);

  g_free (text);
  g_free (path);
  return ok;
}

gchar *
am_sync_state_string (GVariant *state, const gchar *key)
{
  GVariant *maybe = g_variant_lookup_value (state, key, G_VARIANT_TYPE ("ms"));
  GVariant *child = maybe != NULL ? g_variant_get_maybe (maybe) : NULL;
  gchar *out = child != NULL ? g_strdup (g_variant_get_string (child, NULL)) : NULL;

  g_clear_pointer (&child, g_variant_unref);
  g_clear_pointer (&maybe, g_variant_unref);
  return out;
}

/* Dictionary helpers over a{sv} state, the mutable copy used during a run. */
static gchar *
dict_string (GVariantDict *dict, const gchar *key)
{
  GVariant *v = g_variant_dict_lookup_value (dict, key, G_VARIANT_TYPE ("ms"));
  GVariant *child = v != NULL ? g_variant_get_maybe (v) : NULL;
  gchar *out = NULL;

  if (child != NULL)
    out = g_strdup (g_variant_get_string (child, NULL));
  g_clear_pointer (&child, g_variant_unref);
  g_clear_pointer (&v, g_variant_unref);
  return out;
}

/* A string state value that is set: Python's truthy get(). */
static gboolean
dict_has (GVariantDict *dict, const gchar *key)
{
  gchar *value = dict_string (dict, key);
  gboolean has = value != NULL && *value != '\0';

  g_free (value);
  return has;
}

static void
dict_set (GVariantDict *dict, const gchar *key, const gchar *value)
{
  g_variant_dict_insert_value (dict, key, state_value (value));
}

/* ---- names and images --------------------------------------------------- */

static gboolean
is_bidi (gunichar c)
{
  gsize i;

  for (i = 0; i < G_N_ELEMENTS (BIDI_CHARS); i++)
    if (BIDI_CHARS[i] == c)
      return TRUE;
  return FALSE;
}

/* Python's str.isspace() / re's \s, for the characters a name can contain. */
static gboolean
is_space (gunichar c)
{
  return g_unichar_isspace (c);
}

gchar *
am_sync_normalise_name (const gchar *name)
{
  gchar *nfc;
  GString *out;
  const gchar *p;
  gboolean pending_space = FALSE;
  gchar *result;

  if (name == NULL || *name == '\0')
    return NULL;
  nfc = g_utf8_normalize (name, -1, G_NORMALIZE_NFC);
  if (nfc == NULL)
    return NULL;
  out = g_string_new (NULL);
  for (p = nfc; *p != '\0'; p = g_utf8_next_char (p))
    {
      gunichar c = g_utf8_get_char (p);
      GUnicodeType type = g_unichar_type (c);

      if (is_bidi (c))
        continue;
      if (type == G_UNICODE_CONTROL || type == G_UNICODE_LINE_SEPARATOR
          || type == G_UNICODE_PARAGRAPH_SEPARATOR || c == ',' || c == ':' || is_space (c))
        c = ' ';
      /* Collapse runs of whitespace and drop it at both ends. */
      if (c == ' ')
        {
          if (out->len > 0)
            pending_space = TRUE;
          continue;
        }
      if (pending_space)
        {
          g_string_append_c (out, ' ');
          pending_space = FALSE;
        }
      g_string_append_unichar (out, c);
    }
  g_free (nfc);
  if (out->len == 0)
    {
      g_string_free (out, TRUE);
      return NULL;
    }
  result = g_string_free (out, FALSE);
  return result;
}

/* Python's repr() of a str, which the change messages use: single quotes unless the
 * text has a single quote and no double quote. New string. */
static gchar *
py_repr (const gchar *text)
{
  gboolean dq = strchr (text, '\'') != NULL && strchr (text, '"') == NULL;
  gchar quote = dq ? '"' : '\'';
  GString *out = g_string_new (NULL);
  const gchar *p;

  g_string_append_c (out, quote);
  for (p = text; *p != '\0'; p = g_utf8_next_char (p))
    {
      gunichar c = g_utf8_get_char (p);
      GUnicodeType type = g_unichar_type (c);
      gboolean printable = !(type == G_UNICODE_CONTROL || type == G_UNICODE_FORMAT
                             || type == G_UNICODE_SURROGATE || type == G_UNICODE_PRIVATE_USE
                             || type == G_UNICODE_UNASSIGNED || type == G_UNICODE_LINE_SEPARATOR
                             || type == G_UNICODE_PARAGRAPH_SEPARATOR
                             || (type == G_UNICODE_SPACE_SEPARATOR && c != ' '));

      if (c == '\\')
        g_string_append (out, "\\\\");
      else if (c == (gunichar) quote)
        g_string_append_printf (out, "\\%c", quote);
      else if (c == '\t')
        g_string_append (out, "\\t");
      else if (c == '\n')
        g_string_append (out, "\\n");
      else if (c == '\r')
        g_string_append (out, "\\r");
      else if (printable)
        g_string_append_unichar (out, c);
      else if (c <= 0xff)
        g_string_append_printf (out, "\\x%02x", c);
      else if (c <= 0xffff)
        g_string_append_printf (out, "\\u%04x", c);
      else
        g_string_append_printf (out, "\\U%08x", c);
    }
  g_string_append_c (out, quote);
  return g_string_free (out, FALSE);
}

static gboolean
has_prefix_bytes (const guint8 *data, gsize len, const guint8 *magic, gsize magic_len)
{
  return len >= magic_len && memcmp (data, magic, magic_len) == 0;
}

/* Python's "end marker within the last 64 bytes" check (_check_complete). */
static gboolean
tail_contains (const guint8 *data, gsize len, const gchar *marker, gsize marker_len)
{
  gsize start = len > TAIL_BYTES ? len - TAIL_BYTES : 0;
  gsize i;

  for (i = start; i + marker_len <= len; i++)
    if (memcmp (data + i, marker, marker_len) == 0)
      return TRUE;
  return FALSE;
}

static gboolean
check_complete (const guint8 *data, gsize len, GError **error)
{
  static const guint8 jpeg_end[] = { 0xff, 0xd9 };

  if (has_prefix_bytes (data, len, JPEG_MAGIC, sizeof JPEG_MAGIC)
      && !tail_contains (data, len, (const gchar *) jpeg_end, sizeof jpeg_end))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_SYNC, "avatar JPEG is truncated");
      return FALSE;
    }
  if (has_prefix_bytes (data, len, PNG_MAGIC, sizeof PNG_MAGIC)
      && !tail_contains (data, len, "IEND", 4))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_SYNC, "avatar PNG is truncated");
      return FALSE;
    }
  return TRUE;
}

GBytes *
am_sync_prepare_image (const guint8 *data, gsize len, GError **error)
{
  GdkPixbufLoader *loader;
  GdkPixbuf *pix;
  GError *local = NULL;
  gchar *out = NULL;
  gsize out_len = 0;
  gint w, h;
  GBytes *result = NULL;

  if (!check_complete (data, len, error))
    return NULL;

  loader = gdk_pixbuf_loader_new ();
  if (!gdk_pixbuf_loader_write (loader, data, len, &local) || !gdk_pixbuf_loader_close (loader, &local))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_SYNC, "avatar could not be decoded: %s",
                   local != NULL ? local->message : "unknown error");
      g_clear_error (&local);
      g_object_unref (loader);
      return NULL;
    }
  /* The loader owns this pixbuf; keep our own reference for the rest of the function. */
  pix = gdk_pixbuf_loader_get_pixbuf (loader);
  if (pix == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_SYNC, "avatar could not be decoded");
      g_object_unref (loader);
      return NULL;
    }
  g_object_ref (pix);
  g_object_unref (loader);

  /* Already JPEG or PNG and small enough: keep the original bytes. */
  if ((has_prefix_bytes (data, len, JPEG_MAGIC, sizeof JPEG_MAGIC)
       || has_prefix_bytes (data, len, PNG_MAGIC, sizeof PNG_MAGIC))
      && len <= AM_ACCOUNTS_MAX_ICON_BYTES)
    {
      g_object_unref (pix);
      return g_bytes_new (data, len);
    }

  w = gdk_pixbuf_get_width (pix);
  h = gdk_pixbuf_get_height (pix);
  if (MAX (w, h) > AM_SYNC_MAX_DIMENSION)
    {
      /* Keep the aspect ratio: avatars are not guaranteed square. */
      gdouble scale = (gdouble) AM_SYNC_MAX_DIMENSION / (gdouble) MAX (w, h);
      GdkPixbuf *scaled = gdk_pixbuf_scale_simple (pix, MAX (1, (gint) (w * scale + 0.5)),
                                                   MAX (1, (gint) (h * scale + 0.5)), GDK_INTERP_BILINEAR);

      g_object_unref (pix);
      pix = scaled;
      if (pix == NULL)
        {
          g_set_error (error, AM_ERROR, AM_ERROR_SYNC, "could not convert avatar");
          return NULL;
        }
    }

  if (!gdk_pixbuf_save_to_bufferv (pix, &out, &out_len, "png", NULL, NULL, &local))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_SYNC, "could not convert avatar: %s",
                   local != NULL ? local->message : "unknown error");
      g_clear_error (&local);
    }
  else if (out_len > AM_ACCOUNTS_MAX_ICON_BYTES)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_SYNC,
                   "could not make the avatar small enough for AccountsService");
    }
  else
    result = g_bytes_new_take (out, out_len);

  if (result == NULL)
    g_free (out);
  g_object_unref (pix);
  return result;
}

/* ---- the sync run ------------------------------------------------------- */

/* The lock file, held for the whole run (_Lock). */
typedef struct
{
  gint fd;
} SyncLock;

static gboolean
sync_lock_acquire (SyncLock *lock, const AmSyncPaths *paths, GError **error)
{
  gchar *dir = g_strdup (paths->state_dir);
  gchar *path = am_sync_paths_lock_file (paths);
  gint fd;

  lock->fd = -1;
  if (g_mkdir_with_parents (dir, 0755) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_LOCAL_WRITE, "cannot create %s: %s", path, g_strerror (errno));
      goto fail;
    }
  fd = open (path, O_RDWR | O_CREAT, 0600);
  if (fd < 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_LOCAL_WRITE, "cannot create %s: %s", path, g_strerror (errno));
      goto fail;
    }
  if (flock (fd, LOCK_EX | LOCK_NB) != 0)
    {
      gint err = errno;

      close (fd);
      if (err == EWOULDBLOCK || err == EAGAIN)
        g_set_error (error, AM_ERROR, AM_ERROR_TEMPORARY, "another sync is already running");
      else
        g_set_error (error, AM_ERROR, AM_ERROR_LOCAL_WRITE, "cannot lock %s: %s", path, g_strerror (err));
      goto fail;
    }
  lock->fd = fd;
  g_free (dir);
  g_free (path);
  return TRUE;

fail:
  g_free (dir);
  g_free (path);
  return FALSE;
}

static void
sync_lock_release (SyncLock *lock)
{
  if (lock->fd >= 0)
    close (lock->fd);
  lock->fd = -1;
}

/* The arguments an attempted change needs. */
typedef struct
{
  AmAccounts *accounts;
  const AmSyncPaths *paths;
  const gchar *text;     /* the name, or NULL */
  GBytes *bytes;         /* the picture, or NULL */
  const gchar *ours;     /* the hash of the picture this tool set, or NULL */
} SyncAct;

/* Lower-level error for an attempt: local OS errors become LOCAL_WRITE, as Python's
 * OSError became LocalWriteError. */
static void
wrap_local (GError **error, GError *cause, const gchar *msg)
{
  if (g_error_matches (cause, G_FILE_ERROR, G_FILE_ERROR_NOENT) || cause->domain == G_FILE_ERROR
      || cause->domain == G_IO_ERROR)
    g_set_error (error, AM_ERROR, AM_ERROR_LOCAL_WRITE, "%s: %s", msg, cause->message);
  else
    g_propagate_error (error, g_error_copy (cause));
}

static gboolean
act_set_name (SyncAct *act, GError **error)
{
  return am_accounts_set_real_name (act->accounts, act->text, error);
}

static gboolean
act_clear_icon (SyncAct *act, GError **error)
{
  return am_accounts_set_icon_file (act->accounts, "", error);
}

static gboolean
act_set_icon (SyncAct *act, GError **error)
{
  gchar *avatar = am_sync_paths_avatar_file (act->paths);
  gsize len = 0;
  const guint8 *data = g_bytes_get_data (act->bytes, &len);
  gboolean ok;

  /* AccountsService copies the file, but keep ours so drift can be checked. */
  ok = am_sync_atomic_write (avatar, data, len, 0644, error)
       && am_accounts_set_icon_file (act->accounts, avatar, error);
  g_free (avatar);
  return ok;
}

static gboolean
act_write_face (SyncAct *act, GError **error)
{
  gchar *face = am_sync_paths_face (act->paths);
  gchar *face_icon = am_sync_paths_face_icon (act->paths);
  gchar *backup = g_build_filename (act->paths->home, FACE_BACKUP_NAME, NULL);
  gchar *legacy = g_build_filename (act->paths->home, FACE_LEGACY_BACKUP_NAME, NULL);
  struct stat st;
  gboolean ok = FALSE;
  gsize len = 0;
  const guint8 *data = g_bytes_get_data (act->bytes, &len);

  if (stat (face, &st) == 0 && S_ISDIR (st.st_mode) && !g_file_test (face, G_FILE_TEST_IS_SYMLINK))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_SYNC, "~/.face is a directory; leaving it alone");
      goto out;
    }
  if (g_file_test (face, G_FILE_TEST_IS_SYMLINK) || lstat_exists (face))
    {
      gchar *existing = am_sync_file_sha256 (face, NULL);
      gboolean keep_backup = g_strcmp0 (existing, AM_SYNC_MISSING) == 0
                             || g_strcmp0 (existing, act->ours) == 0;

      if (!keep_backup && !lstat_exists (backup) && !lstat_exists (legacy))
        {
          /* Keep the user's own picture (or link) once. */
          if (rename (face, backup) != 0)
            {
              set_errno_error (error, face, errno);
              g_free (existing);
              goto out;
            }
        }
      g_free (existing);
    }
  /* rename replaces a symlink itself, never writing through it. */
  if (!am_sync_atomic_write (face, data, len, 0644, error))
    goto out;
  if (!lstat_exists (face_icon) && symlink (FACE_NAME, face_icon) != 0)
    {
      set_errno_error (error, face_icon, errno);
      goto out;
    }
  ok = TRUE;

out:
  g_free (face);
  g_free (face_icon);
  g_free (backup);
  g_free (legacy);
  return ok;
}

static gboolean
act_remove_face (SyncAct *act, GError **error)
{
  gchar *face = am_sync_paths_face (act->paths);
  gchar *face_icon = am_sync_paths_face_icon (act->paths);
  gchar *link = NULL;
  gboolean ok = TRUE;

  if (unlink (face) != 0 && errno != ENOENT)
    {
      set_errno_error (error, face, errno);
      ok = FALSE;
    }
  else if (g_file_test (face_icon, G_FILE_TEST_IS_SYMLINK) && (link = g_file_read_link (face_icon, NULL)) != NULL
           && strcmp (link, FACE_NAME) == 0)
    {
      if (unlink (face_icon) != 0)
        {
          set_errno_error (error, face_icon, errno);
          ok = FALSE;
        }
    }
  g_free (link);
  g_free (face);
  g_free (face_icon);
  return ok;
}

/* Run for the sync: state and its changes, collected in result (Python's _Sync). */
typedef struct
{
  const gchar *did;
  AmAtprotoClient *client;
  AmAccounts *accounts;
  const AmSyncPaths *paths;
  gboolean dry_run;
  gboolean force;
  AmSyncResult *result;
} SyncRun;

/* Record one attempted change. A dry run only records it; otherwise the action runs and
 * its error, if any, is collected (Python's _Sync.attempt). */
static gboolean
attempt (SyncRun *run, const gchar *msg, gboolean (*action) (SyncAct *, GError **), SyncAct *act)
{
  GError *error = NULL;

  if (run->dry_run)
    {
      g_ptr_array_add (run->result->changes, g_strdup (msg));
      return TRUE;
    }
  if (!action (act, &error))
    {
      GError *collected = NULL;

      if (g_error_matches (error, AM_ERROR, AM_ERROR_SYNC) || g_error_matches (error, AM_ERROR, AM_ERROR_ACCOUNTS)
          || g_error_matches (error, AM_ERROR, AM_ERROR_UNAVAILABLE))
        collected = g_error_copy (error);
      else
        {
          gchar *text = g_strdup (msg);

          wrap_local (&collected, error, text);
          g_free (text);
        }
      g_ptr_array_add (run->result->errors, collected);
      g_error_free (error);
      return FALSE;
    }
  g_ptr_array_add (run->result->changes, g_strdup (msg));
  return TRUE;
}

/* The local name: the real name when AccountsService is there (sync_name). */
static void
sync_name (SyncRun *run, const gchar *display_name)
{
  gchar *name = am_sync_normalise_name (display_name);
  gchar *current;
  GError *error = NULL;
  SyncAct act = { run->accounts, run->paths, NULL, NULL, NULL };

  if (name == NULL || run->accounts == NULL)
    {
      g_free (name);
      return;
    }
  current = am_accounts_get_real_name (run->accounts, &error);
  if (current == NULL)
    {
      g_ptr_array_add (run->result->errors, error);
      g_free (name);
      return;
    }
  if (run->force || strcmp (current, name) != 0)
    {
      gchar *repr = py_repr (name);
      gchar *msg = g_strdup_printf ("real name -> %s", repr);

      act.text = name;
      attempt (run, msg, act_set_name, &act);
      g_free (msg);
      g_free (repr);
    }
  g_free (current);
  g_free (name);
}

/* local_icon(): usable, the IconFile path, and its hash (or AM_SYNC_MISSING, or NULL
 * when unreadable). The caller frees icon and hash. */
static gboolean
local_icon (SyncRun *run, gchar **icon, gchar **hash)
{
  GError *error = NULL;

  *icon = NULL;
  *hash = NULL;
  if (run->accounts == NULL)
    return FALSE;
  *icon = am_accounts_get_icon_file (run->accounts, &error);
  if (*icon == NULL)
    {
      g_ptr_array_add (run->result->errors, error);
      return FALSE;
    }
  if ((*icon)[0] != '\0')
    *hash = am_sync_file_sha256 (*icon, NULL);
  else
    *hash = g_strdup (AM_SYNC_MISSING);
  return TRUE;
}

/* sync_picture(): set or clear the picture, and the face (~/.face). */
static gboolean
sync_picture (SyncRun *run, AmAtprotoClient *client, const AmAtprotoProfile *prof, GVariantDict *state, GError **fatal)
{
  gchar *ours = dict_string (state, "icon_sha256");
  gchar *icon = NULL;
  gchar *icon_hash = NULL;
  gchar *face_hash;
  gboolean usable;
  gboolean ok_result = TRUE;
  gboolean has_avatar = prof->avatar_cid != NULL && *prof->avatar_cid != '\0';
  gchar *face_path = am_sync_paths_face (run->paths);

  usable = local_icon (run, &icon, &icon_hash);
  face_hash = am_sync_file_sha256 (face_path, NULL);
  g_free (face_path);

  if (has_avatar)
    {
      gboolean icon_drift = usable && icon_hash != NULL && g_strcmp0 (icon_hash, ours) != 0;
      gchar *last_cid = dict_string (state, "avatar_cid");
      gboolean changed = run->force || g_strcmp0 (last_cid, prof->avatar_cid) != 0
                         || g_strcmp0 (face_hash, ours) != 0 || icon_drift;
      GBytes *raw = NULL;
      GBytes *data = NULL;
      GError *error = NULL;
      gchar *digest;
      gboolean ok = TRUE;
      SyncAct act = { run->accounts, run->paths, NULL, NULL, ours };
      gchar *msg;

      g_free (last_cid);
      if (!changed)
        goto done;

      raw = am_atproto_avatar (client, prof, &error);
      if (raw == NULL)
        {
          g_propagate_error (fatal, error);
          ok_result = FALSE;
          goto done;
        }
      {
        gsize len = 0;
        const guint8 *bytes = g_bytes_get_data (raw, &len);

        data = am_sync_prepare_image (bytes, len, &error);
      }
      g_bytes_unref (raw);
      if (data == NULL)
        {
          /* A bad image does not stop the name. */
          g_ptr_array_add (run->result->errors, error);
          goto done;
        }
      {
        gsize len = 0;
        const guint8 *bytes = g_bytes_get_data (data, &len);

        digest = am_sync_sha256 (bytes, len);
      }
      act.bytes = data;
      if (usable && (run->force || g_strcmp0 (icon_hash, digest) != 0))
        {
          msg = g_strdup_printf ("account picture -> blob %s", prof->avatar_cid);
          ok &= attempt (run, msg, act_set_icon, &act);
          g_free (msg);
        }
      if (run->force || g_strcmp0 (face_hash, digest) != 0)
        ok &= attempt (run, "~/.face -> new picture", act_write_face, &act);
      if (ok && !run->dry_run)
        {
          dict_set (state, "icon_sha256", digest);
          dict_set (state, "avatar_cid", prof->avatar_cid);
        }
      g_free (digest);
      g_bytes_unref (data);
    }
  else if (dict_has (state, "avatar_cid"))
    {
      /* The profile positively has no avatar. Undo only what we set. */
      SyncAct act = { run->accounts, run->paths, NULL, NULL, ours };
      gboolean ok = TRUE;

      if (usable && g_strcmp0 (icon_hash, ours) == 0)
        ok &= attempt (run, "account picture cleared (avatar removed)", act_clear_icon, &act);
      if (g_strcmp0 (face_hash, ours) == 0)
        ok &= attempt (run, "~/.face removed (avatar removed)", act_remove_face, &act);
      if (ok && !run->dry_run)
        {
          g_variant_dict_remove (state, "avatar_cid");
          g_variant_dict_remove (state, "icon_sha256");
        }
    }

done:
  g_free (ours);
  g_free (icon);
  g_free (icon_hash);
  g_free (face_hash);
  return ok_result;
}

/* The state file is only rewritten when its contents change, so an unchanged run leaves
 * it alone. Compared as canonical JSON, since dictionary order is not significant. */
static void
save_if_changed (SyncRun *run, GVariant *new_state)
{
  GVariant *old = am_sync_load_state (run->paths, NULL);
  gchar *old_json = state_to_json (old);
  gchar *new_json = state_to_json (new_state);

  if (strcmp (old_json, new_json) != 0)
    {
      GError *error = NULL;

      if (!am_sync_save_state (run->paths, new_state, &error))
        {
          gchar *path = am_sync_paths_state_file (run->paths);

          g_ptr_array_add (run->result->errors,
                           g_error_new (AM_ERROR, AM_ERROR_LOCAL_WRITE, "cannot save %s: %s", path,
                                        error->message));
          g_free (path);
          g_error_free (error);
        }
    }
  g_free (old_json);
  g_free (new_json);
  g_variant_unref (old);
}

/* The sync itself, with the lock held (_Sync.run). */
static gboolean
sync_locked (SyncRun *run, AmAtprotoClient *client, const gchar *did, GError **error)
{
  GVariant *loaded = am_sync_load_state (run->paths, NULL);
  GVariantDict state;
  gchar *stored_did = NULL;
  AmAtprotoIdentity ident = { NULL, NULL, NULL };
  AmAtprotoProfile prof = { { NULL, NULL, NULL }, NULL, NULL, NULL };
  GVariant *new_state;
  gboolean ok = FALSE;
  gchar *new_handle;

  g_variant_dict_init (&state, loaded);
  g_variant_unref (loaded);
  stored_did = dict_string (&state, "did");
  if (stored_did != NULL && strcmp (stored_did, did) != 0)
    {
      /* A different account was configured: start afresh. */
      g_variant_dict_clear (&state);
      g_variant_dict_init (&state, NULL);
    }
  g_free (stored_did);

  if (!am_atproto_resolve_did (client, did, &ident, error))
    goto out;
  run->result->handle = am_atproto_verified_handle (client, &ident);
  if (!am_atproto_profile (client, &ident, &prof, error))
    goto out;

  if (run->accounts == NULL)
    g_ptr_array_add (run->result->warnings, g_strdup ("AccountsService is not available; only ~/.face is updated"));
  sync_name (run, prof.display_name);
  if (!sync_picture (run, client, &prof, &state, error))
    goto out;

  /* The stored state gains the DID, the handle (a label, re-read each run) and the name. */
  dict_set (&state, "did", did);
  new_handle = run->result->handle;
  dict_set (&state, "handle", new_handle);
  dict_set (&state, "display_name", prof.display_name);
  new_state = g_variant_dict_end (&state);
  if (!run->dry_run)
    save_if_changed (run, new_state);
  g_variant_unref (new_state);
  ok = TRUE;
  goto finish;

out:
  g_variant_dict_clear (&state);
finish:
  am_atproto_identity_clear (&ident);
  am_atproto_profile_clear (&prof);
  return ok;
}

gboolean
am_sync_run (const gchar *did, AmAtprotoClient *client, AmAccounts *accounts, const AmSyncPaths *paths,
             gboolean dry_run, gboolean force, AmSyncResult *result, GError **error)
{
  SyncLock lock;
  SyncRun run = { did, client, accounts, paths, dry_run, force, result };
  gboolean ok;

  g_return_val_if_fail (did != NULL && client != NULL && paths != NULL && result != NULL, FALSE);
  if (!sync_lock_acquire (&lock, paths, error))
    return FALSE;
  ok = sync_locked (&run, client, did, error);
  sync_lock_release (&lock);
  return ok;
}
