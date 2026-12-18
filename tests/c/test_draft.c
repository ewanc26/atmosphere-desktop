/*
 * The local draft store (draft.c): the round trip, the file modes, atomic replacement,
 * the path and content refusals, discard, and that a listing ignores what is not a draft.
 * Every case uses a scratch state directory under the temporary directory. No network.
 */
#define _DEFAULT_SOURCE  /* symlink is POSIX, not C11 */

#include <glib.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include "draft.h"

static gchar *
scratch_root (void)
{
  GError *error = NULL;
  gchar *root = g_dir_make_tmp ("am-draft-XXXXXX", &error);

  g_assert_no_error (error);
  return root;
}

/* Remove a scratch tree. Symbolic links are removed themselves, never followed. */
static void
remove_tree (const gchar *path)
{
  if (g_file_test (path, G_FILE_TEST_IS_DIR) && !g_file_test (path, G_FILE_TEST_IS_SYMLINK))
    {
      GDir *d = g_dir_open (path, 0, NULL);
      const gchar *name;

      if (d != NULL)
        {
          while ((name = g_dir_read_name (d)) != NULL)
            {
              gchar *child = g_build_filename (path, name, NULL);

              remove_tree (child);
              g_free (child);
            }
          g_dir_close (d);
        }
      g_rmdir (path);
    }
  else
    g_unlink (path);
}

static gchar *
drafts_dir (const gchar *root)
{
  return g_build_filename (root, "drafts", NULL);
}

static gchar *
draft_file (const gchar *root, const gchar *id)
{
  gchar *dir = drafts_dir (root);
  gchar *name = g_strconcat (id, ".json", NULL);
  gchar *path = g_build_filename (dir, name, NULL);

  g_free (dir);
  g_free (name);
  return path;
}

static guint
mode_of (const gchar *path)
{
  struct stat st;

  g_assert_cmpint (g_stat (path, &st), ==, 0);
  return st.st_mode & 07777;
}

/* Write raw content into the drafts directory with the given mode, for the refusal cases. */
static void
write_raw (const gchar *root, const gchar *name, const gchar *content, guint mode)
{
  gchar *dir = drafts_dir (root);
  gchar *path = g_build_filename (dir, name, NULL);
  GError *error = NULL;

  g_mkdir_with_parents (dir, 0700);
  g_assert_true (g_file_set_contents (path, content, -1, &error));
  g_assert_no_error (error);
  g_assert_cmpint (g_chmod (path, mode), ==, 0);
  g_free (path);
  g_free (dir);
}

/* A draft with text, one image and alt text, ready to save. */
static AmDraft *
sample_draft (const gchar *root)
{
  AmDraft *draft = am_draft_new ();
  gchar *image = g_build_filename (root, "photo.png", NULL);

  draft->text = g_strdup ("Hello, w\xc3\xb6rld \xf0\x9f\x8c\xa7");
  am_draft_add_image (draft, image, "A cat on a wall");
  g_free (image);
  return draft;
}

static void
test_round_trip (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmDraft *draft = sample_draft (root);
  AmDraft *loaded;
  gchar *id;

  g_assert_true (am_draft_save (root, draft, &error));
  g_assert_no_error (error);
  g_assert_nonnull (draft->id);
  g_assert_true (am_draft_id_valid (draft->id));
  g_assert_nonnull (draft->created);
  g_assert_cmpstr (draft->created, ==, draft->updated);
  id = g_strdup (draft->id);

  loaded = am_draft_load (root, id, &error);
  g_assert_no_error (error);
  g_assert_nonnull (loaded);
  g_assert_cmpstr (loaded->id, ==, id);
  g_assert_cmpstr (loaded->text, ==, draft->text);
  g_assert_cmpstr (loaded->created, ==, draft->created);
  g_assert_cmpstr (loaded->updated, ==, draft->updated);
  g_assert_cmpuint (loaded->images->len, ==, 1);
  {
    const AmDraftImage *img = g_ptr_array_index (loaded->images, 0);
    const AmDraftImage *orig = g_ptr_array_index (draft->images, 0);

    g_assert_cmpstr (img->path, ==, orig->path);
    g_assert_cmpstr (img->alt, ==, "A cat on a wall");
  }

  am_draft_free (loaded);
  am_draft_free (draft);
  g_free (id);
  remove_tree (root);
  g_free (root);
}

