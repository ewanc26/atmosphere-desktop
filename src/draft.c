#define _DEFAULT_SOURCE  /* O_NOFOLLOW and O_CLOEXEC are POSIX, not C11 */

#include "draft.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

#define DRAFTS_DIRNAME "drafts"
#define DRAFT_SUFFIX ".json"
#define DRAFT_ID_MAX 64

/* ---- lifecycle ------------------------------------------------------------ */

static void
image_free (gpointer p)
{
  AmDraftImage *img = p;

  g_free (img->path);
  g_free (img->alt);
  g_free (img);
}

AmDraft *
am_draft_new (void)
{
  AmDraft *draft = g_new0 (AmDraft, 1);

  draft->images = g_ptr_array_new_with_free_func (image_free);
  return draft;
}

void
am_draft_free (AmDraft *draft)
{
  if (draft == NULL)
    return;
  g_free (draft->id);
  g_free (draft->text);
  g_free (draft->created);
  g_free (draft->updated);
  if (draft->images != NULL)
    g_ptr_array_unref (draft->images);
  g_free (draft);
}

void
am_draft_add_image (AmDraft *draft, const gchar *path, const gchar *alt)
{
  AmDraftImage *img = g_new0 (AmDraftImage, 1);

  img->path = g_strdup (path);
  img->alt = g_strdup (alt);
  g_ptr_array_add (draft->images, img);
}

/* ---- paths and checks ----------------------------------------------------- */

gboolean
am_draft_id_valid (const gchar *id)
{
  gsize i;
  gsize len;

  if (id == NULL)
    return FALSE;
  len = strlen (id);
  if (len == 0 || len > DRAFT_ID_MAX)
    return FALSE;
  /* Only these characters, so no '/' and no '.', and so no '..' either. */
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
  if (am_draft_id_valid (id))
    return TRUE;
  g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT,
               "a draft id is 1 to %d letters, digits, '-' or '_'", DRAFT_ID_MAX);
  return FALSE;
}

static gchar *
drafts_dir (const gchar *state_dir)
{
  return g_build_filename (state_dir, DRAFTS_DIRNAME, NULL);
}

static gchar *
draft_path (const gchar *state_dir, const gchar *id)
{
  gchar *dir = drafts_dir (state_dir);
  gchar *name = g_strconcat (id, DRAFT_SUFFIX, NULL);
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
draft_to_json (const AmDraft *d, gsize *len)
{
  JsonBuilder *b = json_builder_new ();
  JsonGenerator *gen = json_generator_new ();
  JsonNode *root;
  gchar *data;
  guint i;

  json_builder_begin_object (b);
  add_string_member (b, "id", d->id);
  add_string_member (b, "text", d->text != NULL ? d->text : "");
  add_string_member (b, "created", d->created);
  add_string_member (b, "updated", d->updated);
  json_builder_set_member_name (b, "images");
  json_builder_begin_array (b);
  for (i = 0; d->images != NULL && i < d->images->len; i++)
    {
      const AmDraftImage *img = g_ptr_array_index (d->images, i);

      json_builder_begin_object (b);
      add_string_member (b, "path", img->path);
      add_string_member (b, "alt", img->alt != NULL ? img->alt : "");
      json_builder_end_object (b);
    }
  json_builder_end_array (b);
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

static AmDraft *
draft_from_json (const gchar *data, gsize len, const gchar *expected_id, GError **error)
{
  JsonParser *parser = json_parser_new ();
  JsonNode *root;
  JsonObject *o;
  AmDraft *draft = NULL;
  guint i;

  if (!json_parser_load_from_data (parser, data, (gssize) len, error))
    goto out;
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "a draft is a JSON object");
      goto out;
    }
  o = json_node_get_object (root);
  draft = am_draft_new ();
  draft->id = object_string (o, "id");
  draft->text = object_string (o, "text");
  draft->created = object_string (o, "created");
  draft->updated = object_string (o, "updated");
  if (draft->id == NULL || draft->text == NULL || draft->created == NULL || draft->updated == NULL
      || g_strcmp0 (draft->id, expected_id) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "the draft file is not a draft with its own id");
      goto fail;
    }
  if (json_object_has_member (o, "images"))
    {
      JsonNode *arr_node = json_object_get_member (o, "images");
      JsonArray *arr;

      if (!JSON_NODE_HOLDS_ARRAY (arr_node))
        {
          g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "the draft's images are not a list");
          goto fail;
        }
      arr = json_node_get_array (arr_node);
      for (i = 0; i < json_array_get_length (arr); i++)
        {
          JsonNode *el = json_array_get_element (arr, i);
          JsonObject *img;
          gchar *path;

          if (!JSON_NODE_HOLDS_OBJECT (el))
            {
              g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "an image in a draft is not an object");
              goto fail;
            }
          img = json_node_get_object (el);
          path = object_string (img, "path");
          if (path == NULL || !g_path_is_absolute (path))
            {
              g_free (path);
              g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "an image in a draft has no absolute path");
              goto fail;
            }
          {
            gchar *alt = object_string (img, "alt");

            am_draft_add_image (draft, path, alt);
            g_free (alt);
          }
          g_free (path);
        }
    }
  g_object_unref (parser);
  return draft;

