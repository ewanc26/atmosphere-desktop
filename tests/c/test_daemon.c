#include <glib.h>
#include "daemon.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;

  g_assert_null (am_daemon_new ("https://bsky.app", 120, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  am_daemon_free (NULL);
  g_assert_cmpint (am_daemon_run (NULL, &error), ==, 1);
  AM_ASSERT_NOT_IMPLEMENTED (error);
  am_daemon_log ("stub");
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/daemon/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
