#include <glib.h>
#include "wolfram.h"

static void
test_stubs (void)
{
  g_assert_false (am_wolfram_available ());
  g_assert_null (am_wolfram_unavailable_reason ());
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/wolfram/stubs", test_stubs);
  return g_test_run ();
}
