/* Ports the Python oauth tests: loopback IDs, the callback listener, DPoP calls and
 * logout, plus the libwolfram steps sign-in relies on (PKCE, the authorisation
 * server metadata fixture, the loopback client metadata and the DPoP proof).
 * Real libwolfram against a local fake PDS on 127.0.0.1. No browser is
 * opened and no network is used beyond loopback. The live sign-in is run in the
 * VMs (tests/e2e/README.md), as it was for the Python version.
 *
 * argv[1] is the authorisation server metadata fixture (tests/c/fixtures/
 * oauth-authorization-server.json), passed by meson. */
#include <string.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include <wolfram/oauth.h>
#include <wolfram/oauth/state.h>
#include <wolfram/oauth/dpop.h>
#include <wolfram/oauth/pkce.h>
#include <wolfram/oauth/metadata.h>

#include "oauth.h"
#include "keyring.h"
#include "am-fake-server.h"
#include "am-test-util.h"

#define DID "did:plc:abcdefghijklmnopqrstuvwx"
#define ISSUER "https://auth.test"
#define APPVIEW "did:web:appview.test#bsky_appview"

/* Test seam from oauth.c: a session whose server metadata is already parsed. */
AmOAuthSession *am_oauth_session_new_for_test (const AmAtprotoIdentity *ident, AmKeyring *store,
                                               const gchar *appview, const gchar *session_json,
                                               const gchar *client_id, wf_oauth_server_metadata *server);

static AmAtprotoIdentity
make_identity (const gchar *pds)
{
  AmAtprotoIdentity ident = { g_strdup (DID), g_strdup ("alice.test"), g_strdup (pds) };
  return ident;
}

static void
free_identity (AmAtprotoIdentity *ident)
{
  am_atproto_identity_clear (ident);
}

/* ----- loopback ids and the callback listener -------------------------- */

