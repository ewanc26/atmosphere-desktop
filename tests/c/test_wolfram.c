/* Tests for src/wolfram.c and the libwolfram behaviour the C code relies on, ported from
 * the Python IdentifierSyntax and WolframAbsence cases in the Python wolfram tests. The
 * Python ctypes binding (WolframBinding: PKCE, DPoP, server and client metadata) is
 * covered by tests/c/test_oauth.c, which calls libwolfram directly. */
#include <glib.h>
#include <string.h>
#include <wolfram/syntax.h>
#include <wolfram/spaces/uri.h>
#include "wolfram.h"

static void
test_stubs (void)
{
  g_assert_false (am_wolfram_available ());
  g_assert_null (am_wolfram_unavailable_reason ());
}

/* The C code accepts did:plc (wf_syntax_did_plc_is_valid) and did:web (wf_syntax_did_is_valid)
 * and refuses every other method (atproto.c did_supported, links.c). */
static gboolean
did_supported (const gchar *did)
{
  if (g_str_has_prefix (did, "did:plc:"))
    return wf_syntax_did_plc_is_valid (did) != 0;
  if (g_str_has_prefix (did, "did:web:"))
    return wf_syntax_did_is_valid (did) != 0;
  return FALSE;
}

static void
test_did_syntax (void)
{
  g_assert_true (did_supported ("did:plc:abcdefghijklmnopqrstuvwx"));
  g_assert_true (did_supported ("did:web:example.com"));
  g_assert_false (did_supported ("did:key:z6Mkabc"));
  g_assert_false (did_supported ("did:ion:abc"));
  g_assert_false (did_supported ("did:plc:short"));
  g_assert_false (did_supported ("did:plc:ABCDEFGHIJKLMNOPQRSTUVWX"));
  g_assert_false (did_supported ("did:plc:abcdefghijklmnopqrstuvw1"));
  g_assert_false (did_supported ("did:web:a b"));
  g_assert_false (did_supported ("did:web:"));
}

static void
test_handle_syntax (void)
{
  g_assert_cmpint (wf_syntax_handle_is_valid ("alice.test"), !=, 0);
  g_assert_cmpint (wf_syntax_handle_is_valid ("Alice.test"), !=, 0);
  g_assert_cmpint (wf_syntax_handle_is_valid ("bob.example.com"), !=, 0);
  g_assert_cmpint (wf_syntax_handle_is_valid ("xn--nxasmq6b.com"), !=, 0);
  g_assert_cmpint (wf_syntax_handle_is_valid ("localhost"), ==, 0);
  g_assert_cmpint (wf_syntax_handle_is_valid ("-x.test"), ==, 0);
  g_assert_cmpint (wf_syntax_handle_is_valid ("user.test."), ==, 0);
  g_assert_cmpint (wf_syntax_handle_is_valid ("a_b.test"), ==, 0);
}

static void
test_nsid_and_record_key_syntax (void)
{
  g_assert_cmpint (wf_syntax_nsid_is_valid ("app.bsky.feed.post"), !=, 0);
  g_assert_cmpint (wf_syntax_nsid_is_valid ("a.b"), ==, 0);
  g_assert_cmpint (wf_syntax_nsid_is_valid ("app..x"), ==, 0);
  g_assert_cmpint (wf_syntax_record_key_is_valid ("3kabc"), !=, 0);
  g_assert_cmpint (wf_syntax_record_key_is_valid ("a:b~c"), !=, 0);
  g_assert_cmpint (wf_syntax_record_key_is_valid ("."), ==, 0);
  g_assert_cmpint (wf_syntax_record_key_is_valid (".."), ==, 0);
  g_assert_cmpint (wf_syntax_record_key_is_valid ("a/b"), ==, 0);
}

static void
test_aturi_parts (void)
{
  wf_syntax_aturi parsed;

  g_assert_cmpint (wf_syntax_aturi_parse ("at://alice.test", &parsed), !=, 0);
  g_assert_cmpstr (parsed.authority, ==, "alice.test");
  g_assert_null (parsed.collection);
  g_assert_null (parsed.record_key);
  wf_syntax_aturi_free (&parsed);

  g_assert_cmpint (wf_syntax_aturi_parse ("at://did:plc:abcdefghijklmnopqrstuvwx/app.bsky.feed.post/3kabc", &parsed), !=, 0);
  g_assert_cmpstr (parsed.authority, ==, "did:plc:abcdefghijklmnopqrstuvwx");
  g_assert_cmpstr (parsed.collection, ==, "app.bsky.feed.post");
  g_assert_cmpstr (parsed.record_key, ==, "3kabc");
  wf_syntax_aturi_free (&parsed);
}

