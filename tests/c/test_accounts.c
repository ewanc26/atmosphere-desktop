#include <glib.h>
#include "accounts.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;

  g_assert_null (am_accounts_new (&error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  am_accounts_free (NULL);
  g_assert_null (am_accounts_get_real_name (NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_accounts_get_icon_file (NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_accounts_set_real_name (NULL, "Alice", &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_accounts_set_icon_file (NULL, "/tmp/face", &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/accounts/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