static void
test_loopback_ids (void)
{
  gchar *client_id = NULL, *redirect = NULL;
  GError *error = NULL;
  GUri *uri;
  GHashTable *query;
  GHashTableIter iter;
  gpointer key, value;
  gchar *scope_value = NULL;

  g_assert_true (am_oauth_loopback_ids (43123, &client_id, &redirect, &error));
  g_assert_no_error (error);
  g_assert_cmpstr (redirect, ==, "http://127.0.0.1:43123/callback");

  uri = g_uri_parse (client_id, G_URI_FLAGS_NONE, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (g_uri_get_host (uri), ==, "localhost");
  query = g_uri_parse_params (g_uri_get_query (uri), -1, "&", G_URI_PARAMS_WWW_FORM, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (g_hash_table_lookup (query, "redirect_uri"), ==, redirect);
  g_hash_table_iter_init (&iter, query);
  while (g_hash_table_iter_next (&iter, &key, &value))
    if (g_strcmp0 (key, "scope") == 0)
      scope_value = g_strdup (value);
  g_assert_cmpstr (scope_value, ==, AM_OAUTH_SCOPE);

  g_free (scope_value);
  g_hash_table_unref (query);
  g_uri_unref (uri);
  g_free (client_id);
  g_free (redirect);
}

static void
test_callback_returns_the_redirect_parameters (void)
{
  AmOAuthCallbackServer *server;
  GError *error = NULL;
  gchar *reply, *raw;
  GVariant *params;
  const gchar *value = NULL;

  server = am_oauth_callback_server_new (&error);
  g_assert_no_error (error);
  g_assert_nonnull (server);

  raw = g_strdup_printf ("GET /callback?code=abc&state=xyz&iss=https%%3A%%2F%%2Fpds.test HTTP/1.1\r\n"
                         "Host: 127.0.0.1\r\n\r\n");
  reply = am_fake_raw_exchange (am_oauth_callback_server_port (server), raw, &error);
  g_assert_no_error (error);
  g_assert_nonnull (reply);
  g_assert_true (g_str_has_prefix (reply, "HTTP/1.1 200 OK"));
  g_assert_nonnull (strstr (reply, "You can close this window"));
  g_assert_nonnull (strstr (reply, "Cache-Control: no-store"));

  params = am_oauth_callback_server_wait (server, 5, &error);
  g_assert_no_error (error);
  g_assert_nonnull (params);
  g_assert_true (g_variant_lookup (params, "code", "&s", &value));
  g_assert_cmpstr (value, ==, "abc");
  g_assert_true (g_variant_lookup (params, "state", "&s", &value));
  g_assert_cmpstr (value, ==, "xyz");
  g_assert_true (g_variant_lookup (params, "iss", "&s", &value));
  g_assert_cmpstr (value, ==, "https://pds.test");
  g_assert_cmpuint (g_variant_n_children (params), ==, 3);

  g_variant_unref (params);
  am_oauth_callback_server_free (server);
  g_free (raw);
  g_free (reply);
}

static void
test_other_paths_are_refused (void)
{
  AmOAuthCallbackServer *server = am_oauth_callback_server_new (NULL);
  GError *error = NULL;
  GVariant *params;
  gchar *reply;

  g_assert_nonnull (server);
  reply = am_fake_raw_exchange (am_oauth_callback_server_port (server),
                                "GET /elsewhere HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", &error);
  g_assert_no_error (error);
  g_assert_true (g_str_has_prefix (reply, "HTTP/1.1 404 "));
  params = am_oauth_callback_server_wait (server, 0.1, &error);
  g_assert_no_error (error);
  g_assert_null (params);

  g_free (reply);
  am_oauth_callback_server_free (server);
}

static void
test_no_redirect_times_out_to_none (void)
{
  AmOAuthCallbackServer *server = am_oauth_callback_server_new (NULL);
  GVariant *params = am_oauth_callback_server_wait (server, 0.05, NULL);

  g_assert_null (params);
  am_oauth_callback_server_free (server);
}

/* ----- DPoP calls against a local PDS ---------------------------------- */

/* The decoded JSON of one JWT segment: 0 is the header, 1 the claims. */
static gchar *
jwt_segment (const gchar *jwt, guint index)
{
  gchar **parts = g_strsplit (jwt, ".", -1);
  gchar *b64 = g_strdup (parts[index]);
  gsize len = 0, i;
  guchar *raw;
  gchar *text;

  for (i = 0; b64[i] != '\0'; i++)
    {
      if (b64[i] == '-') b64[i] = '+';
      if (b64[i] == '_') b64[i] = '/';
    }
  while (strlen (b64) % 4 != 0)
    {
      gchar *padded = g_strconcat (b64, "=", NULL);

      g_free (b64);
      b64 = padded;
    }
  raw = g_base64_decode (b64, &len);
  text = g_strndup ((const gchar *) raw, len);
  g_free (raw);
  g_free (b64);
  g_strfreev (parts);
  return text;
}

/* A string member of a JSON object, or NULL when it is absent. */
static gchar *
json_string_member (const gchar *text, const gchar *name)
{
  JsonParser *parser = json_parser_new ();
  gchar *value = NULL;

  if (json_parser_load_from_data (parser, text, -1, NULL))
    {
      JsonObject *object = json_node_get_object (json_parser_get_root (parser));

      if (json_object_has_member (object, name))
        value = g_strdup (json_object_get_string_member_with_default (object, name, ""));
    }
  g_object_unref (parser);
  return value;
}

static gchar *
claim_string (const gchar *jwt, const gchar *name)
{
  gchar *claims = jwt_segment (jwt, 1);
  gchar *value = json_string_member (claims, name);

  g_free (claims);
  return value;
}

static gboolean
claim_present (const gchar *jwt, const gchar *name)
{
  gchar *value = claim_string (jwt, name);
  gboolean present = value != NULL;

  g_free (value);
  return present;
}

/* A stored OAuth session, built by Wolfram as sign-in would. */
static gchar *
make_session_json (void)
{
  wf_oauth_dpop_key *key = NULL;
  wf_oauth_token_response token;
  wf_oauth_session_state state;
  gchar *json = NULL;

  g_assert_cmpint (wf_oauth_dpop_key_generate (&key), ==, WF_OK);
  memset (&token, 0, sizeof token);
  token.access_token = (char *) "tok";
  token.token_type = (char *) "DPoP";
  token.sub = (char *) DID;
  token.scope = (char *) "atproto";
  token.refresh_token = (char *) "ref";
  token.expires_in = 3600;
  token.expires_in_present = 1;
  memset (&state, 0, sizeof state);
  g_assert_cmpint (wf_oauth_session_state_create (ISSUER, ISSUER, key, &token, NULL,
                                                  g_get_real_time () / G_USEC_PER_SEC, &state),
                   ==, WF_OK);
  g_assert_cmpint (wf_oauth_session_state_serialize (&state, &json), ==, WF_OK);
  wf_oauth_session_state_free (&state);
  wf_oauth_dpop_key_free (key);
  return json;
}

/* The authorisation server metadata, set up by hand: the seam skips the https-only parse. */
static wf_oauth_server_metadata *
make_server (const gchar *revocation)
{
  wf_oauth_server_metadata *server = g_new0 (wf_oauth_server_metadata, 1);

  server->issuer = g_strdup (ISSUER);
  server->authorization_endpoint = g_strdup (ISSUER "/authorize");
  server->token_endpoint = g_strdup (ISSUER "/token");
  server->pushed_authorization_request_endpoint = g_strdup (ISSUER "/par");
  server->revocation_endpoint = g_strdup (revocation);
  return server;
}

typedef struct
{
  AmFakeServer *pds;
  AmAtprotoIdentity ident;
  AmKeyring *store;
  AmOAuthSession *session;
  gchar *base;
} OAuthFixture;

static void
fixture_setup (OAuthFixture *f, gconstpointer unused)
{
  gchar *json = make_session_json ();

  (void) unused;
  f->pds = am_fake_server_new (NULL, NULL);
  f->base = am_fake_server_url (f->pds);
  f->ident = make_identity (f->base);
  f->store = am_keyring_new_memory ();
  f->session = am_oauth_session_new_for_test (&f->ident, f->store, APPVIEW, json, "http://localhost",
                                              make_server (NULL));
  g_free (json);
}

static void
fixture_teardown (OAuthFixture *f, gconstpointer unused)
{
  (void) unused;
  am_oauth_session_free (f->session);
  am_keyring_free (f->store);
  free_identity (&f->ident);
  g_free (f->base);
  am_fake_server_free (f->pds);
}

static GVariant *
params_query (void)
{
  return g_variant_new_parsed ("@a{sv} {'a': <'1'>, 'b': <[<true>, <'x'>]>}");
}

static void
test_request_uses_dpop_with_the_token_hash (OAuthFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  GVariant *params = params_query ();
  GVariant *result;
  const AmFakeRequest *req;
  gchar *htu, *expected_htu, *htm, *auth;

  (void) unused;
  am_fake_server_queue (f->pds, 200, NULL, "{\"ok\": true}");
  result = am_oauth_session_call (f->session, "app.test.query", params, NULL, NULL, &error);
  g_assert_no_error (error);
  g_assert_nonnull (result);
  g_assert_cmpuint (am_fake_server_count (f->pds), ==, 1);

  req = am_fake_server_request (f->pds, 0);
  g_assert_cmpstr (req->method, ==, "GET");
  g_assert_cmpstr (req->target, ==, "/xrpc/app.test.query?a=1&b=true&b=x");
  auth = g_strdup (g_hash_table_lookup (req->headers, "authorization"));
  g_assert_cmpstr (auth, ==, "DPoP tok");
  htu = claim_string (g_hash_table_lookup (req->headers, "dpop"), "htu");
  expected_htu = g_strconcat (f->base, "/xrpc/app.test.query", NULL);
  g_assert_cmpstr (htu, ==, expected_htu);
  htm = claim_string (g_hash_table_lookup (req->headers, "dpop"), "htm");
  g_assert_cmpstr (htm, ==, "GET");
  g_assert_true (claim_present (g_hash_table_lookup (req->headers, "dpop"), "ath"));
  g_assert_null (g_hash_table_lookup (req->headers, "atproto-proxy"));

  g_free (auth);
  g_free (htu);
  g_free (expected_htu);
  g_free (htm);
  g_variant_unref (result);
  g_variant_unref (params);
}

/* Python test_dpop_nonce_is_reported_on_errors: a nonce sent on an error reply is kept, and
 * the next proof carries it. */
static void
test_nonce_on_an_error_reply_is_kept (OAuthFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  GVariant *ok;
  gchar *nonce;

  (void) unused;
  /* A 403 is not retried (libwolfram retries a 401 that carries a nonce), so the error
   * reaches the caller, and the nonce it carried must still be used afterwards. */
  am_fake_server_queue (f->pds, 403, "DPoP-Nonce: n-err\r\n", "{\"error\": \"SomeError\"}");
  am_fake_server_queue (f->pds, 200, NULL, "{}");

  g_assert_null (am_oauth_session_call (f->session, "app.test.query", NULL, NULL, NULL, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_XRPC);
  g_assert_nonnull (strstr (error->message, "403"));
  g_clear_error (&error);

  ok = am_oauth_session_call (f->session, "app.test.query", NULL, NULL, NULL, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (am_fake_server_count (f->pds), ==, 2);
  nonce = claim_string (g_hash_table_lookup (am_fake_server_request (f->pds, 0)->headers, "dpop"), "nonce");
  g_assert_null (nonce);
  g_free (nonce);
  nonce = claim_string (g_hash_table_lookup (am_fake_server_request (f->pds, 1)->headers, "dpop"), "nonce");
  g_assert_cmpstr (nonce, ==, "n-err");
  g_free (nonce);
  g_variant_unref (ok);
}

static void
test_the_nonce_is_retried_and_then_kept (OAuthFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  GVariant *a, *b;
  gchar *first_nonce, *retry_nonce, *later_nonce;

  (void) unused;
  am_fake_server_queue (f->pds, 401, "DPoP-Nonce: n-1\r\n", "{\"error\": \"use_dpop_nonce\"}");
  am_fake_server_queue (f->pds, 200, "DPoP-Nonce: n-1\r\n", "{}");
  am_fake_server_queue (f->pds, 200, NULL, "{}");

  a = am_oauth_session_call (f->session, "app.test.query", NULL, NULL, NULL, &error);
  g_assert_no_error (error);
  b = am_oauth_session_call (f->session, "app.test.query", NULL, NULL, NULL, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (am_fake_server_count (f->pds), ==, 3);

  first_nonce = claim_string (g_hash_table_lookup (am_fake_server_request (f->pds, 0)->headers, "dpop"), "nonce");
  retry_nonce = claim_string (g_hash_table_lookup (am_fake_server_request (f->pds, 1)->headers, "dpop"), "nonce");
  later_nonce = claim_string (g_hash_table_lookup (am_fake_server_request (f->pds, 2)->headers, "dpop"), "nonce");
  g_assert_null (first_nonce);
  g_assert_cmpstr (retry_nonce, ==, "n-1");
  g_assert_cmpstr (later_nonce, ==, "n-1");

  g_free (first_nonce);
  g_free (retry_nonce);
  g_free (later_nonce);
  g_variant_unref (a);
  g_variant_unref (b);
}

static void
test_appview_calls_are_proxied_and_others_are_not (OAuthFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmCallOptions opts = { .appview = TRUE };
  GVariant *r1, *r2;

  (void) unused;
  r1 = am_oauth_session_call (f->session, "app.test.query", NULL, NULL, &opts, &error);
  g_assert_no_error (error);
  r2 = am_oauth_session_call (f->session, "app.test.query", NULL, NULL, NULL, &error);
  g_assert_no_error (error);

  g_assert_cmpstr (g_hash_table_lookup (am_fake_server_request (f->pds, 0)->headers, "atproto-proxy"),
                   ==, APPVIEW);
  g_assert_null (g_hash_table_lookup (am_fake_server_request (f->pds, 1)->headers, "atproto-proxy"));
  g_variant_unref (r1);
  g_variant_unref (r2);
}

static void
test_procedures_and_uploads_are_posted (OAuthFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  GVariant *body = g_variant_new_parsed ("@a{sv} {'a': <1>}");
  AmCallOptions upload = { .content_type = "image/png", .data = g_bytes_new ("\x00\x01", 2) };
  GVariant *r1, *r2;
  const AmFakeRequest *create, *blob;

  (void) unused;
  r1 = am_oauth_session_call (f->session, "app.test.create", NULL, body, NULL, &error);
  g_assert_no_error (error);
  r2 = am_oauth_session_call (f->session, "com.atproto.repo.uploadBlob", NULL, NULL, &upload, &error);
  g_assert_no_error (error);

  create = am_fake_server_request (f->pds, 0);
  g_assert_cmpstr (create->method, ==, "POST");
  g_assert_nonnull (strstr (create->body, "\"a\""));
  g_assert_nonnull (strstr (create->body, "1"));
  blob = am_fake_server_request (f->pds, 1);
  g_assert_cmpuint (blob->body_len, ==, 2);
  g_assert_cmpmem (blob->body, blob->body_len, "\x00\x01", 2);
  g_assert_cmpstr (g_hash_table_lookup (blob->headers, "content-type"), ==, "image/png");
  g_assert_cmpstr (g_hash_table_lookup (blob->headers, "authorization"), ==, "DPoP tok");

  g_variant_unref (r1);
  g_variant_unref (r2);
  g_variant_unref (body);
  g_bytes_unref (upload.data);
}

static void
test_errors_keep_their_class (OAuthFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  GVariant *result;

  (void) unused;
  am_fake_server_queue (f->pds, 400, NULL, "{\"error\": \"InvalidRequest\"}");
  result = am_oauth_session_call (f->session, "app.test.query", NULL, NULL, NULL, &error);
  g_assert_null (result);
  g_assert_error (error, AM_ERROR, AM_ERROR_XRPC);
  g_assert_nonnull (strstr (error->message, "InvalidRequest"));
  g_clear_error (&error);

  am_fake_server_queue (f->pds, 503, NULL, "{}");
  result = am_oauth_session_call (f->session, "app.test.query", NULL, NULL, NULL, &error);
  g_assert_null (result);
  g_assert_error (error, AM_ERROR, AM_ERROR_NETWORK);
  g_clear_error (&error);
}

/* ----- libwolfram steps sign-in relies on (Python: WolframBindingTests) --- */

/* Python test_pkce_pair_has_the_right_lengths. There is no app-level caller:
 * libwolfram makes the pair inside wf_oauth_authorization_begin. */
static void
test_pkce_pair_has_the_right_lengths (void)
{
  wf_oauth_pkce pkce;

  g_assert_cmpint (wf_oauth_pkce_generate (&pkce), ==, WF_OK);
  g_assert_cmpuint (strlen (pkce.verifier), >=, 43);
  g_assert_cmpuint (strlen (pkce.verifier), <=, WF_OAUTH_PKCE_VERIFIER_MAX);
  g_assert_cmpuint (strlen (pkce.challenge), ==, WF_OAUTH_PKCE_CHALLENGE_LEN);
  g_assert_cmpstr (pkce.verifier, !=, pkce.challenge);
}

/* RFC 7636 appendix B: the S256 challenge of the example verifier. */
static void
test_pkce_challenge_matches_rfc7636 (void)
{
  wf_oauth_pkce pkce;

  g_assert_cmpint (wf_oauth_pkce_from_verifier ("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk", &pkce), ==, WF_OK);
  g_assert_cmpstr (pkce.challenge, ==, "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
}

/* Python test_dpop_proof_carries_method_uri_and_access_token_hash, with the header
 * type and a fixed issued-at, which the Python test also checks. */
static void
test_dpop_proof_carries_method_uri_and_access_token_hash (void)
{
  wf_oauth_dpop_key *key = NULL;
  wf_oauth_dpop_proof_options opts;
  char *jwt = NULL;
  gchar **segments;
  gchar *header, *claims, *typ, *htm, *htu;
  JsonParser *parser;
  JsonObject *object;

  g_assert_cmpint (wf_oauth_dpop_key_generate (&key), ==, WF_OK);
  memset (&opts, 0, sizeof opts);
  opts.http_method = "GET";
  opts.http_uri = "https://pds.test/xrpc/x";
  opts.access_token = "tok";
  opts.issued_at = 1700000000;
  g_assert_cmpint (wf_oauth_dpop_proof_create (key, &opts, &jwt), ==, WF_OK);
  segments = g_strsplit (jwt, ".", -1);
  g_assert_cmpuint (g_strv_length (segments), ==, 3);
  g_strfreev (segments);

  header = jwt_segment (jwt, 0);
  typ = json_string_member (header, "typ");
  g_assert_cmpstr (typ, ==, "dpop+jwt");

  claims = jwt_segment (jwt, 1);
  htm = json_string_member (claims, "htm");
  htu = json_string_member (claims, "htu");
  g_assert_cmpstr (htm, ==, "GET");
  g_assert_cmpstr (htu, ==, "https://pds.test/xrpc/x");
  parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, claims, -1, NULL));
  object = json_node_get_object (json_parser_get_root (parser));
  g_assert_cmpint (json_object_get_int_member (object, "iat"), ==, 1700000000);
  g_assert_true (json_object_has_member (object, "ath"));

  g_object_unref (parser);
  g_free (typ);
  g_free (htm);
  g_free (htu);
  g_free (header);
  g_free (claims);
  wf_oauth_string_free (jwt);
  wf_oauth_dpop_key_free (key);
}

/* Python test_server_metadata_parses_and_rejects_the_wrong_issuer, on the shared
 * fixture file. make_server above skips the parse, so this is the only test that
 * runs wf_oauth_server_metadata_parse on the document sign-in receives. */
static void
test_server_metadata_fixture_parses_and_refuses_the_wrong_issuer (gconstpointer data)
{
  const gchar *path = data;
  gchar *doc = NULL;
  gsize len = 0;
  GError *error = NULL;
  wf_oauth_server_metadata server;

  g_assert_nonnull (path);
  g_assert_true (g_file_get_contents (path, &doc, &len, &error));
  g_assert_no_error (error);

  memset (&server, 0, sizeof server);
  g_assert_cmpint (wf_oauth_server_metadata_parse (doc, len, "https://pds1.atmosbox.test", &server), ==, WF_OK);
  g_assert_cmpstr (server.issuer, ==, "https://pds1.atmosbox.test");
  g_assert_cmpstr (server.token_endpoint, ==, "https://pds1.atmosbox.test/oauth/token");
  g_assert_cmpstr (server.pushed_authorization_request_endpoint, ==, "https://pds1.atmosbox.test/oauth/par");
  g_assert_cmpstr (server.authorization_endpoint, ==, "https://pds1.atmosbox.test/oauth/authorize");
  wf_oauth_server_metadata_free (&server);

  memset (&server, 0, sizeof server);
  g_assert_cmpint (wf_oauth_server_metadata_parse (doc, len, "https://elsewhere.test", &server), !=, WF_OK);
  wf_oauth_server_metadata_free (&server);

  g_free (doc);
}

/* Python test_loopback_client_metadata_matches_its_client_id. The app's builder,
 * client_metadata_json in oauth.c, is static, so this checks that libwolfram accepts
 * the document shape oauth.c sends for the ids am_oauth_loopback_ids returns, and
 * refuses it under another client_id. */
static void
test_loopback_client_metadata_matches_its_client_id (void)
{
  gchar *client_id = NULL, *redirect = NULL, *doc;
  GError *error = NULL;
  wf_oauth_client_metadata client;

  g_assert_true (am_oauth_loopback_ids (43123, &client_id, &redirect, &error));
  g_assert_no_error (error);
  doc = g_strdup_printf ("{\"client_id\":\"%s\",\"application_type\":\"native\","
                         "\"dpop_bound_access_tokens\":true,"
                         "\"grant_types\":[\"authorization_code\",\"refresh_token\"],"
                         "\"response_types\":[\"code\"],\"redirect_uris\":[\"%s\"],"
                         "\"scope\":\"%s\",\"token_endpoint_auth_method\":\"none\"}",
                         client_id, redirect, AM_OAUTH_SCOPE);

  memset (&client, 0, sizeof client);
  g_assert_cmpint (wf_oauth_client_metadata_parse (doc, strlen (doc), client_id, &client), ==, WF_OK);
  g_assert_cmpstr (client.client_id, ==, client_id);
  g_assert_cmpuint (client.redirect_uris.count, ==, 1);
  g_assert_cmpstr (client.redirect_uris.items[0], ==, redirect);
  g_assert_cmpstr (client.token_endpoint_auth_method, ==, "none");
  wf_oauth_client_metadata_free (&client);

  memset (&client, 0, sizeof client);
  g_assert_cmpint (wf_oauth_client_metadata_parse (doc, strlen (doc), "http://localhost?other", &client), !=, WF_OK);
  wf_oauth_client_metadata_free (&client);

  g_free (doc);
  g_free (client_id);
  g_free (redirect);
}

/* ----- logout ----------------------------------------------------------- */

static guint16
unused_loopback_port (void)
{
  GSocket *socket = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
                                  G_SOCKET_PROTOCOL_TCP, NULL);
  GInetAddress *loopback = g_inet_address_new_loopback (G_SOCKET_FAMILY_IPV4);
  GSocketAddress *address = g_inet_socket_address_new (loopback, 0);
  GSocketAddress *bound = NULL;
  guint16 port;

  g_socket_bind (socket, address, TRUE, NULL);
  bound = g_socket_get_local_address (socket, NULL);
  port = g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (bound));
  g_object_unref (bound);
  g_object_unref (address);
  g_object_unref (loopback);
  g_socket_close (socket, NULL);
  g_object_unref (socket);
  return port;
}

static void
test_a_failed_revocation_still_clears_the_local_session (void)
{
  AmKeyring *store = am_keyring_new_memory ();
  AmAtprotoIdentity ident = make_identity ("http://127.0.0.1:1");
  gchar *json = make_session_json ();
  gchar *revoke_url = g_strdup_printf ("http://127.0.0.1:%u/revoke", unused_loopback_port ());
  AmOAuthSession *session = am_oauth_session_new_for_test (&ident, store, APPVIEW, json, "http://localhost",
                                                           make_server (revoke_url));
  GVariantBuilder builder;
  GVariant *secret, *material;
  GError *error = NULL;

  /* Stored like sign-in stores it, then signed out while revocation is unreachable. */
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", "session", g_variant_new_string (json));
  g_variant_builder_add (&builder, "{sv}", "server", g_variant_new_string ("{}"));
  g_variant_builder_add (&builder, "{sv}", "client_id", g_variant_new_string ("http://localhost"));
  material = g_variant_builder_end (&builder);
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", AM_OAUTH_SECRET_KEY, material);
  secret = g_variant_ref_sink (g_variant_builder_end (&builder));
  g_assert_true (am_keyring_save (store, DID, secret, &error));
  g_assert_no_error (error);
  g_variant_unref (secret); /* the store keeps its own reference */

  g_assert_true (am_oauth_session_logout (session, &error));
  g_assert_no_error (error);
  g_assert_null (am_keyring_load (store, DID, &error));
  g_assert_no_error (error);

  am_oauth_session_free (session);
  am_keyring_free (store);
  am_atproto_identity_clear (&ident);
  g_free (revoke_url);
  g_free (json);
}

int
main (int argc, char **argv)
{
  const gchar *fixture_path;

  /* The tests talk to loopback only: no system proxy, no dconf session. */
  g_setenv ("GIO_USE_PROXY_RESOLVER", "dummy", TRUE);
  g_setenv ("GSETTINGS_BACKEND", "memory", TRUE);
  /* The metadata fixture is the first argument (meson passes it). */
  fixture_path = argc > 1 ? argv[1] : NULL;
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/oauth/pkce/lengths", test_pkce_pair_has_the_right_lengths);
  g_test_add_func ("/oauth/pkce/rfc7636-challenge", test_pkce_challenge_matches_rfc7636);
  g_test_add_func ("/oauth/dpop/proof-type-iat-and-claims", test_dpop_proof_carries_method_uri_and_access_token_hash);
  g_test_add_data_func ("/oauth/metadata/server-fixture-and-wrong-issuer", fixture_path,
                        test_server_metadata_fixture_parses_and_refuses_the_wrong_issuer);
  g_test_add_func ("/oauth/metadata/loopback-client-matches-client-id",
                   test_loopback_client_metadata_matches_its_client_id);
  g_test_add_func ("/oauth/loopback-ids", test_loopback_ids);
  g_test_add_func ("/oauth/callback/redirect-parameters", test_callback_returns_the_redirect_parameters);
  g_test_add_func ("/oauth/callback/other-paths-refused", test_other_paths_are_refused);
  g_test_add_func ("/oauth/callback/no-redirect-times-out", test_no_redirect_times_out_to_none);
  g_test_add ("/oauth/call/dpop-token-hash", OAuthFixture, NULL, fixture_setup,
              test_request_uses_dpop_with_the_token_hash, fixture_teardown);
  g_test_add ("/oauth/call/nonce-retried-and-kept", OAuthFixture, NULL, fixture_setup,
              test_the_nonce_is_retried_and_then_kept, fixture_teardown);
  g_test_add ("/oauth/call/nonce-on-error-is-kept", OAuthFixture, NULL, fixture_setup,
              test_nonce_on_an_error_reply_is_kept, fixture_teardown);
  g_test_add ("/oauth/call/appview-proxy", OAuthFixture, NULL, fixture_setup,
              test_appview_calls_are_proxied_and_others_are_not, fixture_teardown);
  g_test_add ("/oauth/call/procedures-and-uploads", OAuthFixture, NULL, fixture_setup,
              test_procedures_and_uploads_are_posted, fixture_teardown);
  g_test_add ("/oauth/call/errors-keep-their-class", OAuthFixture, NULL, fixture_setup,
              test_errors_keep_their_class, fixture_teardown);
  g_test_add_func ("/oauth/logout/failed-revocation-clears-session",
                   test_a_failed_revocation_still_clears_the_local_session);
  return g_test_run ();
}
