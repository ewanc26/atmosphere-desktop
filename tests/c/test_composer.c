/* The post window's logic, headless: splitting shared files, the text state, the grapheme
 * count, the image cap and when Post is enabled. The window itself is not opened here (no display
 * in CI). */
#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include "composer.h"
#include "am-test-util.h"

static gchar *tmp_dir;

/* The fixtures live in a fresh directory under the temporary directory, removed after the run. */
static void
remove_tmp_dir (void)
{
  GDir *dir = g_dir_open (tmp_dir, 0, NULL);
  const gchar *name;

  while (dir != NULL && (name = g_dir_read_name (dir)) != NULL)
    {
      gchar *path = g_build_filename (tmp_dir, name, NULL);

      g_unlink (path);
      g_free (path);
    }
  if (dir != NULL)
    g_dir_close (dir);
  g_rmdir (tmp_dir);
  g_free (tmp_dir);
}

static gchar *
write_file (const gchar *name, const gchar *contents, gsize len)
{
  gchar *path = g_build_filename (tmp_dir, name, NULL);

  g_assert_true (g_file_set_contents (path, contents, (gssize) len, NULL));
  return path;
}

static void
test_split_files (void)
{
  GError *error = NULL;
  gchar *note = write_file ("note.txt", "shared\r\ntext\n", 13);
  gchar *bad = write_file ("bad.txt", "bad\xff", 4);
  gchar *big_contents = g_strnfill (16385, 'x');
  gchar *big = write_file ("big.txt", big_contents, 16385);
  gchar *photo = g_build_filename (tmp_dir, "photo.JPG", NULL);
  gchar *missing = g_build_filename (tmp_dir, "missing.txt", NULL);
  gchar *file_uri = g_strconcat ("file://", note, NULL);
  gchar *text = NULL;
  GPtrArray *files = NULL;
  const gchar * const paths[] = { file_uri, photo, missing, big, bad, NULL };

  g_assert_true (am_composer_split_files (paths, &text, &files, &error));
  g_assert_no_error (error);
  /* Text files in order, with universal newlines and invalid UTF-8 replaced; the big file is skipped. */
  g_assert_cmpstr (text, ==, "shared\ntext\n\nbad\xef\xbf\xbd");
  /* Images keep their order and are not checked for existence, as in Python. */
  g_assert_cmpuint (files->len, ==, 1);
  g_assert_cmpstr (files->pdata[0], ==, photo);

  g_ptr_array_unref (files);
  g_free (text);
  g_free (file_uri);
  g_free (missing);
  g_free (photo);
  g_free (big);
  g_free (big_contents);
  g_free (bad);
  g_free (note);
}

static void
test_split_files_suffixes (void)
{
  GError *error = NULL;
  gchar *text = NULL;
  GPtrArray *files = NULL;
  const gchar * const paths[] = { "/x/a.HEIC", "/x/b.webp", "/x/c.avif", "/x/d.gif", "/x/e.txt", NULL };

  g_assert_true (am_composer_split_files (paths, &text, &files, &error));
  g_assert_no_error (error);
  /* e.txt does not exist, so it adds no text; the four image suffixes are images, case-insensitively. */
  g_assert_cmpstr (text, ==, "");
  g_assert_cmpuint (files->len, ==, 4);
  g_assert_cmpstr (files->pdata[0], ==, "/x/a.HEIC");

  g_ptr_array_unref (files);
  g_free (text);
}

static void
test_join_text (void)
{
  gchar *joined;

  joined = am_composer_join_text ("", "");
  g_assert_cmpstr (joined, ==, "");
  g_free (joined);

  joined = am_composer_join_text ("typed", "");
  g_assert_cmpstr (joined, ==, "typed");
  g_free (joined);

  joined = am_composer_join_text ("", "from file");
  g_assert_cmpstr (joined, ==, "from file");
  g_free (joined);

  joined = am_composer_join_text ("typed", "from file");
  g_assert_cmpstr (joined, ==, "typed\n\nfrom file");
  g_free (joined);
}

static void
test_remaining (void)
{
  gchar *long_text = g_strnfill (301, 'a');
  gchar *limit_text = g_strnfill (300, 'a');

  g_assert_cmpint (am_composer_remaining (""), ==, 300);
  g_assert_cmpint (am_composer_remaining ("hello"), ==, 295);
  /* A letter and a combining accent are one grapheme. */
  g_assert_cmpint (am_composer_remaining ("e\xcc\x81"), ==, 299);
  g_assert_cmpint (am_composer_remaining (limit_text), ==, 0);
  /* Over the limit the count goes negative, as the window shows it. */
  g_assert_cmpint (am_composer_remaining (long_text), ==, -1);

  g_free (long_text);
  g_free (limit_text);
}

static void
test_can_post (void)
{
  gchar *limit_text = g_strnfill (300, 'a');
  gchar *long_text = g_strnfill (301, 'a');

  g_assert_false (am_composer_can_post (NULL, 0));
  g_assert_false (am_composer_can_post ("", 0));
  /* No text is postable only with at least one image. */
  g_assert_true (am_composer_can_post ("", 1));
  g_assert_true (am_composer_can_post ("", 4));
  g_assert_true (am_composer_can_post ("hello", 0));
  g_assert_true (am_composer_can_post (limit_text, 0));
  g_assert_false (am_composer_can_post (long_text, 0));
  g_assert_false (am_composer_can_post (long_text, 2));

  g_free (limit_text);
  g_free (long_text);
}

static void
test_visible_images (void)
{
  g_assert_cmpuint (am_composer_visible_images (0), ==, 0);
  g_assert_cmpuint (am_composer_visible_images (3), ==, 3);
  g_assert_cmpuint (am_composer_visible_images (4), ==, 4);
  g_assert_cmpuint (am_composer_visible_images (7), ==, 4);
}

#ifndef AM_HAVE_GTK4
static void
test_window_unavailable (void)
{
  GError *error = NULL;
  const gchar * const paths[] = { NULL };

  g_assert_cmpint (am_composer_run (NULL, NULL, paths, "", NULL, NULL, NULL, &error), ==, 1);
  g_assert_error (error, AM_ERROR, AM_ERROR_UNAVAILABLE);
  g_clear_error (&error);
}
#endif

int
main (int argc, char **argv)
{
  gint status;

  g_test_init (&argc, &argv, NULL);
  tmp_dir = g_dir_make_tmp ("am-composer-XXXXXX", NULL);
  g_assert_nonnull (tmp_dir);

  g_test_add_func ("/composer/split-files", test_split_files);
  g_test_add_func ("/composer/split-files-suffixes", test_split_files_suffixes);
  g_test_add_func ("/composer/join-text", test_join_text);
  g_test_add_func ("/composer/remaining", test_remaining);
  g_test_add_func ("/composer/can-post", test_can_post);
  g_test_add_func ("/composer/visible-images", test_visible_images);
#ifndef AM_HAVE_GTK4
  g_test_add_func ("/composer/window-unavailable", test_window_unavailable);
#endif

  status = g_test_run ();
  remove_tmp_dir ();
  return status;
}
