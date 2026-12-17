/* Tests for the C atproto module (src/atproto.c), ported from tests/test_atproto.py.
 * No real PDS or PLC is contacted: the PLC directory and the PDS are a local fake on
 * 127.0.0.1 (am-fake-server). Handle lookups are not covered here: libwolfram's
 * handle resolution goes to DNS and the well-known file, which the fake cannot stand
 * in for (see the PR). */
#include <string.h>
#include <glib.h>
#include <gio/gio.h>

#include <wolfram/identity.h>

#include "atproto.h"
#include "am-fake-server.h"

#define DID "did:plc:aaaaaaaaaaaaaaaaaaaaaaaa"
#define PLC_PATH "/" DID
#define GETREC_PATH "/xrpc/com.atproto.repo.getRecord"
#define STATUS_PATH "/xrpc/com.atproto.sync.getRepoStatus"
#define BLOB_PATH "/xrpc/com.atproto.sync.getBlob"

#define DOC_JSON "{\"id\":\"" DID "\",\"alsoKnownAs\":[\"at://Alice.Test\"],\"service\":[" \
  "{\"id\":\"#atproto_pds\",\"type\":\"AtprotoPersonalDataServer\",\"serviceEndpoint\":\"https://pds.test/\"}]}"

/* CIDs computed in Python: "avatar bytes", "\x89PNG real avatar", and a blake3
 * CID (another hash function, which is not judged). */
#define CID_AVATAR "bafkreicwpwddvacjthmklnqbw2cvhkqo6kdud6ntmnrd3m4vownvj2op3q"
#define CID_PNG "bafkreifoyee6agri4bc2a4ywivs6jqfqcmkxcfiislp3qvoz5janc35fme"
#define CID_OTHER_HASH "bafkr4iaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"

#define MAX_ROUTES 16

typedef struct
{
  gchar *prefix;
  guint status;
  gchar *body;
} Route;

typedef struct
{
  AmFakeServer *server;
  gchar *base;
  Route routes[MAX_ROUTES];
  guint n_routes;
  AmAtprotoClient *client;
  AmAtprotoIdentity ident;   /* a PDS identity pointing at the fake */
} Fixture;

/* Expects success: the error is printed first, so a failure shows why. */
#define ASSERT_OK(call, error) G_STMT_START { \
    gboolean ok_ = (call); \
    g_assert_no_error (error); \
    g_assert_true (ok_); \
  } G_STMT_END

#define ASSERT_ERROR(error, code) G_STMT_START { \
    g_assert_nonnull (error); \
    g_assert_error ((error), AM_ERROR, (code)); \
    g_clear_error (&(error)); \
  } G_STMT_END

static void
route_set (Fixture *f, const gchar *prefix, guint status, const gchar *body)
{
  guint i;

  for (i = 0; i < f->n_routes; i++)
    if (g_strcmp0 (f->routes[i].prefix, prefix) == 0)
      break;
  g_assert_cmpuint (i, <, MAX_ROUTES);
  if (i == f->n_routes)
    {
      f->routes[i].prefix = g_strdup (prefix);
      f->n_routes++;
    }
  else
    g_free (f->routes[i].body);
  f->routes[i].status = status;
  f->routes[i].body = g_strdup (body);
}

/* libwolfram caches DID documents process-wide, so a changed document must clear the
 * cache first. */
static void
set_doc (Fixture *f, const gchar *json)
{
  route_set (f, PLC_PATH, 200, json);
  wf_did_cache_clear ();
}

/* Answers from the longest matching route; anything unrouted is a 404. */
static void
handle_fake (const AmFakeRequest *request, AmFakeReply *reply, gpointer user_data)
{
  Fixture *f = user_data;
  const Route *best = NULL;
  guint i;

  for (i = 0; i < f->n_routes; i++)
    {
      const Route *r = &f->routes[i];

      if (g_str_has_prefix (request->target, r->prefix) &&
          (best == NULL || strlen (r->prefix) > strlen (best->prefix)))
        best = r;
    }
  if (best == NULL)
    {
      reply->status = 404;
      reply->body = g_strdup ("{\"error\":\"NotFound\"}");
      return;
    }
  reply->status = best->status;
  reply->body = g_strdup (best->body);
}

