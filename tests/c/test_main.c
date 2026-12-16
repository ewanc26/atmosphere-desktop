#include <glib.h>
#include "main.h"

static void
test_stubs (void)
{
  gchar *argv[] = { "atmosphere-desktop", NULL };

  g_assert_cmpint (am_main (1, argv), ==, 1);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/main/stubs", test_stubs);
  return g_test_run ();
}
