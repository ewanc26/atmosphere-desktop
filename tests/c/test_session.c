#include <glib.h>
#include "session.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;

  g_assert_null (am_session_login (NULL, NULL, "password", NULL, AM_SESSION_DEFAULT_APPVIEW, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_session_open (NULL, NULL, NULL, AM_SESSION_DEFAULT_APPVIEW, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_session_logout (NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_session_call (NULL, "app.bsky.actor.getProfile", NULL, NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  am_session_free (NULL);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/session/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