fail:
  am_draft_free (draft);
  draft = NULL;
out:
  g_object_unref (parser);
  return draft;
}

/* ---- files ---------------------------------------------------------------- */

/* Read a draft file, refusing anything that is not a plain file the owner alone can read.
 * O_NOFOLLOW makes a symlink an error rather than a read through it. */
static gboolean
read_draft_file (const gchar *path, const gchar *id, gchar **data, gsize *len, GError **error)
{
  struct stat st;
  GString *buf;
  gchar chunk[4096];
  gint fd;

  fd = open (path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot read draft %s: %s", id, g_strerror (errno));
      return FALSE;
    }
  if (fstat (fd, &st) != 0 || !S_ISREG (st.st_mode))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "draft %s is not a regular file", id);
      close (fd);
      return FALSE;
    }
  if ((st.st_mode & (S_IRGRP | S_IROTH)) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED,
                   "draft %s is readable by other users, so it is not read (chmod 600 it)", id);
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
          g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot read draft %s: %s", id, g_strerror (errno));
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

/* ---- the public API ------------------------------------------------------- */

static gboolean
image_ok (const AmDraftImage *img, GError **error)
{
  if (img->path == NULL || !g_path_is_absolute (img->path))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "an image must have an absolute path");
      return FALSE;
    }
  if (img->alt != NULL && !g_utf8_validate (img->alt, -1, NULL))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "alt text is not valid UTF-8");
      return FALSE;
    }
  return TRUE;
}

gboolean
am_draft_save (const gchar *state_dir, AmDraft *draft, GError **error)
{
  gchar *id;
  gchar *created;
  gchar *updated;
  gchar *dir;
  gchar *path;
  gchar *data = NULL;
  gsize len = 0;
  AmDraft view;
  guint i;
  gboolean ok = FALSE;

  if (!state_dir_ok (state_dir, error))
    return FALSE;
  id = draft->id != NULL ? g_strdup (draft->id) : g_uuid_string_random ();
  if (!id_ok (id, error))
    goto out_id;
  if (draft->text != NULL && !g_utf8_validate (draft->text, -1, NULL))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "the draft text is not valid UTF-8");
      goto out_id;
    }
  for (i = 0; draft->images != NULL && i < draft->images->len; i++)
    if (!image_ok (g_ptr_array_index (draft->images, i), error))
      goto out_id;

  updated = now_iso ();
  created = draft->created != NULL ? g_strdup (draft->created) : g_strdup (updated);

  /* The directory is 0700 whether it is new or was made looser by hand. */
  dir = drafts_dir (state_dir);
  if (g_mkdir_with_parents (dir, 0700) != 0 || g_chmod (dir, 0700) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_LOCAL_WRITE, "cannot create %s: %s", dir, g_strerror (errno));
      g_free (dir);
      goto out_times;
    }
  g_free (dir);

  /* The view shares the draft's text and images; it only sets the fields this save sets. */
  view = *draft;
  view.id = id;
  view.created = created;
  view.updated = updated;
  data = draft_to_json (&view, &len);
  path = draft_path (state_dir, id);
  ok = write_atomic (path, data, len, error);
  g_free (path);
  g_free (data);
  if (!ok)
    goto out_times;

  g_free (draft->id);
  g_free (draft->created);
  g_free (draft->updated);
  draft->id = id;
  draft->created = created;
  draft->updated = updated;
  return TRUE;

out_times:
  g_free (created);
  g_free (updated);
