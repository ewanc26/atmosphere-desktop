/* Tests for the C atproto module (src/atproto.c), ported from the Python atproto tests.
 * No real PDS, PLC, resolver or DNS is contacted: the PLC directory and the PDS are a
 * local fake on 127.0.0.1 (am-fake-server), and handle lookups use libwolfram's DNS TXT
 * resolver seam and XRPC transport handler seam. */
#include <string.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>

#include <wolfram/identity.h>
#include <wolfram/xrpc.h>

#include "atproto.h"
#include "am-fake-server.h"
#include "am-test-util.h"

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
  AmTestDnsFake dns;         /* answer for the DNS TXT seam in handle tests */
  const gchar *well_known;   /* 200 body for /.well-known/atproto-did, or NULL for 404 */
  const gchar *resolver_body;/* 200 body for com.atproto.identity.resolveHandle, or NULL */
  const gchar *doc_override; /* DID document body for the PLC, or NULL for DOC_JSON */
  GPtrArray *seen;           /* URLs answered by the wire handler */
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
  f->dns.status = WF_ERR_NOT_FOUND;
  f->dns.qname = "_atproto.alice.test";
  f->seen = g_ptr_array_new_with_free_func (g_free);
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
  am_atproto_set_transport_handler_for_test (NULL, NULL);
  wf_handle_set_dns_txt_resolver (NULL, NULL);
  g_ptr_array_unref (f->seen);
  g_free (f->base);
  am_fake_server_free (f->server);
}

/* Answers the DNS TXT, .well-known, resolveHandle and DID document requests without
 * any real DNS or network. The DID document is answered for the local fake's URL. */
static wf_status
handle_wire (void *userdata, const char *method, const char *url, const char *content_type,
             const char *body, size_t body_len, const wf_http_header *headers, size_t header_count,
             wf_response *out)
{
  Fixture *f = userdata;
  const gchar *path;

  (void) method;
  (void) content_type;
  (void) body;
  (void) body_len;
  (void) headers;
  (void) header_count;
  g_ptr_array_add (f->seen, g_strdup (url));
  if (g_str_has_suffix (url, "/.well-known/atproto-did"))
    return f->well_known != NULL
           ? am_test_wire_reply (out, 200, f->well_known)
           : am_test_wire_reply (out, 404, "{\"error\":\"NotFound\"}");
  if (strstr (url, "/xrpc/com.atproto.identity.resolveHandle?") != NULL)
    return f->resolver_body != NULL
           ? am_test_wire_reply (out, 200, f->resolver_body)
           : am_test_wire_reply (out, 404, "{\"error\":\"NotFound\"}");
  if (g_str_has_prefix (url, f->base))
    {
      path = url + strlen (f->base);
      if (*path == '/')
        path++;
      if (g_str_has_prefix (path, DID))
        return am_test_wire_reply (out, 200, f->doc_override != NULL ? f->doc_override : DOC_JSON);
    }
  return am_test_wire_reply (out, 404, "{\"error\":\"NotFound\"}");
}

static void
wire_seams_on (Fixture *f)
{
  wf_handle_set_dns_txt_resolver (am_test_fake_dns_txt, &f->dns);
  am_atproto_set_transport_handler_for_test (handle_wire, f);
}

static AmAtprotoClient *
wire_client_new (Fixture *f, const gchar *resolver_url)
{
  return am_atproto_client_new (f->base, resolver_url, NULL);
}

static gboolean
wire_seen (Fixture *f, const gchar *needle)
{
  guint i;

  for (i = 0; i < f->seen->len; i++)
    if (strstr (f->seen->pdata[i], needle) != NULL)
      return TRUE;
  return FALSE;
}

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
test_document_web_url_joins_site_and_path (Fixture *f, gconstpointer unused)
{
  g_autofree gchar *url = NULL;
  GError *error = NULL;
  g_autofree gchar *uri = g_strdup_printf ("at://%s/site.standard.document/3kabc", DID);

  (void) unused;
  route_set (f, GETREC_PATH, 200,
             "{\"value\":{\"site\":\"https://blog.example.com/\",\"path\":\"/hello\","
             "\"title\":\"Hello\",\"publishedAt\":\"2026-12-18T00:00:00Z\"}}");
  url = am_atproto_document_web_url (f->client, &f->ident, uri, &error);
  ASSERT_OK (url != NULL ? TRUE : FALSE, error);
  g_assert_cmpstr (url, ==, "https://blog.example.com/hello");
}

