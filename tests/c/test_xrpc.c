#include <glib.h>
#include "xrpc.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  gchar *code = NULL, *message = NULL;

  g_assert_false (am_xrpc_error_fields (NULL, 0, &code, &message));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/xrpc/stubs", test_stubs);
  return g_test_run ();
}