out_id:
  g_free (id);
  return FALSE;
}

AmDraft *
am_draft_load (const gchar *state_dir, const gchar *id, GError **error)
{
  gchar *path;
  gchar *data = NULL;
  gsize len = 0;
  AmDraft *draft = NULL;

  if (!state_dir_ok (state_dir, error) || !id_ok (id, error))
    return NULL;
  path = draft_path (state_dir, id);
  if (read_draft_file (path, id, &data, &len, error))
    draft = draft_from_json (data, len, id, error);
  g_free (path);
  g_free (data);
  return draft;
}

/* Newest first, then by id. */
static gint
compare_newest_first (gconstpointer a, gconstpointer b)
{
  const AmDraft *x = *(AmDraft *const *) a;
  const AmDraft *y = *(AmDraft *const *) b;
  gint c = strcmp (y->updated, x->updated);

  return c != 0 ? c : strcmp (x->id, y->id);
}

GPtrArray *
am_draft_list (const gchar *state_dir, GError **error)
{
  GPtrArray *drafts = g_ptr_array_new_with_free_func ((GDestroyNotify) am_draft_free);
  gchar *dir;
  GDir *d;
  const gchar *name;

  if (!state_dir_ok (state_dir, error))
    {
      g_ptr_array_unref (drafts);
      return NULL;
    }
  dir = drafts_dir (state_dir);
  if (!g_file_test (dir, G_FILE_TEST_IS_DIR))
    {
      g_free (dir);
      return drafts;
    }
  d = g_dir_open (dir, 0, error);
  if (d == NULL)
    {
      g_free (dir);
      g_ptr_array_unref (drafts);
      return NULL;
    }
  while ((name = g_dir_read_name (d)) != NULL)
    {
      gchar *id;
      AmDraft *draft;
      GError *local = NULL;

      if (!g_str_has_suffix (name, DRAFT_SUFFIX))
        continue;
      id = g_strndup (name, strlen (name) - strlen (DRAFT_SUFFIX));
      if (!am_draft_id_valid (id))
        {
          g_free (id);
          continue;
        }
      draft = am_draft_load (state_dir, id, &local);
      if (draft == NULL)
        {
          g_printerr ("atmosphere-desktop: skipped draft %s: %s\n", id, local->message);
          g_error_free (local);
        }
      else
        g_ptr_array_add (drafts, draft);
      g_free (id);
    }
  g_dir_close (d);
  g_free (dir);
  g_ptr_array_sort (drafts, compare_newest_first);
  return drafts;
}

gboolean
am_draft_discard (const gchar *state_dir, const gchar *id, GError **error)
{
  gchar *path;
  gboolean ok;

  if (!state_dir_ok (state_dir, error) || !id_ok (id, error))
    return FALSE;
  path = draft_path (state_dir, id);
  ok = g_unlink (path) == 0;
  if (!ok)
    g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "cannot discard draft %s: %s", id, g_strerror (errno));
  g_free (path);
  return ok;
}

/* ---- restoring the composer's draft --------------------------------------- */

static gboolean
text_blank (const gchar *text)
{
  gchar *stripped;
  gboolean blank;

  if (text == NULL)
    return TRUE;
  stripped = g_strstrip (g_strdup (text));
  blank = stripped[0] == '\0';
  g_free (stripped);
  return blank;
}

const AmDraft *
am_draft_restore_candidate (const GPtrArray *drafts)
{
  const AmDraft *best = NULL;
  guint i;

  for (i = 0; drafts != NULL && i < drafts->len; i++)
    {
      const AmDraft *d = g_ptr_array_index (drafts, i);

      if (text_blank (d->text))
        continue;
      /* The same order as am_draft_list, so the result does not depend on the array's order. */
      if (best == NULL || compare_newest_first (&d, &best) < 0)
        best = d;
    }
  return best;
}

AmDraft *
am_draft_restore (const gchar *state_dir, GError **error)
{
  GPtrArray *drafts = am_draft_list (state_dir, error);
  const AmDraft *candidate;
  AmDraft *restored = NULL;

  if (drafts == NULL)
    return NULL;
  candidate = am_draft_restore_candidate (drafts);
  if (candidate != NULL)
    restored = am_draft_load (state_dir, candidate->id, error);
  g_ptr_array_unref (drafts);
  return restored;
}