static void
fixture_setup (Fixture *f, gconstpointer unused)
{
  (void) unused;
  f->server = am_fake_server_new (handle_fake, f);
  f->base = am_fake_server_url (f->server);
  f->client = am_atproto_client_new (f->base, NULL, NULL);
  f->ident.did = g_strdup (DID);
  f->ident.handle = g_strdup ("alice.test");
  f->ident.pds = g_strdup (f->base);
  wf_did_cache_clear ();
  route_set (f, PLC_PATH, 200, DOC_JSON);
}

static void
fixture_teardown (Fixture *f, gconstpointer unused)
{
  guint i;

  (void) unused;
  for (i = 0; i < f->n_routes; i++)
    {
      g_free (f->routes[i].prefix);
      g_free (f->routes[i].body);
    }
  am_atproto_identity_clear (&f->ident);
  am_atproto_client_free (f->client);
  g_free (f->base);
  am_fake_server_free (f->server);
}

/* -- identity and DID resolution ------------------------------------------------ */

static void
test_resolve_did_reads_handle_and_pds (Fixture *f, gconstpointer unused)
{
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  ASSERT_OK (am_atproto_resolve (f->client, DID, &got, &error), error);
  g_assert_cmpstr (got.did, ==, DID);
  g_assert_cmpstr (got.handle, ==, "alice.test");
  g_assert_cmpstr (got.pds, ==, "https://pds.test");
  am_atproto_identity_clear (&got);
}

static void
test_at_sign_and_spaces_are_stripped (Fixture *f, gconstpointer unused)
{
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  ASSERT_OK (am_atproto_resolve (f->client, "  @" DID " ", &got, &error), error);
  g_assert_cmpstr (got.did, ==, DID);
  am_atproto_identity_clear (&got);
}

static void
test_handle_claim_must_be_valid (Fixture *f, gconstpointer unused)
{
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  /* The first valid at:// name is the handle; invalid ones are skipped. */
  set_doc (f, "{\"id\":\"" DID "\",\"alsoKnownAs\":[\"https://x.test\",\"at://not valid!\",\"at://Alice.Test\"],"
              "\"service\":[{\"id\":\"#atproto_pds\",\"type\":\"AtprotoPersonalDataServer\","
              "\"serviceEndpoint\":\"https://pds.test\"}]}");
  ASSERT_OK (am_atproto_resolve_did (f->client, DID, &got, &error), error);
  g_assert_cmpstr (got.handle, ==, "alice.test");
  am_atproto_identity_clear (&got);

  set_doc (f, "{\"id\":\"" DID "\",\"alsoKnownAs\":[\"https://x.test\"],"
              "\"service\":[{\"id\":\"#atproto_pds\",\"type\":\"AtprotoPersonalDataServer\","
              "\"serviceEndpoint\":\"https://pds.test\"}]}");
  ASSERT_OK (am_atproto_resolve_did (f->client, DID, &got, &error), error);
  g_assert_null (got.handle);
  am_atproto_identity_clear (&got);
}