static void
test_aturi_refuses_malformed (void)
{
  static const gchar *const bad[] = {
    "at://", "https://alice.test", "at://alice.test/a.b/c", "at://alice.test/app.bsky.feed.post/.",
    "at://alice.test/app.bsky.feed.post/a/b", "at://alice.test/app.bsky.feed.post?x=1",
    "at://alice.test/app.bsky.feed.post/a\xc3\xa9",
  };
  wf_syntax_aturi parsed;

  for (gsize i = 0; i < G_N_ELEMENTS (bad); i++)
    g_assert_cmpint (wf_syntax_aturi_parse (bad[i], &parsed), ==, 0);
}

/* Python test_space_uri_parts_reference_and_record and test_space_uri_parts_refuses_public_and_malformed,
 * against libwolfram directly. The app strips a query and a fragment before it parses (links.c), so
 * the raw refusals are pinned here rather than through the app. */
static void
test_space_uri_parts (void)
{
  static const gchar space[] = "did:plc:abcdefghijklmnopqrstuvwx";
  wf_space_uri parsed;
  gchar *reference, *record;

  reference = g_strconcat ("at:space/", space, "/com.atmoboards.forum/general", NULL);
  g_assert_cmpint (wf_space_uri_parse (reference, &parsed), ==, WF_OK);
  g_assert_cmpstr (parsed.authority, ==, space);
  g_assert_cmpstr (parsed.type, ==, "com.atmoboards.forum");
  g_assert_cmpstr (parsed.skey, ==, "general");
  g_assert_null (parsed.author);
  g_assert_null (parsed.collection);
  g_assert_null (parsed.rkey);
  wf_space_uri_free (&parsed);

  record = g_strconcat (reference, "/", space, "/com.atmoboards.thread/3mwcj3b6uak2f", NULL);
  g_assert_cmpint (wf_space_uri_parse (record, &parsed), ==, WF_OK);
  g_assert_cmpstr (parsed.author, ==, space);
  g_assert_cmpstr (parsed.collection, ==, "com.atmoboards.thread");
  g_assert_cmpstr (parsed.rkey, ==, "3mwcj3b6uak2f");
  wf_space_uri_free (&parsed);

  g_free (record);
  g_free (reference);
}

static void
test_space_uri_refuses_public_and_malformed (void)
{
  static const gchar *const bad[] = {
    "at://alice.test/app.bsky.feed.post/3kabc",
    "at:space/did:plc:abcdefghijklmnopqrstuvwx/com.atmoboards.forum",
    "at:space/did:plc:abcdefghijklmnopqrstuvwx/com.atmoboards.forum/.",
    "at:space/did:plc:abcdefghijklmnopqrstuvwx/com.atmoboards.forum/general?x=1",
    "at:space/did:plc:abcdefghijklmnopqrstuvwx/com.atmoboards.forum/general#f",
    "at:space/did:plc:abcdefghijklmnopqrstuvwx/a.b/general",
    "at:space/",
  };
  wf_space_uri parsed;
  guint i;

  for (i = 0; i < G_N_ELEMENTS (bad); i++)
    {
      memset (&parsed, 0, sizeof parsed);
      g_assert_cmpint (wf_space_uri_parse (bad[i], &parsed), !=, WF_OK);
      wf_space_uri_free (&parsed);
    }
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/wolfram/stubs", test_stubs);
  g_test_add_func ("/wolfram/identifiers/did", test_did_syntax);
  g_test_add_func ("/wolfram/identifiers/handle", test_handle_syntax);
  g_test_add_func ("/wolfram/identifiers/nsid-and-record-key", test_nsid_and_record_key_syntax);
  g_test_add_func ("/wolfram/identifiers/aturi-parts", test_aturi_parts);
  g_test_add_func ("/wolfram/identifiers/aturi-refuses-malformed", test_aturi_refuses_malformed);
  g_test_add_func ("/wolfram/identifiers/space-uri-parts", test_space_uri_parts);
  g_test_add_func ("/wolfram/identifiers/space-uri-refuses-public-and-malformed", test_space_uri_refuses_public_and_malformed);
  return g_test_run ();
}
