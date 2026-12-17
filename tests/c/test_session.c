/* Ports the Session tests of the Python desktop tests and the session dispatch
 * tests of the Python oauth tests. Real libwolfram sessions against a local fake PDS
 * on 127.0.0.1. Never a real PDS or account. The main-password explanation
 * (AuthFactorTokenRequired) is not ported: libwolfram does not return the error
 * code of a 401 from wf_session_login. */
#include <string.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "session.h"
#include "keyring.h"
#include "am-fake-server.h"
#include "am-test-util.h"

#define DID "did:plc:abcdefghijklmnopqrstuvwx"
#define OTHER_DID "did:plc:otherotherotherother2222"
#define PASSWORD "app-pass"

typedef struct
{
  gchar *did_reply;     /* the DID createSession returns */
  guint tokens;         /* the token counter: refreshN, and the access token's signature */
  gboolean expire_access;
  guint records;
  guint refresh_status;  /* when set, refreshSession fails with this status and refresh_error */
  const gchar *refresh_error;
  guint login_status;    /* when set, createSession fails with this status and login_error */
  const gchar *login_error;
  AmKeyring *rotate_store; /* when set, a refused refresh saves the newest tokens here, as another process would */
} FakePds;

/* base64url without padding, as JWTs use it. */
static gchar *
b64url (const gchar *text)
{
  gchar *b64 = g_base64_encode ((const guchar *) text, strlen (text));
  gchar *out = g_strdup (b64);
  gchar *p;

  g_free (b64);
  for (p = out; *p != '\0'; p++)
    {
      if (*p == '+') *p = '-';
      if (*p == '/') *p = '_';
    }
  g_strdelimit (out, "=", '\0');
  return out;
}

/* A JWT with an exp claim: the claims are real, the signature is a fake. */
static gchar *
make_jwt (gint64 exp, guint n)
{
  gchar *claims = g_strdup_printf ("{\"exp\":%" G_GINT64_FORMAT "}", exp);
  gchar *payload = b64url (claims);
  gchar *jwt = g_strdup_printf ("eyJhbGciOiJIUzI1NiJ9.%s.sig%u", payload, n);

  g_free (claims);
  g_free (payload);
  return jwt;
}

static gint64
in_an_hour (void)
{
  return g_get_real_time () / G_USEC_PER_SEC + 3600;
}

static void
reply_tokens (FakePds *fake, AmFakeReply *reply)
{
  gchar *access = make_jwt (in_an_hour (), fake->tokens);
  gchar *refresh = g_strdup_printf ("refresh%u", fake->tokens);

  reply->status = 200;
  reply->body = g_strdup_printf ("{\"did\":\"%s\",\"handle\":\"alice.test\","
                                 "\"accessJwt\":\"%s\",\"refreshJwt\":\"%s\"}",
                                 fake->did_reply, access, refresh);
  g_free (access);
  g_free (refresh);
}