static void
test_pds_must_be_https (Fixture *f, gconstpointer unused)
{
  static const gchar *const docs[] = {
    /* http, not https */
    "{\"id\":\"" DID "\",\"service\":[{\"id\":\"#atproto_pds\",\"type\":\"AtprotoPersonalDataServer\","
      "\"serviceEndpoint\":\"http://pds.test\"}]}",
    /* the wrong service type */
    "{\"id\":\"" DID "\",\"service\":[{\"id\":\"#atproto_pds\",\"type\":\"Other\","
      "\"serviceEndpoint\":\"https://pds.test\"}]}",
    /* no services at all */
    "{\"id\":\"" DID "\",\"service\":[]}",
  };
  guint i;

  (void) unused;
  for (i = 0; i < G_N_ELEMENTS (docs); i++)
    {
      AmAtprotoIdentity got = { NULL, NULL, NULL };
      GError *error = NULL;

      set_doc (f, docs[i]);
      g_assert_false (am_atproto_resolve_did (f->client, DID, &got, &error));
      ASSERT_ERROR (error, AM_ERROR_PROFILE);
      am_atproto_identity_clear (&got);
    }
}

static void
test_tombstoned_did_is_lasting (Fixture *f, gconstpointer unused)
{
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  route_set (f, PLC_PATH, 410, "{\"error\":\"DidNotFound\"}");
  wf_did_cache_clear ();
  g_assert_false (am_atproto_resolve_did (f->client, DID, &got, &error));
  g_assert_nonnull (error);
  g_assert_nonnull (strstr (error->message, "tombstoned"));
  g_assert_false (am_atproto_error_is_temporary (error));
  g_clear_error (&error);
}

static void
test_doc_id_mismatch_is_refused (Fixture *f, gconstpointer unused)
{
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  set_doc (f, "{\"id\":\"did:plc:bbbbbbbbbbbbbbbbbbbbbbbb\",\"service\":[]}");
  g_assert_false (am_atproto_resolve_did (f->client, DID, &got, &error));
  ASSERT_ERROR (error, AM_ERROR_PROFILE);
}

static void
test_server_error_on_did_lookup_is_temporary (Fixture *f, gconstpointer unused)
{
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  route_set (f, PLC_PATH, 503, "{}");
  wf_did_cache_clear ();
  g_assert_false (am_atproto_resolve_did (f->client, DID, &got, &error));
  g_assert_nonnull (error);
  g_assert_true (am_atproto_error_is_temporary (error));
  g_clear_error (&error);
}

static void
test_invalid_input_is_refused_without_a_request (Fixture *f, gconstpointer unused)
{
  static const gchar *const bad[] = {
    "", "not a handle", "did:plc:short", "did:key:z6Mk", "-bad-.com",
  };
  gchar *fill = g_strnfill (300, 'a');
  gchar *long_handle = g_strconcat (fill, ".com", NULL);

  g_free (fill);
  guint i;

  (void) unused;
  for (i = 0; i < G_N_ELEMENTS (bad); i++)
    {
      AmAtprotoIdentity got = { NULL, NULL, NULL };
      GError *error = NULL;

      g_assert_false (am_atproto_resolve (f->client, bad[i], &got, &error));
      ASSERT_ERROR (error, AM_ERROR_PROFILE);
    }
  {
    AmAtprotoIdentity got = { NULL, NULL, NULL };
    GError *error = NULL;

    g_assert_false (am_atproto_resolve (f->client, long_handle, &got, &error));
    ASSERT_ERROR (error, AM_ERROR_PROFILE);
  }
  g_free (long_handle);
  g_assert_cmpuint (am_fake_server_count (f->server), ==, 0);
}

static void
test_verified_handle_needs_a_claimed_handle (Fixture *f, gconstpointer unused)
{
  AmAtprotoIdentity no_handle = { g_strdup (DID), NULL, g_strdup ("https://pds.test") };
  gchar *verified;

  (void) unused;
  verified = am_atproto_verified_handle (f->client, &no_handle);
  g_assert_null (verified);
  g_assert_cmpuint (am_fake_server_count (f->server), ==, 0);
  am_atproto_identity_clear (&no_handle);
}

/* -- profiles -------------------------------------------------------------------- */

