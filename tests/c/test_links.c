/*
 * Ported from the Links class and the link tests in the Python desktop tests.
 * Covers at:// and at:space/ parsing through libwolfram, the web URLs, and
 * the refusal of non-HTTPS links. The browser is never launched.
 */
#include <glib.h>

#include "links.h"

#define DID "did:plc:abcdefghijklmnopqrstuvwx"
#define OTHER "did:plc:zzzzzzzzzzzzzzzzzzzzzzzz"

/* Web URL that must fail as invalid input. */
static void
assert_web_url_refused (const gchar *uri)
{
  GError *error = NULL;
  gchar *url = am_links_web_url (uri, AM_LINKS_DEFAULT_WEB_CLIENT, &error);

  g_assert_null (url);
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
}

static void
test_post (void)
{
  GError *error = NULL;
  gchar *url = am_links_web_url ("at://" DID "/app.bsky.feed.post/3kabc", AM_LINKS_DEFAULT_WEB_CLIENT, &error);

  g_assert_no_error (error);
  g_assert_cmpstr (url, ==, "https://bsky.app/profile/" DID "/post/3kabc");
  g_free (url);
}

static void
test_profile_and_handle (void)
{
  GError *error = NULL;
  gchar *url = am_links_web_url ("at://alice.test", AM_LINKS_DEFAULT_WEB_CLIENT, &error);
  gchar *profile = am_links_profile_url ("alice.test", AM_LINKS_DEFAULT_WEB_CLIENT, &error);
  gchar *self = am_links_web_url ("at://" DID "/app.bsky.actor.profile/self", AM_LINKS_DEFAULT_WEB_CLIENT, &error);

  g_assert_no_error (error);
  g_assert_cmpstr (url, ==, "https://bsky.app/profile/alice.test");
  g_assert_cmpstr (profile, ==, "https://bsky.app/profile/alice.test");
  g_assert_cmpstr (self, ==, "https://bsky.app/profile/" DID);
  g_free (url);
  g_free (profile);
  g_free (self);
}

static void
test_lists_feeds_starter_packs (void)
{
  GError *error = NULL;
  gchar *list = am_links_web_url ("at://" DID "/app.bsky.graph.list/3x", AM_LINKS_DEFAULT_WEB_CLIENT, &error);
  gchar *feed = am_links_web_url ("at://" DID "/app.bsky.feed.generator/f", AM_LINKS_DEFAULT_WEB_CLIENT, &error);
  gchar *pack = am_links_web_url ("at://" DID "/app.bsky.graph.starterpack/s", AM_LINKS_DEFAULT_WEB_CLIENT, &error);

  g_assert_no_error (error);
  g_assert_cmpstr (list, ==, "https://bsky.app/profile/" DID "/lists/3x");
  g_assert_cmpstr (feed, ==, "https://bsky.app/profile/" DID "/feed/f");
  g_assert_cmpstr (pack, ==, "https://bsky.app/starter-pack/" DID "/s");
  g_free (list);
  g_free (feed);
  g_free (pack);
}

static void
test_other_records_go_to_record_viewer (void)
{
  GError *error = NULL;
  gchar *url = am_links_web_url ("at://" DID "/sh.tangled.repo/abc", AM_LINKS_DEFAULT_WEB_CLIENT, &error);

  g_assert_no_error (error);
  g_assert_cmpstr (url, ==, "https://pdsls.dev/at://" DID "/sh.tangled.repo/abc");
  g_free (url);
}

static void
test_web_plus_at_and_custom_client (void)
{
  GError *error = NULL;
  gchar *url = am_links_web_url ("web+at://" DID "/app.bsky.feed.post/x", "https://deer.social/", &error);

  g_assert_no_error (error);
  g_assert_cmpstr (url, ==, "https://deer.social/profile/" DID "/post/x");
  g_free (url);
}