static void
test_document_without_site_has_no_web_url (Fixture *f, gconstpointer unused)
{
  GError *error = NULL;
  g_autofree gchar *uri = g_strdup_printf ("at://%s/site.standard.document/3kabc", DID);

  (void) unused;
  route_set (f, GETREC_PATH, 200, "{\"value\":{\"title\":\"No site\",\"publishedAt\":\"2026-12-18T00:00:00Z\"}}");
  g_assert_null (am_atproto_document_web_url (f->client, &f->ident, uri, &error));
  g_assert_null (error);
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

/* -- transport over misbehaving sockets (Python: Transport.test_truncated_body...,
 * test_drip_feed_hits_deadline, test_unresponsive_server_times_out) -- */

/* A body short of its Content-Length is a network failure, so it is temporary. */
static void
test_truncated_body_is_temporary (void)
{
  AmFakeServer *server = am_fake_server_new_raw (AM_FAKE_RAW_TRUNCATED);
  gchar *base = am_fake_server_url (server);
  AmAtprotoClient *client = am_atproto_client_new (base, NULL, NULL);
  AmAtprotoIdentity ident = { g_strdup (DID), g_strdup ("alice.test"), g_strdup (base) };
  AmAtprotoProfile profile = { { NULL, NULL, NULL }, NULL, NULL, NULL };
  GError *error = NULL;

  g_assert_false (am_atproto_profile (client, &ident, &profile, &error));
  g_assert_nonnull (error);
  g_assert_true (am_atproto_error_is_temporary (error));
  g_clear_error (&error);
  am_atproto_profile_clear (&profile);
  am_atproto_identity_clear (&ident);
  am_atproto_client_free (client);
  g_free (base);
  am_fake_server_free (server);
}

/* The app's request deadline is AM_ATPROTO_DEADLINE (60 s), a constant, so these call
 * libwolfram with the same client setup and a 1 s deadline. The failure must be
 * WF_ERR_NETWORK, which is_offline() treats as temporary, and the deadline must be
 * what ended it (the elapsed time is checked), not a stall abort. */
static void
raw_deadline_fails_as_network (AmFakeRaw mode)
{
  AmFakeServer *server = am_fake_server_new_raw (mode);
  gchar *base = am_fake_server_url (server);
  gchar *url = g_strconcat (base, GETREC_PATH, NULL);
  wf_xrpc_client *client = wf_xrpc_client_new (base);
  wf_response res;
  gint64 start;
  wf_status status;

  memset (&res, 0, sizeof res);
  wf_xrpc_client_set_total_timeout_ms (client, 1000);
  wf_xrpc_client_set_user_agent (client, AM_ATPROTO_USER_AGENT);
  start = g_get_monotonic_time ();
  status = wf_http_get (client, url, &res);
  {
    gint64 elapsed = g_get_monotonic_time () - start;

    g_assert_cmpint (elapsed, >=, 900 * G_TIME_SPAN_MILLISECOND);
    g_assert_cmpint (elapsed, <, 30 * G_TIME_SPAN_SECOND);
  }
  g_assert_cmpint (status, ==, WF_ERR_NETWORK);
  wf_response_free (&res);
  wf_xrpc_client_free (client);
  g_free (url);
  g_free (base);
  am_fake_server_free (server);
}

static void
test_drip_feed_hits_deadline (void)
{
  raw_deadline_fails_as_network (AM_FAKE_RAW_DRIP);
}

static void
test_unresponsive_server_times_out (void)
{
  raw_deadline_fails_as_network (AM_FAKE_RAW_HANG);
}

/* -- TLS (Python: Parsing.test_did_web_with_port, ErrorClasses.test_tls_failure_is_lasting) -- */

typedef struct
{
  gchar *dir;
  gchar *cert;
  gchar *key;
} TlsPair;

static gboolean
tls_pair_new (TlsPair *pair, const gchar *san)
{
  pair->dir = g_dir_make_tmp ("am-atproto-tls-XXXXXX", NULL);
  pair->cert = g_build_filename (pair->dir, "cert.pem", NULL);
  pair->key = g_build_filename (pair->dir, "key.pem", NULL);
  return am_test_make_certificate (pair->cert, pair->key, san);
}

static void
tls_pair_clear (TlsPair *pair)
{
  g_unlink (pair->cert);
  g_unlink (pair->key);
  g_rmdir (pair->dir);
  g_free (pair->dir);
  g_free (pair->cert);
  g_free (pair->key);
}

/* The DID document is set after the server is up, because its id carries the port. */
static void
handle_did_document (const AmFakeRequest *request, AmFakeReply *reply, gpointer user_data)
{
  (void) request;
  reply->status = 200;
  reply->body = g_strdup (*(gchar **) user_data);
}

static void
test_did_web_with_port (void)
{
  TlsPair pair;
  gchar *document = NULL;
  AmFakeServer *server;
  AmAtprotoClient *client;
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;
  gchar *base;
  gchar *did;

  if (!tls_pair_new (&pair, "IP:127.0.0.1"))
    {
    g_test_skip ("needs openssl to make the test certificate");
    return;
  }
  server = am_fake_server_new_tls (handle_did_document, &document, pair.cert, pair.key);
  base = am_fake_server_url (server);
  /* did:web:HOST%3APORT, as Python's test: the port is part of the identifier. */
  did = g_strdup_printf ("did:web:127.0.0.1%%3A%u", am_fake_server_port (server));
  document = g_strdup_printf ("{\"id\":\"%s\",\"alsoKnownAs\":[\"at://alice.test\"],\"service\":[" \
    "{\"id\":\"#atproto_pds\",\"type\":\"AtprotoPersonalDataServer\",\"serviceEndpoint\":\"https://pds.test/\"}]}", did);
  wf_did_cache_clear ();
  client = am_atproto_client_new (base, NULL, pair.cert);

  g_assert_true (am_atproto_resolve_did (client, did, &got, &error));
  g_assert_no_error (error);
  g_assert_cmpstr (got.did, ==, did);
  am_atproto_identity_clear (&got);
  am_atproto_client_free (client);
  g_free (document);
  g_free (did);
  g_free (base);
  am_fake_server_free (server);
  tls_pair_clear (&pair);
}

/* The server's certificate is not the one the client trusts, so the handshake fails.
 * That is a lasting problem (ProfileError), and nothing reaches the server. Two
 * throwaway certificates keep the host's trust store out of it. */
static void
test_tls_failure_is_lasting (void)
{
  TlsPair served;
  TlsPair trusted;
  AmFakeServer *server;
  AmAtprotoClient *client;
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;
  gchar *base;

  if (!tls_pair_new (&served, "IP:127.0.0.1") || !tls_pair_new (&trusted, "IP:127.0.0.1"))
    {
      g_test_skip ("needs openssl to make the test certificate");
      return;
    }
  server = am_fake_server_new_tls (NULL, NULL, served.cert, served.key);
  base = am_fake_server_url (server);
  wf_did_cache_clear ();
  client = am_atproto_client_new (base, NULL, trusted.cert);

  g_assert_false (am_atproto_resolve_did (client, DID, &got, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_PROFILE);
  g_assert_false (am_atproto_error_is_temporary (error));
  g_clear_error (&error);
  g_assert_cmpuint (am_fake_server_count (server), ==, 0);
  am_atproto_client_free (client);
  g_free (base);
  am_fake_server_free (server);
  tls_pair_clear (&served);
  tls_pair_clear (&trusted);
}

/* The directory's own refusals (Python: Transport.test_lasting_statuses_carry_xrpc_error
 * for 400 and 404, and ErrorClasses.test_status_errors for 404). The DID lookup is the
 * one entry point where a 400 or 404 reaches the caller as a transport refusal; a
 * profile reads a 400 or 404 as "no record". The XRPC error name is not kept for a DID
 * lookup, only the status. */
static void
test_lasting_statuses_from_the_directory_are_xrpc_errors (Fixture *f, gconstpointer unused)
{
  static const guint codes[] = { 400, 404 };
  guint i;

  (void) unused;
  for (i = 0; i < G_N_ELEMENTS (codes); i++)
    {
      AmAtprotoIdentity got = { NULL, NULL, NULL };
      GError *error = NULL;
      gchar *expected = g_strdup_printf ("HTTP %u", codes[i]);

      route_set (f, PLC_PATH, codes[i], "{\"error\":\"SomeError\",\"message\":\"m\"}");
      wf_did_cache_clear ();
      g_assert_false (am_atproto_resolve_did (f->client, DID, &got, &error));
      g_assert_error (error, AM_ERROR, AM_ERROR_XRPC);
      g_assert_nonnull (strstr (error->message, expected));
      g_assert_false (am_atproto_error_is_temporary (error));
      g_clear_error (&error);
      am_atproto_identity_clear (&got);
      g_free (expected);
    }
}

/* -- handle resolution, through libwolfram's DNS and XRPC seams ----------------- */

static void
test_handle_both_ways (Fixture *f, gconstpointer unused)
{
  AmAtprotoClient *client;
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  f->dns.status = WF_OK;
  f->dns.did = DID;
  f->well_known = DID;
  wire_seams_on (f);
  client = wire_client_new (f, "https://public.api.bsky.app");
  ASSERT_OK (am_atproto_resolve (client, "@alice.test", &got, &error), error);
  g_assert_cmpstr (got.did, ==, DID);
  g_assert_cmpstr (got.handle, ==, "alice.test");
  g_assert_cmpstr (got.pds, ==, "https://pds.test");
  g_assert_true (wire_seen (f, "/.well-known/atproto-did"));
  am_atproto_identity_clear (&got);
  am_atproto_client_free (client);
}

static void
test_handle_not_claimed_by_did (Fixture *f, gconstpointer unused)
{
  AmAtprotoClient *client;
  AmAtprotoIdentity got = { NULL, NULL, NULL };
  GError *error = NULL;

  (void) unused;
  f->dns.status = WF_OK;
  f->dns.did = DID;
  f->doc_override = "{\"id\":\"" DID "\",\"alsoKnownAs\":[\"at://bob.test\"],\"service\":["
    "{\"id\":\"#atproto_pds\",\"type\":\"AtprotoPersonalDataServer\",\"serviceEndpoint\":\"https://pds.test\"}]}";
  wire_seams_on (f);
  client = wire_client_new (f, "https://public.api.bsky.app");
  g_assert_false (am_atproto_resolve (client, "alice.test", &got, &error));
  ASSERT_ERROR (error, AM_ERROR_PROFILE);
  am_atproto_identity_clear (&got);
  am_atproto_client_free (client);
}

static void
test_dns_only_handle_falls_back_to_resolver (Fixture *f, gconstpointer unused)
{
  AmAtprotoClient *client;
  GError *error = NULL;
  gchar *did;

  (void) unused;
  f->dns.status = WF_ERR_NOT_FOUND;
  f->resolver_body = "{\"did\":\"" DID "\"}";
  wire_seams_on (f);
  client = wire_client_new (f, "https://public.api.bsky.app");
  did = am_atproto_resolve_handle (client, "alice.test", &error);
  g_assert_no_error (error);
  g_assert_cmpstr (did, ==, DID);
  g_assert_true (wire_seen (f, "/.well-known/atproto-did"));
  g_assert_true (wire_seen (f, "/xrpc/com.atproto.identity.resolveHandle?handle=alice.test"));
  g_free (did);
  am_atproto_client_free (client);
}

static void
test_well_known_with_junk_falls_back (Fixture *f, gconstpointer unused)
{
  AmAtprotoClient *client;
  GError *error = NULL;
  gchar *did;

  (void) unused;
  f->dns.status = WF_ERR_NOT_FOUND;
  f->well_known = "<html>parked domain</html>";
  f->resolver_body = "{\"did\":\"" DID "\"}";
  wire_seams_on (f);
  client = wire_client_new (f, "https://public.api.bsky.app");
  did = am_atproto_resolve_handle (client, "alice.test", &error);
  g_assert_no_error (error);
  g_assert_cmpstr (did, ==, DID);
  g_assert_true (wire_seen (f, "/.well-known/atproto-did"));
  g_assert_true (wire_seen (f, "/xrpc/com.atproto.identity.resolveHandle?handle=alice.test"));
  g_free (did);
  am_atproto_client_free (client);
}

static void
test_resolver_returning_junk (Fixture *f, gconstpointer unused)
{
  AmAtprotoClient *client;
  GError *error = NULL;

  (void) unused;
  f->dns.status = WF_ERR_NOT_FOUND;
  f->resolver_body = "{\"did\":\"not-a-did\"}";
  wire_seams_on (f);
  client = wire_client_new (f, "https://public.api.bsky.app");
  g_assert_null (am_atproto_resolve_handle (client, "alice.test", &error));
  ASSERT_ERROR (error, AM_ERROR_PROFILE);
  g_assert_true (wire_seen (f, "/xrpc/com.atproto.identity.resolveHandle?handle=alice.test"));
  am_atproto_client_free (client);
}

static void
test_no_resolver_means_well_known_only (Fixture *f, gconstpointer unused)
{
  AmAtprotoClient *client;
  GError *error = NULL;

  (void) unused;
  wire_seams_on (f);
  client = wire_client_new (f, NULL);
  g_assert_null (am_atproto_resolve_handle (client, "alice.test", &error));
  ASSERT_ERROR (error, AM_ERROR_PROFILE);
  g_assert_cmpuint (f->seen->len, ==, 1);
  g_assert_true (wire_seen (f, "/.well-known/atproto-did"));
  am_atproto_client_free (client);
}

/* libwolfram's c-ares path maps NXDOMAIN and NODATA to WF_ERR_NOT_FOUND; the DNS TXT
 * seam supplies that status so no real lookup is made. */
static void
test_unknown_host_is_lasting (Fixture *f, gconstpointer unused)
{
  AmAtprotoClient *client;
  GError *error = NULL;

  (void) unused;
  wire_seams_on (f);
  client = wire_client_new (f, NULL);
  g_assert_null (am_atproto_resolve_handle (client, "alice.test", &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_PROFILE);
  g_assert_false (am_atproto_error_is_temporary (error));
  g_clear_error (&error);
  am_atproto_client_free (client);
}

/* The DNS TXT seam supplies the statuses libwolfram returns for a temporary DNS
 * failure (EAI_AGAIN, timeouts): both are temporary network errors in C. */
static void
test_offline_kinds_are_temporary (Fixture *f, gconstpointer unused)
{
  const wf_status statuses[] = { WF_ERR_NETWORK, WF_ERR_TIMEOUT };
  guint i;

  (void) unused;
  wire_seams_on (f);
  for (i = 0; i < G_N_ELEMENTS (statuses); i++)
    {
      AmAtprotoClient *client;
      GError *error = NULL;

      f->dns.status = statuses[i];
      client = wire_client_new (f, NULL);
      g_assert_null (am_atproto_resolve_handle (client, "alice.test", &error));
      g_assert_error (error, AM_ERROR, AM_ERROR_NETWORK);
      g_assert_true (am_atproto_error_is_temporary (error));
      g_clear_error (&error);
      am_atproto_client_free (client);
    }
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
  ADD ("document/web-url-joins-site-and-path", test_document_web_url_joins_site_and_path);
  ADD ("document/without-site-has-no-web-url", test_document_without_site_has_no_web_url);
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
  ADD ("transport/lasting-400-and-404-xrpc-error", test_lasting_statuses_from_the_directory_are_xrpc_errors);
  ADD ("handle/both-ways", test_handle_both_ways);
  ADD ("handle/not-claimed-by-did", test_handle_not_claimed_by_did);
  ADD ("handle/dns-only-falls-back-to-resolver", test_dns_only_handle_falls_back_to_resolver);
  ADD ("handle/well-known-junk-falls-back", test_well_known_with_junk_falls_back);
  ADD ("handle/resolver-returning-junk", test_resolver_returning_junk);
  ADD ("handle/no-resolver-is-well-known-only", test_no_resolver_means_well_known_only);
  ADD ("handle/unknown-host-is-lasting", test_unknown_host_is_lasting);
  ADD ("handle/offline-kinds-are-temporary", test_offline_kinds_are_temporary);
#undef ADD
  g_test_add_func ("/atproto/cid/check", test_cid_check);
  g_test_add_func ("/atproto/transport/truncated-body-temporary", test_truncated_body_is_temporary);
  g_test_add_func ("/atproto/transport/drip-feed-hits-deadline", test_drip_feed_hits_deadline);
  g_test_add_func ("/atproto/transport/unresponsive-server-times-out", test_unresponsive_server_times_out);
  g_test_add_func ("/atproto/tls/did-web-with-port", test_did_web_with_port);
  g_test_add_func ("/atproto/tls/failure-is-lasting", test_tls_failure_is_lasting);
  return g_test_run ();
}