static void
test_profile_fields (Fixture *f, gconstpointer unused)
{
  AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  route_set (f, GETREC_PATH, 200,
             "{\"value\":{\"displayName\":\"  Alice  \","
             "\"avatar\":{\"ref\":{\"$link\":\"bafkreiabcdefgh\"},\"mimeType\":\"image/png\"}}}");
  ASSERT_OK (am_atproto_profile (f->client, &f->ident, &profile, &error), error);
  g_assert_cmpstr (profile.identity.did, ==, DID);
  g_assert_cmpstr (profile.display_name, ==, "  Alice  ");
  g_assert_cmpstr (profile.avatar_cid, ==, "bafkreiabcdefgh");
  g_assert_cmpstr (profile.avatar_mime, ==, "image/png");
  am_atproto_profile_clear (&profile);
}

static void
test_legacy_blob_cid_is_read (Fixture *f, gconstpointer unused)
{
  AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  route_set (f, GETREC_PATH, 200,
             "{\"value\":{\"avatar\":{\"cid\":\"bafkreiabcdefgh\",\"mimeType\":\"image/png\"}}}");
  ASSERT_OK (am_atproto_profile (f->client, &f->ident, &profile, &error), error);
  g_assert_cmpstr (profile.avatar_cid, ==, "bafkreiabcdefgh");
  am_atproto_profile_clear (&profile);
}

static void
test_wrong_types_are_ignored (Fixture *f, gconstpointer unused)
{
  static const gchar *const bodies[] = {
    "{\"value\":{\"displayName\":42,\"avatar\":\"bafkrei\"}}",
    "{\"value\":{\"displayName\":\"   \"}}",
    "{\"value\":[]}",
    "{\"value\":{\"avatar\":{\"ref\":{\"$link\":\"../../etc\"}}}}",
    "{\"value\":{\"avatar\":{\"ref\":\"bafkreiabcdefgh\"}}}",
  };
  guint i;

  (void) unused;
  for (i = 0; i < G_N_ELEMENTS (bodies); i++)
    {
      AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
      GError *error = NULL;

      route_set (f, GETREC_PATH, 200, bodies[i]);
      ASSERT_OK (am_atproto_profile (f->client, &f->ident, &profile, &error), error);
      g_assert_null (profile.display_name);
      g_assert_null (profile.avatar_cid);
      am_atproto_profile_clear (&profile);
    }
}

static void
test_non_object_json_is_lasting (Fixture *f, gconstpointer unused)
{
  static const gchar *const bodies[] = { "not json", "[1, 2]" };
  guint i;

  (void) unused;
  for (i = 0; i < G_N_ELEMENTS (bodies); i++)
    {
      AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
      GError *error = NULL;

      route_set (f, GETREC_PATH, 200, bodies[i]);
      g_assert_false (am_atproto_profile (f->client, &f->ident, &profile, &error));
      ASSERT_ERROR (error, AM_ERROR_PROFILE);
    }
}

static void
test_no_profile_record_on_active_account (Fixture *f, gconstpointer unused)
{
  AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  route_set (f, GETREC_PATH, 400, "{\"error\":\"InvalidRequest\"}");
  route_set (f, STATUS_PATH, 200, "{\"did\":\"" DID "\",\"active\":true}");
  ASSERT_OK (am_atproto_profile (f->client, &f->ident, &profile, &error), error);
  g_assert_null (profile.display_name);
  g_assert_null (profile.avatar_cid);
  am_atproto_profile_clear (&profile);
}

static void
test_inactive_account_is_not_an_empty_profile (Fixture *f, gconstpointer unused)
{
  static const gchar *const bodies[] = {
    "{\"did\":\"" DID "\",\"active\":false,\"status\":\"deactivated\"}",
    "{\"did\":\"" DID "\",\"active\":false,\"status\":\"takendown\"}",
    "{\"did\":\"" DID "\",\"active\":false,\"status\":\"suspended\"}",
    "{\"did\":\"" DID "\",\"active\":false}",
  };
  guint i;

  (void) unused;
  route_set (f, GETREC_PATH, 400, "{\"error\":\"InvalidRequest\"}");
  for (i = 0; i < G_N_ELEMENTS (bodies); i++)
    {
      AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
      GError *error = NULL;

      route_set (f, STATUS_PATH, 200, bodies[i]);
      g_assert_false (am_atproto_profile (f->client, &f->ident, &profile, &error));
      ASSERT_ERROR (error, AM_ERROR_ACCOUNT_INACTIVE);
    }
}