static void
handle_pds (const AmFakeRequest *request, AmFakeReply *reply, gpointer user_data)
{
  FakePds *fake = user_data;
  const gchar *auth = g_hash_table_lookup (request->headers, "authorization");
  gchar *expected_refresh = g_strdup_printf ("Bearer refresh%u", fake->tokens);

  if (g_str_has_prefix (request->target, "/xrpc/com.atproto.server.createSession"))
    {
      JsonParser *parser = json_parser_new ();
      gboolean ok = json_parser_load_from_data (parser, request->body, (gssize) request->body_len, NULL);
      const gchar *password = ok ? json_object_get_string_member_with_default (
                                     json_node_get_object (json_parser_get_root (parser)), "password", "")
                                 : "";

      if (fake->login_status != 0)
        {
          reply->status = fake->login_status;
          reply->body = g_strdup_printf ("{\"error\":\"%s\"}", fake->login_error);
        }
      else if (strcmp (password, PASSWORD) != 0)
        {
          reply->status = 401;
          reply->body = g_strdup ("{\"error\":\"AuthenticationRequired\"}");
        }
      else
        {
          fake->tokens++;
          reply_tokens (fake, reply);
        }
      g_object_unref (parser);
    }
  else if (g_str_has_prefix (request->target, "/xrpc/com.atproto.server.refreshSession"))
    {
      if (fake->refresh_status != 0)
        {
          reply->status = fake->refresh_status;
          reply->body = g_strdup_printf ("{\"error\":\"%s\"}", fake->refresh_error);
        }
      else if (auth == NULL || strcmp (auth, expected_refresh) != 0)
        {
          reply->status = 400;
          reply->body = g_strdup ("{\"error\":\"ExpiredToken\"}");
          if (fake->rotate_store != NULL)
            {
              /* The other process rotated the tokens while this request was in
               * flight: its newer pair is in the keyring now. */
              GVariantBuilder builder;
              GVariant *secret;
              gchar *access = g_strdup_printf ("access%u", fake->tokens);
              gchar *refresh = g_strdup_printf ("refresh%u", fake->tokens);

              g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
              g_variant_builder_add (&builder, "{sv}", "password", g_variant_new_string (PASSWORD));
              g_variant_builder_add (&builder, "{sv}", "accessJwt", g_variant_new_string (access));
              g_variant_builder_add (&builder, "{sv}", "refreshJwt", g_variant_new_string (refresh));
              secret = g_variant_ref_sink (g_variant_builder_end (&builder));
              g_assert_true (am_keyring_save (fake->rotate_store, DID, secret, NULL));
              g_variant_unref (secret);
              g_free (access);
              g_free (refresh);
              fake->rotate_store = NULL;
            }
        }
      else
        {
          fake->tokens++;
          reply_tokens (fake, reply);
        }
    }
  else if (g_str_has_prefix (request->target, "/xrpc/com.atproto.server.deleteSession"))
    {
      reply->status = 200;
      reply->body = g_strdup ("{}");
    }
  else if (g_str_has_prefix (request->target, "/xrpc/com.atproto.repo.createRecord"))
    {
      if (fake->expire_access)
        {
          fake->expire_access = FALSE;
          reply->status = 400;
          reply->body = g_strdup ("{\"error\":\"ExpiredToken\"}");
        }
      else
        {
          fake->records++;
          reply->status = 200;
          reply->body = g_strdup_printf ("{\"uri\":\"at://%s/app.bsky.feed.post/3kpost\",\"cid\":\"bafy\"}",
                                         fake->did_reply);
        }
    }
  else if (g_str_has_prefix (request->target, "/xrpc/app.bsky.notification.listNotifications"))
    {
      /* Real replies carry null and empty arrays, so the reply shaping must take them. */
      reply->status = 200;
      reply->body = g_strdup ("{\"notifications\":[],\"cursor\":null,\"extra\":{\"tags\":[]}}");
    }
  else if (g_str_has_prefix (request->target, "/xrpc/com.example.echo"))
    {
      /* A procedure with a JSON body; the reply is not read. */
      reply->status = 200;
      reply->body = g_strdup ("{}");
    }
  else
    {
      reply->status = 400;
      reply->body = g_strdup ("{\"error\":\"MethodNotImplemented\"}");
    }
  g_free (expected_refresh);
}

typedef struct
{
  FakePds fake;
  AmFakeServer *server;
  AmAtprotoIdentity ident;
  AmKeyring *store;
} SessionFixture;

static void
fixture_setup (SessionFixture *f, gconstpointer unused)
{
  gchar *base;

  (void) unused;
  f->fake.did_reply = g_strdup (DID);
  f->server = am_fake_server_new (handle_pds, &f->fake);
  base = am_fake_server_url (f->server);
  f->ident.did = g_strdup (DID);
  f->ident.handle = g_strdup ("alice.test");
  f->ident.pds = base;
  f->store = am_keyring_new_memory ();
}

static void
fixture_teardown (SessionFixture *f, gconstpointer unused)
{
  (void) unused;
  am_keyring_free (f->store);
  g_free (f->ident.did);
  g_free (f->ident.handle);
  g_free (f->ident.pds);
  g_free (f->fake.did_reply);
  am_fake_server_free (f->server);
}

