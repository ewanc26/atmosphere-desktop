#include <glib.h>
#include "cli.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;
  gchar *argv[] = { "atmosphere-desktop", "status", NULL };

  g_assert_cmpint (am_cli_exit_code (NULL), ==, 1);
  g_assert_null (am_cli_config_path ());
  g_assert_null (am_cli_load_config (&error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_cli_save_config (NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_cmpint (am_cli_main (2, argv), ==, 1);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/cli/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
