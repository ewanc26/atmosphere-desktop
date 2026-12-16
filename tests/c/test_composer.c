#include <glib.h>
#include "composer.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;
  gchar *text = NULL;
  GPtrArray *files = NULL;
  const gchar * const paths[] = { "/tmp/a.png", NULL };

  g_assert_false (am_composer_split_files (paths, &text, &files, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_cmpint (am_composer_run (NULL, NULL, paths, "", NULL, &error), ==, 1);
  AM_ASSERT_NOT_IMPLEMENTED (error);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/composer/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