static guint
count_calls (AmFakeServer *server, const gchar *nsid)
{
  guint i, count = 0;
  gchar *prefix = g_strconcat ("/xrpc/", nsid, NULL);

  for (i = 0; i < am_fake_server_count (server); i++)
    if (g_str_has_prefix (am_fake_server_request (server, i)->target, prefix))
      count++;
  g_free (prefix);
  return count;
}

/* A string field of the stored secret for DID (a copy, or NULL). */
static gchar *
stored_string (AmKeyring *store, const gchar *key)
{
  GError *error = NULL;
  GVariant *secret = am_keyring_load (store, DID, &error);
  const gchar *value = NULL;
  gchar *copy = NULL;

  g_assert_no_error (error);
  if (secret != NULL && g_variant_lookup (secret, key, "&s", &value))
    copy = g_strdup (value);
  g_clear_pointer (&secret, g_variant_unref);
  return copy;
}

static void
test_login_stores_password_and_tokens (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;
  GVariant *saved;
  const gchar *value = NULL;

  (void) unused;
  session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  g_assert_nonnull (session);
  g_assert_false (am_session_is_oauth (session));

  saved = am_keyring_load (f->store, DID, &error);
  g_assert_no_error (error);
  g_assert_true (g_variant_lookup (saved, "password", "&s", &value));
  g_assert_cmpstr (value, ==, PASSWORD);
  g_assert_true (g_variant_lookup (saved, "accessJwt", "&s", &value));
  g_assert_true (g_variant_lookup (saved, "refreshJwt", "&s", &value));
  g_assert_cmpstr (value, ==, "refresh1");
  g_variant_unref (saved);
  am_session_free (session);
}