static void
test_rejects_junk (void)
{
  assert_web_url_refused ("https://bsky.app");
  assert_web_url_refused ("at://");
  assert_web_url_refused ("at://not a handle");
  assert_web_url_refused ("at://" DID "/no_dots/x");
  assert_web_url_refused ("at://" DID "/app.bsky.feed.post/bad key");
  assert_web_url_refused ("at://" DID "/a.b/c/d");
  assert_web_url_refused ("at://javascript:alert(1)");
  assert_web_url_refused ("at://did:key:z6Mkabc/app.bsky.feed.post/x");
}

static void
test_browser_and_chat_cleanup_before_wolfram (void)
{
  GError *error = NULL;
  gchar *authority = NULL, *collection = NULL, *rkey = NULL;

  /* Query, fragment, percent-encoding and an "@" prefix are removed, not errors. */
  g_assert_true (am_links_parse_at_uri ("at://@alice.test/app.bsky.feed.post/3kabc?ref=x#y",
                                        &authority, &collection, &rkey, &error));
  g_assert_no_error (error);
  g_assert_cmpstr (authority, ==, "alice.test");
  g_assert_cmpstr (collection, ==, "app.bsky.feed.post");
  g_assert_cmpstr (rkey, ==, "3kabc");
  g_clear_pointer (&authority, g_free);
  g_clear_pointer (&collection, g_free);
  g_clear_pointer (&rkey, g_free);

  g_assert_true (am_links_parse_at_uri ("at://alice.test/app.bsky.feed.post/3k%61bc",
                                        &authority, &collection, &rkey, &error));
  g_assert_no_error (error);
  g_assert_cmpstr (rkey, ==, "3kabc");
  g_clear_pointer (&authority, g_free);
  g_clear_pointer (&collection, g_free);
  g_clear_pointer (&rkey, g_free);

  g_assert_true (am_links_parse_at_uri ("at://alice.test/", &authority, &collection, &rkey, &error));
  g_assert_no_error (error);
  g_assert_cmpstr (authority, ==, "alice.test");
  g_assert_null (collection);
  g_assert_null (rkey);
  g_free (authority);
}

static void
test_space_links_parse_but_have_no_web_address (void)
{
  GError *error = NULL;
  AmSpaceUri parts = {0};
  gchar *url;

  g_assert_true (am_links_parse_space_uri ("at:space/" DID "/com.atmoboards.forum/general?ref=x", &parts, &error));
  g_assert_no_error (error);
  g_assert_cmpstr (parts.authority, ==, DID);
  g_assert_cmpstr (parts.type, ==, "com.atmoboards.forum");
  g_assert_cmpstr (parts.skey, ==, "general");
  g_assert_null (parts.author);
  g_assert_null (parts.collection);
  g_assert_null (parts.rkey);
  am_space_uri_clear (&parts);

  g_assert_true (am_links_is_space_uri ("AT:SPACE/" DID "/com.atmoboards.forum/general"));
  g_assert_false (am_links_is_space_uri ("at://" DID "/app.bsky.feed.post/x"));

  url = am_links_web_url ("at:space/" DID "/com.atmoboards.forum/general", AM_LINKS_DEFAULT_WEB_CLIENT, &error);
  g_assert_null (url);
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);

  g_assert_false (am_links_parse_space_uri ("at:space/not-a-did/com.atmoboards.forum/general", &parts, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
  am_space_uri_clear (&parts);
}

static void
test_open_refuses_non_https (void)
{
  GError *error = NULL;

  g_assert_false (am_links_open_url ("file:///etc/passwd", &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/links/post", test_post);
  g_test_add_func ("/links/profile-and-handle", test_profile_and_handle);
  g_test_add_func ("/links/lists-feeds-starter-packs", test_lists_feeds_starter_packs);
  g_test_add_func ("/links/other-records-record-viewer", test_other_records_go_to_record_viewer);
  g_test_add_func ("/links/web-plus-at-and-custom-client", test_web_plus_at_and_custom_client);
  g_test_add_func ("/links/rejects-junk", test_rejects_junk);
  g_test_add_func ("/links/browser-cleanup", test_browser_and_chat_cleanup_before_wolfram);
  g_test_add_func ("/links/space-links", test_space_links_parse_but_have_no_web_address);
  g_test_add_func ("/links/open-refuses-non-https", test_open_refuses_non_https);
  return g_test_run ();
}