static void
test_repo_gone_from_pds_is_inactive (Fixture *f, gconstpointer unused)
{
  AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  route_set (f, GETREC_PATH, 400, "{\"error\":\"InvalidRequest\"}");
  route_set (f, STATUS_PATH, 400, "{\"error\":\"RepoNotFound\"}");
  g_assert_false (am_atproto_profile (f->client, &f->ident, &profile, &error));
  ASSERT_ERROR (error, AM_ERROR_ACCOUNT_INACTIVE);
}

static void
test_pds_without_getrepostatus_is_inactive (Fixture *f, gconstpointer unused)
{
  AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  route_set (f, GETREC_PATH, 400, "{\"error\":\"InvalidRequest\"}");
  route_set (f, STATUS_PATH, 501, "{\"error\":\"MethodNotImplemented\"}");
  g_assert_false (am_atproto_profile (f->client, &f->ident, &profile, &error));
  ASSERT_ERROR (error, AM_ERROR_ACCOUNT_INACTIVE);
}

static void
test_server_errors_are_temporary (Fixture *f, gconstpointer unused)
{
  AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  route_set (f, GETREC_PATH, 503, "{\"error\":\"Busy\"}");
  g_assert_false (am_atproto_profile (f->client, &f->ident, &profile, &error));
  g_assert_nonnull (error);
  g_assert_true (am_atproto_error_is_temporary (error));
  g_clear_error (&error);
}

static void
test_other_errors_are_lasting (Fixture *f, gconstpointer unused)
{
  AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  route_set (f, GETREC_PATH, 403, "{\"error\":\"Forbidden\"}");
  g_assert_false (am_atproto_profile (f->client, &f->ident, &profile, &error));
  ASSERT_ERROR (error, AM_ERROR_XRPC);
}

/* JSON null and missing members must read as "no field", never reach the json-glib
 * type checks as a NULL node (json-glib 1.10 asserts on that). */
static void
test_null_and_missing_profile_fields (Fixture *f, gconstpointer unused)
{
  static const gchar *const bodies[] = {
    "{\"value\":{\"displayName\":null,\"avatar\":null}}",
    "{\"value\":{\"avatar\":{\"ref\":null,\"mimeType\":null}}}",
    "{\"value\":{\"avatar\":{\"ref\":{\"$link\":null}}}}",
    "{\"value\":{\"avatar\":{\"cid\":null}}}",
    "{\"value\":{\"avatar\":{}}}",
    "{\"value\":null}",
    "{\"value\":{}}",
    "{}",
  };
  guint i;

  (void) unused;
  for (i = 0; i < G_N_ELEMENTS (bodies); i++)
    {
      AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
      GError *error = NULL;

      route_set (f, GETREC_PATH, 200, bodies[i]);
      ASSERT_OK (am_atproto_profile (f->client, &f->ident, &profile, &error), error);
      g_assert_null (profile.display_name);
      g_assert_null (profile.avatar_cid);
      g_assert_null (profile.avatar_mime);
      am_atproto_profile_clear (&profile);
    }
}

