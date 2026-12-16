#include <glib.h>
#include "oauth.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;
  gchar *client_id = NULL, *redirect_uri = NULL;

  g_assert_false (am_oauth_loopback_ids (8080, &client_id, &redirect_uri, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_oauth_callback_server_new (&error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  am_oauth_callback_server_free (NULL);
  g_assert_null (am_oauth_callback_server_wait (NULL, AM_OAUTH_SIGN_IN_TIMEOUT, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_oauth_sign_in (NULL, NULL, NULL, NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_oauth_session_call (NULL, "app.bsky.actor.getProfile", NULL, NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_oauth_session_logout (NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  am_oauth_session_free (NULL);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/oauth/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
