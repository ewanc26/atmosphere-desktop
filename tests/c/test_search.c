#include <glib.h>
#include "search.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;

  g_assert_null (am_search_query_from ("@alice"));
  g_assert_null (am_searcher_search (NULL, "alice", &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  am_searcher_free (NULL);
  g_assert_null (am_search_actor_title (NULL));
  g_assert_null (am_search_actor_subtitle (NULL));
  g_assert_null (am_search_gnome_xml ());
  g_assert_null (am_search_krunner_xml ());
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/search/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