static void
test_null_and_missing_did_fields (Fixture *f, gconstpointer unused)
{
  static const gchar *const service = "\"service\":[{\"id\":\"#atproto_pds\",\"type\":\"AtprotoPersonalDataServer\","
                                      "\"serviceEndpoint\":\"https://pds.test\"}]";
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;
  gchar *doc;

  (void) unused;
  /* alsoKnownAs null or missing: resolves, with no handle. */
  doc = g_strdup_printf ("{\"id\":\"" DID "\",\"alsoKnownAs\":null,%s}", service);
  set_doc (f, doc);
  ASSERT_OK (am_atproto_resolve_did (f->client, DID, &got, &error), error);
  g_assert_null (got.handle);
  am_atproto_identity_clear (&got);
  g_free (doc);

  doc = g_strdup_printf ("{\"id\":\"" DID "\",%s}", service);
  set_doc (f, doc);
  ASSERT_OK (am_atproto_resolve_did (f->client, DID, &got, &error), error);
  g_assert_null (got.handle);
  am_atproto_identity_clear (&got);
  g_free (doc);

  /* A null id is a mismatch, not a crash. */
  doc = g_strdup_printf ("{\"id\":null,%s}", service);
  set_doc (f, doc);
  g_assert_false (am_atproto_resolve_did (f->client, DID, &got, &error));
  ASSERT_ERROR (error, AM_ERROR_PROFILE);
  g_free (doc);

  /* A JSON null document is not an object. */
  set_doc (f, "null");
  g_assert_false (am_atproto_resolve_did (f->client, DID, &got, &error));
  ASSERT_ERROR (error, AM_ERROR_PROFILE);
}

/* -- avatars and CIDs ------------------------------------------------------------ */

static void
png_profile (Fixture *f, AmAtprotoProfile *profile)
{
  memset (profile, 0, sizeof *profile);
  profile->identity.did = g_strdup (DID);
  profile->identity.pds = g_strdup (f->base);
  profile->avatar_cid = g_strdup (CID_PNG);
  profile->avatar_mime = g_strdup ("image/png");
}

static void
test_avatar_must_match_cid (Fixture *f, gconstpointer unused)
{
  static const gchar good[] = "\x89PNG real avatar";
  AmAtprotoProfile profile;
  GError *error = NULL;
  GBytes *bytes;

  (void) unused;
  png_profile (f, &profile);
  route_set (f, BLOB_PATH, 200, "\x89PNG real av");   /* a truncated download */
  bytes = am_atproto_avatar (f->client, &profile, &error);
  g_assert_null (bytes);
  ASSERT_ERROR (error, AM_ERROR_NETWORK);

  route_set (f, BLOB_PATH, 200, good);
  bytes = am_atproto_avatar (f->client, &profile, &error);
  g_assert_no_error (error);
  g_assert_nonnull (bytes);
  g_assert_cmpmem (g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes), good, strlen (good));
  g_bytes_unref (bytes);
  am_atproto_profile_clear (&profile);
}

static void
test_avatar_from_deactivated_repo_is_inactive (Fixture *f, gconstpointer unused)
{
  AmAtprotoProfile profile;
  GError *error = NULL;

  (void) unused;
  png_profile (f, &profile);
  route_set (f, BLOB_PATH, 400, "{\"error\":\"RepoDeactivated\"}");
  g_assert_null (am_atproto_avatar (f->client, &profile, &error));
  ASSERT_ERROR (error, AM_ERROR_ACCOUNT_INACTIVE);
  am_atproto_profile_clear (&profile);
}

static void
test_avatar_needs_a_cid (Fixture *f, gconstpointer unused)
{
  AmAtprotoProfile profile;
  GError *error = NULL;

  (void) unused;
  png_profile (f, &profile);
  g_clear_pointer (&profile.avatar_cid, g_free);
  g_assert_null (am_atproto_avatar (f->client, &profile, &error));
  ASSERT_ERROR (error, AM_ERROR_PROFILE);
  am_atproto_profile_clear (&profile);
}

static void
test_cid_check (void)
{
  const guint8 data[] = "avatar bytes";
  gsize len = strlen ((const gchar *) data);

  g_assert_true (am_atproto_cid_matches (CID_AVATAR, data, len));
  g_assert_false (am_atproto_cid_matches (CID_AVATAR, data, len - 1));
  g_assert_false (am_atproto_cid_matches ("b!!!notbase32", data, len));
  g_assert_true (am_atproto_cid_matches (CID_OTHER_HASH, data, len));
}

