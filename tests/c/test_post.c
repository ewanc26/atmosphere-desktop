#include <glib.h>
#include "post.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;

  g_assert_cmpuint (am_post_grapheme_count ("hello"), ==, 0);
  g_assert_null (am_post_facets ("hello", NULL, NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_post_default_langs ());
  g_assert_null (am_post_now ());
  g_assert_false (am_post_validate ("hello", NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_post_publish (NULL, "hello", NULL, NULL, NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/post/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
