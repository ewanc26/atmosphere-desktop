#include <glib.h>
#include "main.h"

/* The entry point's exit codes: no network, no session bus and no config are touched. */
static void
test_version_and_help (void)
{
  gchar *version[] = { "atmosphere-desktop", "--version", NULL };
  gchar *help[] = { "atmosphere-desktop", "--help", NULL };

  g_assert_cmpint (am_main (2, version), ==, 0);
  g_assert_cmpint (am_main (2, help), ==, 0);
}

static void
test_usage_errors (void)
{
  gchar *bare[] = { "atmosphere-desktop", NULL };
  gchar *unknown[] = { "atmosphere-desktop", "frobnicate", NULL };

  g_assert_cmpint (am_main (1, bare), ==, 2);
  g_assert_cmpint (am_main (2, unknown), ==, 2);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/main/version-and-help", test_version_and_help);
  g_test_add_func ("/main/usage-errors", test_usage_errors);
  return g_test_run ();
}
