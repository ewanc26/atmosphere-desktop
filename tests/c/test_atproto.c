#include <glib.h>
#include "atproto.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;
  AmAtprotoIdentity identity = {0};
  AmAtprotoProfile profile = {0};

  am_atproto_identity_clear (&identity);
  am_atproto_profile_clear (&profile);
  g_assert_null (am_atproto_client_new (AM_ATPROTO_DEFAULT_PLC_URL, AM_ATPROTO_DEFAULT_RESOLVER_URL, NULL));
  am_atproto_client_free (NULL);
  g_assert_false (am_atproto_resolve (NULL, "alice.example", &identity, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_atproto_profile (NULL, &identity, &profile, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_atproto_avatar (NULL, &profile, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_atproto_cid_matches ("bafkrei", NULL, 0));
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/atproto/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