static void
test_did_web_with_a_path_is_refused_without_a_request (Fixture *f, gconstpointer unused)
{
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  /* Python test_did_web_with_port: paths are not atproto DIDs. */
  g_assert_false (am_atproto_resolve_did (f->client, "did:web:example.com:user:alice", &got, &error));
  ASSERT_ERROR (error, AM_ERROR_PROFILE);
  g_assert_cmpuint (am_fake_server_count (f->server), ==, 0);
  am_atproto_identity_clear (&got);
}

/* -- transport: status classes and failures (Python: Transport and ErrorClasses) -- */

static void
test_temporary_statuses_are_temporary (Fixture *f, gconstpointer unused)
{
  static const guint codes[] = { 408, 429, 500, 502, 503, 504 };
  guint i;

  (void) unused;
  for (i = 0; i < G_N_ELEMENTS (codes); i++)
    {
      AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
      GError *error = NULL;

      route_set (f, GETREC_PATH, codes[i], "{\"error\":\"SomeError\",\"message\":\"m\"}");
      g_assert_false (am_atproto_profile (f->client, &f->ident, &profile, &error));
      g_assert_nonnull (error);
      g_assert_true (am_atproto_error_is_temporary (error));
      g_clear_error (&error);
      am_atproto_profile_clear (&profile);
    }

  /* Python: a 502 with an HTML error page is temporary too. */
  {
    AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
    GError *error = NULL;

    route_set (f, GETREC_PATH, 502, "<html>Bad gateway</html>");
    g_assert_false (am_atproto_profile (f->client, &f->ident, &profile, &error));
    g_assert_nonnull (error);
    g_assert_true (am_atproto_error_is_temporary (error));
    g_clear_error (&error);
    am_atproto_profile_clear (&profile);
  }
}

static void
test_lasting_statuses_keep_their_xrpc_error (Fixture *f, gconstpointer unused)
{
  /* 400 and 404 are the no-record answers the profile checks for (test_no_profile_record...), so they are not here. */
  static const guint codes[] = { 401, 403, 410 };
  guint i;

  (void) unused;
  for (i = 0; i < G_N_ELEMENTS (codes); i++)
    {
      AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
      GError *error = NULL;

      route_set (f, GETREC_PATH, codes[i], "{\"error\":\"SomeError\",\"message\":\"m\"}");
      g_assert_false (am_atproto_profile (f->client, &f->ident, &profile, &error));
      g_assert_error (error, AM_ERROR, AM_ERROR_XRPC);
      g_assert_nonnull (strstr (error->message, "SomeError"));
      g_assert_false (am_atproto_error_is_temporary (error));
      g_clear_error (&error);
      am_atproto_profile_clear (&profile);
    }
}

/* Python: an over-limit body is a network failure, so nothing is cleared on it. */
static void
test_oversized_response_is_temporary (Fixture *f, gconstpointer unused)
{
  AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
  GError *error = NULL;
  gchar *huge = g_strnfill (AM_ATPROTO_MAX_JSON_BYTES + 1, 'x');

  (void) unused;
  route_set (f, GETREC_PATH, 200, huge);
  g_assert_false (am_atproto_profile (f->client, &f->ident, &profile, &error));
  g_assert_nonnull (error);
  g_assert_true (am_atproto_error_is_temporary (error));
  g_clear_error (&error);
  am_atproto_profile_clear (&profile);
  g_free (huge);
}

static guint16
closed_loopback_port (void)
{
  GSocket *socket = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL);
  GInetAddress *loopback = g_inet_address_new_loopback (G_SOCKET_FAMILY_IPV4);
  GSocketAddress *address = g_inet_socket_address_new (loopback, 0);
  GSocketAddress *bound;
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