static void
test_resave_keeps_id_and_created (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmDraft *draft = sample_draft (root);
  AmDraft *loaded;
  gchar *id;
  gchar *created;

  g_assert_true (am_draft_save (root, draft, &error));
  g_assert_no_error (error);
  id = g_strdup (draft->id);
  created = g_strdup (draft->created);

  g_free (draft->text);
  draft->text = g_strdup ("Second version");
  g_assert_true (am_draft_save (root, draft, &error));
  g_assert_no_error (error);
  g_assert_cmpstr (draft->id, ==, id);
  g_assert_cmpstr (draft->created, ==, created);

  loaded = am_draft_load (root, id, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (loaded->text, ==, "Second version");
  g_assert_cmpstr (loaded->created, ==, created);

  am_draft_free (loaded);
  am_draft_free (draft);
  g_free (id);
  g_free (created);
  remove_tree (root);
  g_free (root);
}

static void
test_file_modes (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmDraft *draft = sample_draft (root);
  gchar *dir = drafts_dir (root);
  gchar *path;

  g_assert_true (am_draft_save (root, draft, &error));
  g_assert_no_error (error);
  path = draft_file (root, draft->id);
  g_assert_cmpuint (mode_of (dir), ==, 0700);
  g_assert_cmpuint (mode_of (path), ==, 0600);

  /* A directory made looser by hand is tightened on the next save. */
  g_assert_cmpint (g_chmod (dir, 0755), ==, 0);
  g_assert_true (am_draft_save (root, draft, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (mode_of (dir), ==, 0700);

  g_free (path);
  g_free (dir);
  am_draft_free (draft);
  remove_tree (root);
  g_free (root);
}

static void
test_atomic_replace (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmDraft *draft = sample_draft (root);
  gchar *dir = drafts_dir (root);
  GDir *d;
  const gchar *name;
  guint count = 0;
  gchar *path;

  g_assert_true (am_draft_save (root, draft, &error));
  g_assert_no_error (error);
  g_free (draft->text);
  draft->text = g_strdup ("Replaced in full");
  g_assert_true (am_draft_save (root, draft, &error));
  g_assert_no_error (error);

  /* The replacement is the whole file, and no temporary file is left beside it. */
  path = draft_file (root, draft->id);
  {
    gchar *contents = NULL;

    g_assert_true (g_file_get_contents (path, &contents, NULL, &error));
    g_assert_no_error (error);
    g_assert_nonnull (strstr (contents, "Replaced in full"));
    g_assert_null (strstr (contents, "Hello"));
    g_free (contents);
  }
  d = g_dir_open (dir, 0, &error);
  g_assert_no_error (error);
  while ((name = g_dir_read_name (d)) != NULL)
    {
      gchar *expected = g_strconcat (draft->id, ".json", NULL);

      count++;
      g_assert_cmpstr (name, ==, expected);
      g_free (expected);
    }
  g_dir_close (d);
  g_assert_cmpuint (count, ==, 1);

  g_free (path);
  g_free (dir);
  am_draft_free (draft);
  remove_tree (root);
  g_free (root);
}

static void
test_refuses_bad_ids_and_content (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmDraft *draft;
  gchar *long_id;
  guint i;
  const gchar *bad[] = { "", "..", "../escape", "a/b", "/etc/passwd", ".hidden", "a.b", "a b", NULL };

  /* The id is a plain token: nothing outside letters, digits, '-' and '_' gets through. */
  for (i = 0; bad[i] != NULL; i++)
    g_assert_false (am_draft_id_valid (bad[i]));
  g_assert_false (am_draft_id_valid (NULL));
  g_assert_true (am_draft_id_valid ("a-b_C9"));
  long_id = g_strnfill (64, 'x');
  g_assert_true (am_draft_id_valid (long_id));
  g_free (long_id);
  long_id = g_strnfill (65, 'x');
  g_assert_false (am_draft_id_valid (long_id));
  g_free (long_id);

  for (i = 0; bad[i] != NULL; i++)
    {
      AmDraft *loaded = am_draft_load (root, bad[i], &error);

      g_assert_null (loaded);
      g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
      g_clear_error (&error);
      g_assert_false (am_draft_discard (root, bad[i], &error));
      g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
      g_clear_error (&error);
    }

  /* A save under a bad id writes nothing, not even outside the drafts directory. */
  draft = am_draft_new ();
  draft->id = g_strdup ("../escape");
  draft->text = g_strdup ("x");
  g_assert_false (am_draft_save (root, draft, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
  {
    gchar *escaped = g_build_filename (root, "escape.json", NULL);

    g_assert_false (g_file_test (escaped, G_FILE_TEST_EXISTS));
    g_free (escaped);
  }
  am_draft_free (draft);

  /* Text must be UTF-8, and an image path must be absolute. */
  draft = am_draft_new ();
  draft->text = g_strdup ("bad \xff byte");
  g_assert_false (am_draft_save (root, draft, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
  am_draft_free (draft);

  draft = am_draft_new ();
  draft->text = g_strdup ("relative image");
  am_draft_add_image (draft, "photo.png", NULL);
  g_assert_false (am_draft_save (root, draft, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
  am_draft_free (draft);

  /* A missing state directory is refused. */
  g_assert_null (am_draft_load ("", "abc", &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);

  /* A file whose content names another id is not that draft. */
  write_raw (root, "aaa.json", "{\"id\":\"bbb\",\"text\":\"t\",\"created\":\"c\",\"updated\":\"u\",\"images\":[]}", 0600);
  g_assert_null (am_draft_load (root, "aaa", &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);

  remove_tree (root);
  g_free (root);
}

static void
test_refuses_readable_by_others (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmDraft *draft = sample_draft (root);
  AmDraft *loaded;
  GPtrArray *listed;
  gchar *path;

  g_assert_true (am_draft_save (root, draft, &error));
  g_assert_no_error (error);
  path = draft_file (root, draft->id);

  g_assert_cmpint (g_chmod (path, 0644), ==, 0);
  loaded = am_draft_load (root, draft->id, &error);
  g_assert_null (loaded);
  g_assert_error (error, AM_ERROR, AM_ERROR_FAILED);
  g_clear_error (&error);
  listed = am_draft_list (root, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (listed->len, ==, 0);
  g_ptr_array_unref (listed);

  g_assert_cmpint (g_chmod (path, 0640), ==, 0);
  g_assert_null (am_draft_load (root, draft->id, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_FAILED);
  g_clear_error (&error);

  /* Owner-only again: readable. */
  g_assert_cmpint (g_chmod (path, 0600), ==, 0);
  loaded = am_draft_load (root, draft->id, &error);
  g_assert_no_error (error);
  g_assert_nonnull (loaded);
  am_draft_free (loaded);

  g_free (path);
  am_draft_free (draft);
  remove_tree (root);
  g_free (root);
}

static void
test_refuses_symlink (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  gchar *target = g_build_filename (root, "elsewhere.json", NULL);
  gchar *dir = drafts_dir (root);
  gchar *link = g_build_filename (dir, "linked.json", NULL);

  g_assert_true (g_file_set_contents (target,
                                      "{\"id\":\"linked\",\"text\":\"t\",\"created\":\"c\",\"updated\":\"u\",\"images\":[]}",
                                      -1, &error));
  g_assert_no_error (error);
  g_assert_cmpint (g_chmod (target, 0600), ==, 0);
  g_mkdir_with_parents (dir, 0700);
  g_assert_cmpint (symlink (target, link), ==, 0);

  g_assert_null (am_draft_load (root, "linked", &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_FAILED);
  g_clear_error (&error);

  g_free (link);
  g_free (dir);
  g_free (target);
  remove_tree (root);
  g_free (root);
}

static void
test_discard (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmDraft *draft = sample_draft (root);
  gchar *id;
  gchar *path;
  AmDraft *loaded;

  g_assert_true (am_draft_save (root, draft, &error));
  g_assert_no_error (error);
  id = g_strdup (draft->id);
  path = draft_file (root, id);
  g_assert_true (g_file_test (path, G_FILE_TEST_EXISTS));

  g_assert_true (am_draft_discard (root, id, &error));
  g_assert_no_error (error);
  g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
  loaded = am_draft_load (root, id, &error);
  g_assert_null (loaded);
  g_assert_error (error, AM_ERROR, AM_ERROR_FAILED);
  g_clear_error (&error);

  /* Discarding a draft that is already gone is an error, not a silent success. */
  g_assert_false (am_draft_discard (root, id, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_FAILED);
  g_clear_error (&error);

  g_free (path);
  g_free (id);
  am_draft_free (draft);
  remove_tree (root);
  g_free (root);
}

static void
test_list_ignores_non_drafts (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  GPtrArray *listed;
  AmDraft *a = sample_draft (root);
  AmDraft *b = sample_draft (root);
  gchar *dir;
  gchar *sub;
  gchar *ids[2];

  /* No drafts directory yet: an empty list, not an error. */
  listed = am_draft_list (root, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (listed->len, ==, 0);
  g_ptr_array_unref (listed);

  g_assert_true (am_draft_save (root, a, &error));
  g_assert_no_error (error);
  g_assert_true (am_draft_save (root, b, &error));
  g_assert_no_error (error);
  ids[0] = a->id;
  ids[1] = b->id;

  /* Files and directories that are not drafts sit beside them. */
  dir = drafts_dir (root);
  write_raw (root, "notes.txt", "not a draft", 0600);
  write_raw (root, "backup.json.bak", "{}", 0600);
  write_raw (root, "bad.id.json", "{}", 0600);
  write_raw (root, ".hidden.json.XXXXXX", "{}", 0600);
  sub = g_build_filename (dir, "folder.json", NULL);
  g_assert_cmpint (g_mkdir (sub, 0700), ==, 0);

  listed = am_draft_list (root, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (listed->len, ==, 2);
  {
    guint i;

    for (i = 0; i < listed->len; i++)
      {
        const AmDraft *d = g_ptr_array_index (listed, i);

        g_assert_true (g_strcmp0 (d->id, ids[0]) == 0 || g_strcmp0 (d->id, ids[1]) == 0);
        g_assert_cmpstr (d->text, !=, NULL);
      }
  }
  g_ptr_array_unref (listed);

  g_free (sub);
  g_free (dir);
  am_draft_free (a);
  am_draft_free (b);
  remove_tree (root);
  g_free (root);
}

static void
test_list_newest_first (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  GPtrArray *listed;

  /* Fixtures with fixed times, so the order does not depend on the clock. */
  write_raw (root, "old1.json",
             "{\"id\":\"old1\",\"text\":\"o\",\"created\":\"2001-01-01T00:00:00Z\","
             "\"updated\":\"2001-01-01T00:00:00Z\",\"images\":[]}", 0600);
  write_raw (root, "new1.json",
             "{\"id\":\"new1\",\"text\":\"n\",\"created\":\"2020-01-01T00:00:00Z\","
             "\"updated\":\"2020-06-01T00:00:00Z\",\"images\":[]}", 0600);

  listed = am_draft_list (root, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (listed->len, ==, 2);
  g_assert_cmpstr (((AmDraft *) g_ptr_array_index (listed, 0))->id, ==, "new1");
  g_assert_cmpstr (((AmDraft *) g_ptr_array_index (listed, 1))->id, ==, "old1");
  g_ptr_array_unref (listed);

  remove_tree (root);
  g_free (root);
}

/* A draft in memory only, for the pure restore choice. */
static AmDraft *
memory_draft (const gchar *id, const gchar *text, const gchar *updated)
{
  AmDraft *draft = am_draft_new ();

  draft->id = g_strdup (id);
  draft->text = g_strdup (text);
  draft->created = g_strdup (updated);
  draft->updated = g_strdup (updated);
  return draft;
}

static void
test_restore_candidate_choice (void)
{
  GPtrArray *drafts = g_ptr_array_new_with_free_func ((GDestroyNotify) am_draft_free);
  GPtrArray *reversed = g_ptr_array_new ();
  const AmDraft *c;
  guint i;

  /* Newest first, as am_draft_list orders them: the newest blank one is skipped. */
  g_ptr_array_add (drafts, memory_draft ("blank-new", " \n\t ", "2026-03-03T10:00:00Z"));
  g_ptr_array_add (drafts, memory_draft ("text-mid", "Middle", "2026-03-02T10:00:00Z"));
  g_ptr_array_add (drafts, memory_draft ("text-old", "Older", "2026-03-01T10:00:00Z"));
  c = am_draft_restore_candidate (drafts);
  g_assert_nonnull (c);
  g_assert_cmpstr (c->id, ==, "text-mid");

  /* The choice does not depend on the order the array is in. */
  for (i = drafts->len; i > 0; i--)
    g_ptr_array_add (reversed, g_ptr_array_index (drafts, i - 1));
  c = am_draft_restore_candidate (reversed);
  g_assert_cmpstr (c->id, ==, "text-mid");
  g_ptr_array_unref (reversed);

  /* Only blank drafts, or none: nothing to restore. */
  g_ptr_array_unref (drafts);
  drafts = g_ptr_array_new_with_free_func ((GDestroyNotify) am_draft_free);
  g_assert_null (am_draft_restore_candidate (drafts));
  g_ptr_array_add (drafts, memory_draft ("empty", "", "2026-03-04T10:00:00Z"));
  g_assert_null (am_draft_restore_candidate (drafts));
  g_assert_null (am_draft_restore_candidate (NULL));
  g_ptr_array_unref (drafts);
}

/* Equal timestamps: the id decides, as am_draft_list does, so the choice is still fixed. */
static void
test_restore_candidate_tie (void)
{
  GPtrArray *drafts = g_ptr_array_new_with_free_func ((GDestroyNotify) am_draft_free);
  const AmDraft *c;

  g_ptr_array_add (drafts, memory_draft ("zeta", "Z", "2026-03-05T10:00:00Z"));
  g_ptr_array_add (drafts, memory_draft ("alpha", "A", "2026-03-05T10:00:00Z"));
  c = am_draft_restore_candidate (drafts);
  g_assert_cmpstr (c->id, ==, "alpha");
  g_ptr_array_unref (drafts);
}

static void
test_restore_reads_store (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmDraft *blank = am_draft_new ();
  AmDraft *text = am_draft_new ();
  AmDraft *restored;
  gchar *id;

  g_assert_null (am_draft_restore (root, &error));
  g_assert_no_error (error);

  blank->text = g_strdup ("");
  g_assert_true (am_draft_save (root, blank, &error));
  g_assert_no_error (error);
  text->text = g_strdup ("Still unsent");
  g_assert_true (am_draft_save (root, text, &error));
  g_assert_no_error (error);
  id = g_strdup (text->id);

  restored = am_draft_restore (root, &error);
  g_assert_no_error (error);
  g_assert_nonnull (restored);
  g_assert_cmpstr (restored->id, ==, id);
  g_assert_cmpstr (restored->text, ==, "Still unsent");
  am_draft_free (restored);

  /* Once the text draft is discarded, only the blank one is left: nothing to restore. */
  g_assert_true (am_draft_discard (root, id, &error));
  g_assert_no_error (error);
  g_assert_null (am_draft_restore (root, &error));
  g_assert_no_error (error);

  am_draft_free (blank);
  am_draft_free (text);
  g_free (id);
  remove_tree (root);
  g_free (root);
}


int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/draft/round-trip", test_round_trip);
  g_test_add_func ("/draft/resave-keeps-id-and-created", test_resave_keeps_id_and_created);
  g_test_add_func ("/draft/file-modes", test_file_modes);
  g_test_add_func ("/draft/atomic-replace", test_atomic_replace);
  g_test_add_func ("/draft/refuses-bad-ids-and-content", test_refuses_bad_ids_and_content);
  g_test_add_func ("/draft/refuses-readable-by-others", test_refuses_readable_by_others);
  g_test_add_func ("/draft/refuses-symlink", test_refuses_symlink);
  g_test_add_func ("/draft/discard", test_discard);
  g_test_add_func ("/draft/list-ignores-non-drafts", test_list_ignores_non_drafts);
  g_test_add_func ("/draft/list-newest-first", test_list_newest_first);
  g_test_add_func ("/draft/restore-candidate", test_restore_candidate_choice);
  g_test_add_func ("/draft/restore-candidate-tie", test_restore_candidate_tie);
  g_test_add_func ("/draft/restore-reads-store", test_restore_reads_store);
  return g_test_run ();
}
