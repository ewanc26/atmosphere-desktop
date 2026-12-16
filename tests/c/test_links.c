#include <glib.h>
#include "links.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;
  gchar *authority = NULL, *collection = NULL, *rkey = NULL;
  AmSpaceUri parts = {0};

  g_assert_false (am_links_parse_at_uri ("at://did:plc:x/a/b", &authority, &collection, &rkey, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_links_is_space_uri ("at:space/x"));
  g_assert_false (am_links_parse_space_uri ("at:space/x", &parts, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_links_web_url ("at://did:plc:x", AM_LINKS_DEFAULT_WEB_CLIENT, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_links_profile_url ("alice.example", AM_LINKS_DEFAULT_WEB_CLIENT, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_links_open_url ("https://bsky.app", &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  am_space_uri_clear (&parts);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/links/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