/* Python test_connection_refused_is_temporary. */
static void
test_connection_refused_is_temporary (Fixture *f, gconstpointer unused)
{
  AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  g_free (f->ident.pds);
  f->ident.pds = g_strdup_printf ("http://127.0.0.1:%u", closed_loopback_port ());
  g_assert_false (am_atproto_profile (f->client, &f->ident, &profile, &error));
  ASSERT_ERROR (error, AM_ERROR_NETWORK);
  am_atproto_profile_clear (&profile);
}

int
main (int argc, char **argv)
{
  /* The tests talk to loopback only: no system proxy, no dconf session. */
  g_setenv ("GIO_USE_PROXY_RESOLVER", "dummy", TRUE);
  g_setenv ("GSETTINGS_BACKEND", "memory", TRUE);
  g_test_init (&argc, &argv, NULL);
#define ADD(path, fn) g_test_add ("/atproto/" path, Fixture, NULL, fixture_setup, fn, fixture_teardown)
  ADD ("resolve/did-reads-handle-and-pds", test_resolve_did_reads_handle_and_pds);
  ADD ("resolve/at-sign-and-spaces-stripped", test_at_sign_and_spaces_are_stripped);
  ADD ("resolve/handle-claim-must-be-valid", test_handle_claim_must_be_valid);
  ADD ("resolve/pds-must-be-https", test_pds_must_be_https);
  ADD ("resolve/tombstoned-did-is-lasting", test_tombstoned_did_is_lasting);
  ADD ("resolve/doc-id-mismatch-refused", test_doc_id_mismatch_is_refused);
  ADD ("resolve/server-error-is-temporary", test_server_error_on_did_lookup_is_temporary);
  ADD ("resolve/invalid-input-no-request", test_invalid_input_is_refused_without_a_request);
  ADD ("resolve/verified-handle-needs-claim", test_verified_handle_needs_a_claimed_handle);
  ADD ("profile/fields", test_profile_fields);
  ADD ("profile/null-and-missing-fields", test_null_and_missing_profile_fields);
  ADD ("resolve/null-and-missing-fields", test_null_and_missing_did_fields);
  ADD ("profile/legacy-blob-cid", test_legacy_blob_cid_is_read);
  ADD ("profile/wrong-types-ignored", test_wrong_types_are_ignored);
  ADD ("profile/non-object-json-lasting", test_non_object_json_is_lasting);
  ADD ("profile/no-record-active-account", test_no_profile_record_on_active_account);
  ADD ("profile/inactive-is-not-empty", test_inactive_account_is_not_an_empty_profile);
  ADD ("profile/repo-gone-is-inactive", test_repo_gone_from_pds_is_inactive);
  ADD ("profile/no-getrepostatus-is-inactive", test_pds_without_getrepostatus_is_inactive);
  ADD ("profile/server-errors-temporary", test_server_errors_are_temporary);
  ADD ("profile/other-errors-lasting", test_other_errors_are_lasting);
  ADD ("avatar/must-match-cid", test_avatar_must_match_cid);
  ADD ("avatar/deactivated-repo-inactive", test_avatar_from_deactivated_repo_is_inactive);
  ADD ("avatar/needs-cid", test_avatar_needs_a_cid);
  ADD ("resolve/did-web-path-refused-no-request", test_did_web_with_a_path_is_refused_without_a_request);
  ADD ("transport/temporary-statuses", test_temporary_statuses_are_temporary);
  ADD ("transport/lasting-statuses-keep-xrpc-error", test_lasting_statuses_keep_their_xrpc_error);
  ADD ("transport/oversized-response-temporary", test_oversized_response_is_temporary);
  ADD ("transport/connection-refused-temporary", test_connection_refused_is_temporary);
#undef ADD
  g_test_add_func ("/atproto/cid/check", test_cid_check);
  return g_test_run ();
}