static void
test_wrong_password_refused (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;

  (void) unused;
  session = am_session_login (&f->ident, f->store, "nope", NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_null (session);
  g_assert_error (error, AM_ERROR, AM_ERROR_AUTH);
  g_clear_error (&error);
}

static void
test_session_for_wrong_account_refused (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;

  (void) unused;
  g_free (f->fake.did_reply);
  f->fake.did_reply = g_strdup (OTHER_DID);
  session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_null (session);
  g_assert_error (error, AM_ERROR, AM_ERROR_AUTH);
  g_assert_nonnull (strstr (error->message, "not " DID));
  g_clear_error (&error);
}

static void
test_expired_token_is_refreshed_once (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;
  GVariant *body, *result;
  gchar *record, *refresh;

  (void) unused;
  session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  f->fake.expire_access = TRUE;

  record = g_strdup_printf ("{'repo': <'%s'>, 'collection': <'x.y'>, 'record': <@a{sv} {}>}", DID);
  body = g_variant_parse (G_VARIANT_TYPE ("a{sv}"), record, NULL, NULL, &error);
  g_assert_no_error (error);
  result = am_session_call (session, "com.atproto.repo.createRecord", NULL, body, NULL, &error);
  g_assert_no_error (error);
  g_assert_nonnull (result);

  g_assert_cmpuint (count_calls (f->server, "com.atproto.server.refreshSession"), ==, 1);
  g_assert_cmpuint (f->fake.records, ==, 1);
  refresh = stored_string (f->store, "refreshJwt");
  g_assert_cmpstr (refresh, ==, "refresh2");
  g_free (refresh);

  g_variant_unref (result);
  g_variant_unref (body);
  g_free (record);
  am_session_free (session);
}

static void
test_dead_refresh_token_falls_back_to_password (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;
  AmCallOptions opts = { .appview = TRUE };
  GVariantBuilder builder;
  GVariant *secret, *result;
  gchar *expired = make_jwt (g_get_real_time () / G_USEC_PER_SEC - 10, 9);

  (void) unused;
  session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  am_session_free (session);

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", "password", g_variant_new_string (PASSWORD));
  g_variant_builder_add (&builder, "{sv}", "accessJwt", g_variant_new_string (expired));
  g_variant_builder_add (&builder, "{sv}", "refreshJwt", g_variant_new_string ("revoked"));
  secret = g_variant_ref_sink (g_variant_builder_end (&builder));
  g_assert_true (am_keyring_save (f->store, DID, secret, &error));
  g_assert_no_error (error);
  g_variant_unref (secret);

  session = am_session_open (&f->ident, f->store, AM_ATPROTO_DEFAULT_PLC_URL, NULL,
                             AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  result = am_session_call (session, "app.bsky.notification.listNotifications", NULL, NULL, &opts, &error);
  g_assert_no_error (error);
  g_assert_nonnull (result);
  g_assert_cmpuint (count_calls (f->server, "com.atproto.server.createSession"), ==, 2);

  g_variant_unref (result);
  g_free (expired);
  am_session_free (session);
}

/* Two processes hold one account's tokens (#40). The first renews, which rotates
 * the refresh token. The second still holds the old one, so its refresh is
 * refused. It must take the keyring's newer tokens and refresh again, not sign
 * in with the password and overwrite them. */
static void
test_stale_copy_takes_the_keyring_tokens (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *login, *cli, *daemon;
  GVariant *body, *result;
  gchar *record, *refresh;

  (void) unused;
  login = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  am_session_free (login);
  cli = am_session_open (&f->ident, f->store, AM_ATPROTO_DEFAULT_PLC_URL, NULL,
                         AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  daemon = am_session_open (&f->ident, f->store, AM_ATPROTO_DEFAULT_PLC_URL, NULL,
                            AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);

  record = g_strdup_printf ("{'repo': <'%s'>, 'collection': <'x.y'>, 'record': <@a{sv} {}>}", DID);
  body = g_variant_parse (G_VARIANT_TYPE ("a{sv}"), record, NULL, NULL, &error);
  g_assert_no_error (error);

  /* The CLI renews first, so the keyring moves to refresh2. */
  f->fake.expire_access = TRUE;
  result = am_session_call (cli, "com.atproto.repo.createRecord", NULL, body, NULL, &error);
  g_assert_no_error (error);
  g_variant_unref (result);

  /* The daemon's access token has expired too. Its copy holds refresh1. */
  f->fake.expire_access = TRUE;
  result = am_session_call (daemon, "com.atproto.repo.createRecord", NULL, body, NULL, &error);
  g_assert_no_error (error);
  g_variant_unref (result);

  /* One sign-in in total: the password was not sent again. */
  g_assert_cmpuint (count_calls (f->server, "com.atproto.server.createSession"), ==, 1);
  /* One refresh each. The daemon takes refresh2 from the keyring before it
   * refreshes, so it never sends the stale refresh1. */
  g_assert_cmpuint (count_calls (f->server, "com.atproto.server.refreshSession"), ==, 2);
  refresh = stored_string (f->store, "refreshJwt");
  g_assert_cmpstr (refresh, ==, "refresh3");
  g_free (refresh);
  g_assert_cmpuint (f->fake.records, ==, 2);

  g_variant_unref (body);
  g_free (record);
  am_session_free (cli);
  am_session_free (daemon);
}

/* The other process rotates the tokens while this refresh is in flight: the
 * first refresh is refused, but the keyring now holds newer tokens. The retry
 * takes them and succeeds, without a password sign-in (#40). */
static void
test_refused_refresh_retries_with_the_keyring_tokens (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *login, *daemon;
  GVariant *body, *result;
  gchar *record, *refresh;

  (void) unused;
  login = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  am_session_free (login);
  daemon = am_session_open (&f->ident, f->store, AM_ATPROTO_DEFAULT_PLC_URL, NULL,
                            AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);

  /* Server-side: refresh2 is valid now, and the keyring gets it only when the
   * daemon's first refresh is refused. */
  f->fake.tokens = 2;
  f->fake.rotate_store = f->store;
  f->fake.expire_access = TRUE;

  record = g_strdup_printf ("{'repo': <'%s'>, 'collection': <'x.y'>, 'record': <@a{sv} {}>}", DID);
  body = g_variant_parse (G_VARIANT_TYPE ("a{sv}"), record, NULL, NULL, &error);
  g_assert_no_error (error);
  result = am_session_call (daemon, "com.atproto.repo.createRecord", NULL, body, NULL, &error);
  g_assert_no_error (error);
  g_assert_nonnull (result);

  g_assert_cmpuint (count_calls (f->server, "com.atproto.server.createSession"), ==, 1);
  /* The refused refresh with refresh1, then the retry with refresh2. */
  g_assert_cmpuint (count_calls (f->server, "com.atproto.server.refreshSession"), ==, 2);
  refresh = stored_string (f->store, "refreshJwt");
  g_assert_cmpstr (refresh, ==, "refresh3");
  g_free (refresh);
  g_assert_cmpuint (f->fake.records, ==, 1);

  g_variant_unref (result);
  g_variant_unref (body);
  g_free (record);
  am_session_free (daemon);
}

/* A transient refresh failure keeps the session and must not send the password again. */
static void
test_rate_limited_refresh_does_not_fall_back (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;
  GVariant *body, *result;
  gchar *record;

  (void) unused;
  session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  f->fake.expire_access = TRUE;
  f->fake.refresh_status = 429;
  f->fake.refresh_error = "RateLimitExceeded";

  record = g_strdup_printf ("{'repo': <'%s'>, 'collection': <'x.y'>, 'record': <@a{sv} {}>}", DID);
  body = g_variant_parse (G_VARIANT_TYPE ("a{sv}"), record, NULL, NULL, &error);
  g_assert_no_error (error);
  result = am_session_call (session, "com.atproto.repo.createRecord", NULL, body, NULL, &error);
  g_assert_null (result);
  g_assert_error (error, AM_ERROR, AM_ERROR_NETWORK);
  g_clear_error (&error);
  g_assert_cmpuint (count_calls (f->server, "com.atproto.server.createSession"), ==, 1);
  g_assert_cmpuint (count_calls (f->server, "com.atproto.server.refreshSession"), ==, 1);

  g_variant_unref (body);
  g_free (record);
  am_session_free (session);
}

/* A 5xx refresh keeps the session, so it is a network failure and does not send the password again. */
static void
test_server_error_refresh_does_not_fall_back (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;
  GVariant *body, *result;
  gchar *record;

  (void) unused;
  session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  f->fake.expire_access = TRUE;
  f->fake.refresh_status = 500;
  f->fake.refresh_error = "InternalServerError";

  record = g_strdup_printf ("{'repo': <'%s'>, 'collection': <'x.y'>, 'record': <@a{sv} {}>}", DID);
  body = g_variant_parse (G_VARIANT_TYPE ("a{sv}"), record, NULL, NULL, &error);
  g_assert_no_error (error);
  result = am_session_call (session, "com.atproto.repo.createRecord", NULL, body, NULL, &error);
  g_assert_null (result);
  g_assert_error (error, AM_ERROR, AM_ERROR_NETWORK);
  g_clear_error (&error);
  g_assert_cmpuint (count_calls (f->server, "com.atproto.server.createSession"), ==, 1);
  g_assert_cmpuint (count_calls (f->server, "com.atproto.server.refreshSession"), ==, 1);

  g_variant_unref (body);
  g_free (record);
  am_session_free (session);
}

/* A two-factor prompt is a refused login (AUTH), not an XRPC failure: libwolfram maps the 400. */
static void
test_two_factor_login_is_auth (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;

  (void) unused;
  f->fake.login_status = 400;
  f->fake.login_error = "AuthFactorTokenRequired";
  session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_null (session);
  g_assert_error (error, AM_ERROR, AM_ERROR_AUTH);
  g_assert_nonnull (strstr (error->message, "AuthFactorTokenRequired"));
  g_clear_error (&error);
}

/* A 503 at login is a temporary failure, shown as a network error with the status. */
static void
test_server_error_login_is_network (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;

  (void) unused;
  f->fake.login_status = 503;
  f->fake.login_error = "InternalServerError";
  session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_null (session);
  g_assert_error (error, AM_ERROR, AM_ERROR_NETWORK);
  g_assert_nonnull (strstr (error->message, "503"));
  g_clear_error (&error);
}

static void
test_appview_proxy_header (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;
  AmCallOptions opts = { .appview = TRUE };
  GVariant *result;

  (void) unused;
  session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  result = am_session_call (session, "app.bsky.notification.listNotifications", NULL, NULL, &opts, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (g_hash_table_lookup (am_fake_server_request (f->server, am_fake_server_count (f->server) - 1)->headers,
                                        "atproto-proxy"),
                   ==, AM_SESSION_DEFAULT_APPVIEW);
  g_assert_true (g_variant_lookup (result, "notifications", "@av", NULL));
  g_assert_true (g_variant_lookup (result, "cursor", "*", NULL));

  g_variant_unref (result);
  am_session_free (session);
}

static void
test_procedure_sends_json_and_bearer (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;
  GVariant *body;
  GVariant *result;
  const AmFakeRequest *sent;
  JsonParser *parser;
  const gchar *a = NULL;

  (void) unused;
  session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  body = g_variant_new_parsed ("@a{sv} {'a': <'x'>}");
  result = am_session_call (session, "com.example.echo", NULL, body, NULL, &error);
  g_assert_no_error (error);
  sent = am_fake_server_request (f->server, am_fake_server_count (f->server) - 1);
  g_assert_cmpstr (sent->method, ==, "POST");
  g_assert_cmpstr (g_hash_table_lookup (sent->headers, "content-type"), ==, "application/json");
  g_assert_true (g_str_has_prefix (g_hash_table_lookup (sent->headers, "authorization"), "Bearer eyJ"));
  parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, sent->body, (gssize) sent->body_len, NULL));
  a = json_object_get_string_member (json_node_get_object (json_parser_get_root (parser)), "a");
  g_assert_cmpstr (a, ==, "x");
  g_object_unref (parser);

  if (result != NULL)
    g_variant_unref (result);
  g_variant_unref (body);
  am_session_free (session);
}

static void
test_logout_clears_the_keyring (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;

  (void) unused;
  session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  g_assert_true (am_session_logout (session, &error));
  g_assert_no_error (error);
  g_assert_null (am_keyring_load (f->store, DID, &error));
  g_assert_no_error (error);
  am_session_free (session);
}

static void
test_not_signed_in_refused (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;

  (void) unused;
  session = am_session_open (&f->ident, f->store, AM_ATPROTO_DEFAULT_PLC_URL, NULL,
                             AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_null (session);
  g_assert_error (error, AM_ERROR, AM_ERROR_AUTH);
  g_clear_error (&error);
}

static void
test_stored_oauth_opens_an_oauth_session (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;
  GVariantBuilder inner, outer;
  GVariant *secret;

  (void) unused;
  g_variant_builder_init (&inner, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&inner, "{sv}", "session", g_variant_new_string ("{}"));
  g_variant_builder_add (&inner, "{sv}", "server", g_variant_new_string ("{}"));
  g_variant_builder_add (&inner, "{sv}", "client_id", g_variant_new_string ("c"));
  g_variant_builder_init (&outer, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&outer, "{sv}", AM_OAUTH_SECRET_KEY, g_variant_builder_end (&inner));
  secret = g_variant_ref_sink (g_variant_builder_end (&outer));
  g_assert_true (am_keyring_save (f->store, DID, secret, &error));
  g_assert_no_error (error);
  g_variant_unref (secret);

  session = am_session_open (&f->ident, f->store, AM_ATPROTO_DEFAULT_PLC_URL, NULL,
                             AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  g_assert_true (am_session_is_oauth (session));
  am_session_free (session);
}

static void
test_stored_app_password_opens_the_password_session (SessionFixture *f, gconstpointer unused)
{
  GError *error = NULL;
  AmSession *session;
  GVariantBuilder builder;
  GVariant *secret;

  (void) unused;
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", "password", g_variant_new_string (PASSWORD));
  g_variant_builder_add (&builder, "{sv}", "accessJwt", g_variant_new_string ("a"));
  g_variant_builder_add (&builder, "{sv}", "refreshJwt", g_variant_new_string ("r"));
  secret = g_variant_ref_sink (g_variant_builder_end (&builder));
  g_assert_true (am_keyring_save (f->store, DID, secret, &error));
  g_assert_no_error (error);
  g_variant_unref (secret);

  session = am_session_open (&f->ident, f->store, AM_ATPROTO_DEFAULT_PLC_URL, NULL,
                             AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  g_assert_false (am_session_is_oauth (session));
  am_session_free (session);
}

int
main (int argc, char **argv)
{
  /* The tests talk to loopback only: no system proxy, no dconf session. */
  g_setenv ("GIO_USE_PROXY_RESOLVER", "dummy", TRUE);
  g_setenv ("GSETTINGS_BACKEND", "memory", TRUE);
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/session/login/stores-password-and-tokens", SessionFixture, NULL, fixture_setup,
              test_login_stores_password_and_tokens, fixture_teardown);
  g_test_add ("/session/login/wrong-password-refused", SessionFixture, NULL, fixture_setup,
              test_wrong_password_refused, fixture_teardown);
  g_test_add ("/session/login/wrong-account-refused", SessionFixture, NULL, fixture_setup,
              test_session_for_wrong_account_refused, fixture_teardown);
  g_test_add ("/session/call/expired-token-refreshed-once", SessionFixture, NULL, fixture_setup,
              test_expired_token_is_refreshed_once, fixture_teardown);
  g_test_add ("/session/call/dead-refresh-token-falls-back-to-password", SessionFixture, NULL,
              fixture_setup, test_dead_refresh_token_falls_back_to_password, fixture_teardown);
  g_test_add ("/session/call/stale-copy-takes-the-keyring-tokens", SessionFixture, NULL, fixture_setup,
              test_stale_copy_takes_the_keyring_tokens, fixture_teardown);
  g_test_add ("/session/call/refused-refresh-retries-with-the-keyring-tokens", SessionFixture, NULL,
              fixture_setup, test_refused_refresh_retries_with_the_keyring_tokens, fixture_teardown);
  g_test_add ("/session/call/rate-limited-refresh-does-not-fall-back", SessionFixture, NULL, fixture_setup,
              test_rate_limited_refresh_does_not_fall_back, fixture_teardown);
  g_test_add ("/session/call/server-error-refresh-does-not-fall-back", SessionFixture, NULL, fixture_setup,
              test_server_error_refresh_does_not_fall_back, fixture_teardown);
  g_test_add ("/session/login/two-factor-is-auth", SessionFixture, NULL, fixture_setup,
              test_two_factor_login_is_auth, fixture_teardown);
  g_test_add ("/session/login/server-error-is-network", SessionFixture, NULL, fixture_setup,
              test_server_error_login_is_network, fixture_teardown);
  g_test_add ("/session/call/appview-proxy-header", SessionFixture, NULL, fixture_setup,
              test_appview_proxy_header, fixture_teardown);
  g_test_add ("/session/call/procedure-sends-json-and-bearer", SessionFixture, NULL, fixture_setup,
              test_procedure_sends_json_and_bearer, fixture_teardown);
  g_test_add ("/session/logout/clears-the-keyring", SessionFixture, NULL, fixture_setup,
              test_logout_clears_the_keyring, fixture_teardown);
  g_test_add ("/session/open/not-signed-in-refused", SessionFixture, NULL, fixture_setup,
              test_not_signed_in_refused, fixture_teardown);
  g_test_add ("/session/open/stored-oauth-opens-oauth", SessionFixture, NULL, fixture_setup,
              test_stored_oauth_opens_an_oauth_session, fixture_teardown);
  g_test_add ("/session/open/stored-app-password-opens-password", SessionFixture, NULL, fixture_setup,
              test_stored_app_password_opens_the_password_session, fixture_teardown);
  return g_test_run ();
}
