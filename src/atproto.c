#include "atproto.h"

#include <string.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include <wolfram/identity.h>
#include <wolfram/repo/cid.h>
#include <wolfram/syntax.h>
#include <wolfram/xrpc.h>

#include "links.h"

#define LOOKUP_MAX_BYTES 4096
#define HTTP_DEADLINE_MS (AM_ATPROTO_DEADLINE * 1000L)
#define PROFILE_COLLECTION "app.bsky.actor.profile"
#define DOCUMENT_COLLECTION "site.standard.document"
#define PUBLICATION_COLLECTION "site.standard.publication"

struct _AmAtprotoClient
{
  gchar *plc_url;
  gchar *resolver_url;   /* NULL: no resolveHandle fallback */
  gchar *ca_file;        /* NULL: the system trust store */
};

/* The HTTP status and XRPC error name of a refused call (Python's XrpcError). */
typedef struct
{
  long status;           /* 0 unless the server refused the call */
  gchar *name;           /* XRPC error name, or NULL */
} Refusal;

static void
refusal_clear (Refusal *refusal)
{
  g_clear_pointer (&refusal->name, g_free);
  refusal->status = 0;
}

/* Python's TEMPORARY_HTTP: statuses that say "try again later". */
static gboolean
is_temporary_http (long status)
{
  return status == 408 || status == 425 || status == 429 || status == 500 ||
         status == 502 || status == 503 || status == 504;
}

static gboolean
is_offline (wf_status status)
{
  return status == WF_ERR_NETWORK || status == WF_ERR_TIMEOUT || status == WF_ERR_RATE_LIMIT;
}

static gchar *
base_url (const gchar *url)
{
  gchar *copy = g_strdup (url);
  gsize len = strlen (copy);

  while (len > 0 && copy[len - 1] == '/')
    copy[--len] = '\0';
  return copy;
}

AmAtprotoClient *
am_atproto_client_new (const gchar *plc_url, const gchar *resolver_url, const gchar *ca_file)
{
  AmAtprotoClient *client = g_new0 (AmAtprotoClient, 1);

  client->plc_url = base_url (plc_url);
  client->resolver_url = resolver_url != NULL && *resolver_url != '\0' ? base_url (resolver_url) : NULL;
  client->ca_file = g_strdup (ca_file);
  return client;
}

void
am_atproto_client_free (AmAtprotoClient *client)
{
  if (client == NULL)
    return;
  g_free (client->plc_url);
  g_free (client->resolver_url);
  g_free (client->ca_file);
  g_free (client);
}

void
am_atproto_identity_clear (AmAtprotoIdentity *identity)
{
  if (identity == NULL)
    return;
  g_clear_pointer (&identity->did, g_free);
  g_clear_pointer (&identity->handle, g_free);
  g_clear_pointer (&identity->pds, g_free);
}

void
am_atproto_profile_clear (AmAtprotoProfile *profile)
{
  if (profile == NULL)
    return;
  am_atproto_identity_clear (&profile->identity);
  g_clear_pointer (&profile->display_name, g_free);
  g_clear_pointer (&profile->avatar_cid, g_free);
  g_clear_pointer (&profile->avatar_mime, g_free);
}

/* Test seam: install an XRPC handler on every transport this module creates.
 * Pass NULL to restore real network I/O. Not for production use. */
static wf_xrpc_handler_fn test_xrpc_handler;
static void *test_xrpc_handler_data;

void
am_atproto_set_transport_handler_for_test (wf_xrpc_handler_fn fn, void *userdata)
{
  test_xrpc_handler = fn;
  test_xrpc_handler_data = userdata;
}

/* A libwolfram client used as the transport for one origin, set up as Python's Http:
 * https only for an https base, at most five redirects, a response size limit, the
 * whole-response deadline and the app's user agent. */
static wf_xrpc_client *
transport_new (const gchar *base, gsize max_bytes, const gchar *ca_file)
{
  wf_xrpc_client *client = wf_xrpc_client_new (base);

  if (client == NULL)
    return NULL;
  if (g_str_has_prefix (base, "https://"))
    wf_xrpc_client_set_https_only (client, 1);
  wf_xrpc_client_set_max_redirects (client, 5);
  wf_xrpc_client_set_max_response_bytes (client, max_bytes);
  wf_xrpc_client_set_total_timeout_ms (client, HTTP_DEADLINE_MS);
  if (ca_file != NULL)
    wf_xrpc_client_set_ca_bundle (client, ca_file);
  wf_xrpc_client_set_user_agent (client, AM_ATPROTO_USER_AGENT);
  if (test_xrpc_handler != NULL)
    wf_xrpc_set_handler (client, test_xrpc_handler, test_xrpc_handler_data);
  return client;
}

/* A transport failure (Python's Client._failure): offline and timeouts are temporary,
 * TLS is a lasting problem that must not be retried silently, the rest are lasting. */
static void
set_failure (GError **error, const gchar *what, wf_status status)
{
  if (is_offline (status))
    g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "%s: offline or the server did not answer", what);
  else if (status == WF_ERR_TLS)
    g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s: TLS failure", what);
  else
    g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s: request failed (wolfram status %d)", what, status);
}

/* A refusal by the server (Python's _status_error): temporary statuses are network
 * errors, the rest are XRPC errors. The status and error name are kept for the caller. */
static void
set_refusal (GError **error, const gchar *what, const wf_response *res, Refusal *refusal)
{
  gchar *name = NULL;
  gchar *message = NULL;

  (void) wf_xrpc_error (res, &name, &message);
  refusal->status = res->status;
  refusal->name = name != NULL ? g_strdup (name) : NULL;
  free (name);
  free (message);
  if (is_temporary_http (res->status))
    g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "%s: HTTP %ld: try again later", what, res->status);
  else
    g_set_error (error, AM_ERROR, AM_ERROR_XRPC, "%s: HTTP %ld%s%s", what, res->status,
                 refusal->name != NULL ? " " : "", refusal->name != NULL ? refusal->name : "");
}

/* One XRPC query against base (a PDS or the resolver), through libwolfram, which
 * builds the query string. Returns the body, or NULL with error set. A refusal also
 * fills refusal. */
static GBytes *
xrpc_query (const gchar *base, const gchar *ca_file, const gchar *nsid, const wf_xrpc_param *params,
            gsize n_params, gsize max_bytes, Refusal *refusal, GError **error)
{
  wf_xrpc_client *client = transport_new (base, max_bytes, ca_file);
  wf_response res;
  wf_status status;
  GBytes *body = NULL;
  gchar *what;

  what = g_strconcat (base, "/xrpc/", nsid, NULL);
  if (client == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s: no HTTP client", what);
      g_free (what);
      return NULL;
    }
  memset (&res, 0, sizeof res);
  status = wf_xrpc_query_params (client, nsid, params, n_params, &res);
  if (status == WF_OK && res.status >= 200 && res.status < 300)
    body = g_bytes_new (res.body, res.body_len);
  else if (status == WF_OK || status == WF_ERR_HTTP)
    set_refusal (error, what, &res, refusal);
  else
    set_failure (error, what, status);
  wf_response_free (&res);
  wf_xrpc_client_free (client);
  g_free (what);
  return body;
}

static gboolean
is_blank (const gchar *text)
{
  for (; *text != '\0'; text++)
    if (!g_ascii_isspace (*text))
      return FALSE;
  return TRUE;
}

/* Parse text as a JSON object. The object belongs to the parser, so keep the parser
 * alive while using it (Client.json_request, resolve_did). */
static JsonObject *
parse_object (JsonParser *parser, const gchar *text, gsize len, const gchar *what, GError **error)
{
  JsonNode *root;

  if (!json_parser_load_from_data (parser, text, (gssize) len, NULL))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s: invalid JSON", what);
      return NULL;
    }
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s: expected a JSON object", what);
      return NULL;
    }
  return json_node_get_object (root);
}

/* The node of a member, or NULL when the object has no such member. Every type check
 * on a member goes through here, so the JSON_NODE_HOLDS_* macros never see a NULL node
 * (json-glib 1.10 asserts on that). A JSON null member is a node, not NULL, and fails
 * the type checks, which is the same as absence. */
static JsonNode *
member_node (JsonObject *object, const gchar *name)
{
  if (object == NULL || !json_object_has_member (object, name))
    return NULL;
  return json_object_get_member (object, name);
}

static const gchar *
member_string (JsonObject *object, const gchar *name)
{
  JsonNode *node = member_node (object, name);

  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) || json_node_get_value_type (node) != G_TYPE_STRING)
    return NULL;
  return json_node_get_string (node);
}

static gboolean
member_true (JsonObject *object, const gchar *name)
{
  JsonNode *node = member_node (object, name);

  return node != NULL && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_BOOLEAN &&
         json_node_get_boolean (node);
}

/* The object held by a member, or NULL when the member is absent, null or not an object. */
static JsonObject *
member_object (JsonObject *object, const gchar *name)
{
  JsonNode *node = member_node (object, name);

  return node != NULL && JSON_NODE_HOLDS_OBJECT (node) ? json_node_get_object (node) : NULL;
}

/* The CID shape Python's CID_RE accepts: "b" then at least eight base32 characters. */
static gboolean
cid_shape (const gchar *cid)
{
  gsize i, len;

  if (cid == NULL || cid[0] != 'b')
    return FALSE;
  len = strlen (cid);
  if (len < 9)
    return FALSE;
  for (i = 1; i < len; i++)
    if (!((cid[i] >= 'a' && cid[i] <= 'z') || (cid[i] >= '2' && cid[i] <= '7')))
      return FALSE;
  return TRUE;
}

/* did:plc (strict) or did:web, as Python's did_is_supported. */
static gboolean
did_supported (const gchar *did)
{
  if (did == NULL)
    return FALSE;
  if (g_str_has_prefix (did, "did:plc:"))
    return wf_syntax_did_plc_is_valid (did) != 0;
  if (g_str_has_prefix (did, "did:web:"))
    return wf_syntax_did_is_valid (did) != 0;
  return FALSE;
}

/* The DID document from the PLC directory or did:web host, as raw JSON (new string).
 * Python's _lookup_did and _wire_did_document. */
static gchar *
did_document (AmAtprotoClient *client, const gchar *did, GError **error)
{
  wf_xrpc_client *transport;
  char *raw = NULL;
  long http = 0;
  wf_status status;

  if (wf_did_set_plc_directory (client->plc_url) != WF_OK)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "PLC directory %s is not usable", client->plc_url);
      return NULL;
    }
  transport = transport_new (client->plc_url, AM_ATPROTO_MAX_JSON_BYTES, client->ca_file);
  if (transport == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s: no HTTP client", did);
      return NULL;
    }
  status = wf_did_resolve_raw_status (transport, did, &raw, &http);
  wf_xrpc_client_free (transport);
  if (status == WF_OK && raw != NULL)
    {
      gchar *document = g_strdup (raw);

      free (raw);
      return document;
    }
  free (raw);
  if (status == WF_ERR_HTTP && http == 410)
    g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s has been deleted (tombstoned in the PLC directory)", did);
  else if (status == WF_ERR_HTTP && is_temporary_http (http))
    g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "%s: DID lookup refused with HTTP %ld: try again later", did, http);
  else if (status == WF_ERR_HTTP)
    g_set_error (error, AM_ERROR, AM_ERROR_XRPC, "%s: DID lookup refused with HTTP %ld", did, http);
  else if (is_offline (status))
    g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "%s: DID lookup failed: offline or the server did not answer", did);
  else
    g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s: DID lookup failed (wolfram status %d)", did, status);
  return NULL;
}

/* The DID that libwolfram's handle resolution (DNS TXT, then the well-known file)
 * finds, asked of the resolver when one is set, else of the PLC directory. */
static gchar *
wire_handle (AmAtprotoClient *client, const gchar *handle, GError **error)
{
  const gchar *base = client->resolver_url != NULL ? client->resolver_url : client->plc_url;
  wf_xrpc_client *transport = transport_new (base, LOOKUP_MAX_BYTES, client->ca_file);
  char *did = NULL;
  wf_status status;

  if (transport == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s: no HTTP client", handle);
      return NULL;
    }
  status = wf_handle_resolve (transport, handle, &did);
  wf_xrpc_client_free (transport);
  if (status == WF_OK && did != NULL)
    {
      gchar *result = g_strdup (did);

      free (did);
      return result;
    }
  free (did);
  if (is_offline (status))
    g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "%s: handle lookup failed: offline", handle);
  else
    g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s: handle lookup failed (wolfram status %d)", handle, status);
  return NULL;
}

/* The resolveHandle fallback on the resolver (Python's resolve_handle). */
static gchar *
resolver_handle (AmAtprotoClient *client, const gchar *handle, GError **error)
{
  wf_xrpc_param params[1] = { { "handle", handle } };
  Refusal refusal = { 0, NULL };
  JsonParser *parser;
  JsonObject *object;
  GBytes *body;
  const gchar *did;
  gchar *result = NULL;
  gsize len = 0;
  const gchar *data = NULL;

  body = xrpc_query (client->resolver_url, client->ca_file, "com.atproto.identity.resolveHandle", params, 1,
                     AM_ATPROTO_MAX_JSON_BYTES, &refusal, error);
  refusal_clear (&refusal);
  if (body == NULL)
    return NULL;
  parser = json_parser_new ();
  data = g_bytes_get_data (body, &len);
  object = parse_object (parser, data, len, handle, error);
  if (object != NULL)
    {
      did = member_string (object, "did");
      result = g_strdup (did != NULL ? did : "");
    }
  g_object_unref (parser);
  g_bytes_unref (body);
  return result;
}

/* Resolve a handle to a DID, DNS and well-known first, then the resolver (resolve_handle).
 * Only the DID is kept; the caller must check that the DID document claims the handle. */
gchar *
am_atproto_resolve_handle (AmAtprotoClient *client, const gchar *handle, GError **error)
{
  gchar *name = g_ascii_strdown (handle + strspn (handle, "@"), -1);
  gchar *did = NULL;
  GError *wire = NULL;

  if (!wf_syntax_handle_is_valid (name))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "not a valid handle: %s", handle);
      g_free (name);
      return NULL;
    }
  did = wire_handle (client, name, &wire);
  if (did != NULL && !did_supported (did))
    {
      g_clear_pointer (&did, g_free);
      g_clear_error (&wire);
      g_set_error (&wire, AM_ERROR, AM_ERROR_PROFILE, "%s: lookup did not return a DID", name);
    }
  if (did == NULL)
    {
      if (client->resolver_url == NULL)
        {
          g_propagate_error (error, wire);
          g_free (name);
          return NULL;
        }
      g_clear_error (&wire);
      did = resolver_handle (client, name, error);
      if (did == NULL)
        {
          g_free (name);
          return NULL;
        }
    }
  g_clear_error (&wire);
  if (!did_supported (did))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s did not resolve to a DID", name);
      g_clear_pointer (&did, g_free);
    }
  g_free (name);
  return did;
}

/* The handle the DID document claims: the first valid at:// alsoKnownAs (Python's _doc_handle). */
static gchar *
doc_handle (JsonObject *doc)
{
  JsonNode *node = member_node (doc, "alsoKnownAs");
  JsonArray *list;
  guint i;

  if (node == NULL || !JSON_NODE_HOLDS_ARRAY (node))
    return NULL;
  list = json_node_get_array (node);
  for (i = 0; i < json_array_get_length (list); i++)
    {
      JsonNode *item = json_array_get_element (list, i);
      gchar *handle;

      if (item == NULL || !JSON_NODE_HOLDS_VALUE (item) || json_node_get_value_type (item) != G_TYPE_STRING)
        continue;
      if (!g_str_has_prefix (json_node_get_string (item), "at://"))
        continue;
      handle = g_ascii_strdown (json_node_get_string (item) + strlen ("at://"), -1);
      if (wf_syntax_handle_is_valid (handle))
        return handle;
      g_free (handle);
    }
  return NULL;
}

/* The HTTPS PDS endpoint of a DID, from libwolfram's service lookup (Python's _doc_pds). */
static gchar *
pds_endpoint (AmAtprotoClient *client, const gchar *did, GError **error)
{
  wf_xrpc_client *transport = transport_new (client->plc_url, LOOKUP_MAX_BYTES, client->ca_file);
  char *endpoint = NULL;
  wf_status status;
  gchar *pds = NULL;

  if (transport == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s: no HTTP client", did);
      return NULL;
    }
  status = wf_did_resolve_service_by_id (transport, did, "#atproto_pds", "AtprotoPersonalDataServer", &endpoint);
  wf_xrpc_client_free (transport);
  if (status == WF_OK && endpoint != NULL && g_str_has_prefix (endpoint, "https://"))
    pds = base_url (endpoint);
  free (endpoint);
  if (pds == NULL)
    {
      if (is_offline (status))
        g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "%s: DID lookup failed: offline", did);
      else
        g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s has no HTTPS PDS endpoint", did);
    }
  return pds;
}

gboolean
am_atproto_resolve_did (AmAtprotoClient *client, const gchar *did, AmAtprotoIdentity *identity, GError **error)
{
  JsonParser *parser;
  JsonObject *doc;
  gchar *raw;
  gchar *handle = NULL;
  gchar *pds = NULL;
  const gchar *id;
  gboolean ok = FALSE;

  if (!did_supported (did))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "not a supported DID: %s", did);
      return FALSE;
    }
  raw = did_document (client, did, error);
  if (raw == NULL)
    return FALSE;
  parser = json_parser_new ();
  doc = parse_object (parser, raw, strlen (raw), "DID document", error);
  if (doc != NULL)
    {
      id = member_string (doc, "id");
      if (id == NULL || strcmp (id, did) != 0)
        g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "DID document id does not match %s", did);
      else
        {
          handle = doc_handle (doc);
          pds = pds_endpoint (client, did, error);
          if (pds != NULL)
            {
              identity->did = g_strdup (did);
              identity->handle = handle;
              identity->pds = pds;
              handle = NULL;
              pds = NULL;
              ok = TRUE;
            }
        }
    }
  g_object_unref (parser);
  g_free (handle);
  g_free (pds);
  g_free (raw);
  return ok;
}

/* Resolve a handle or DID, DID first (resolve). A handle must be claimed by its DID document. */
gboolean
am_atproto_resolve (AmAtprotoClient *client, const gchar *actor, AmAtprotoIdentity *identity, GError **error)
{
  gchar *copy = g_strdup (actor);
  gchar *name = g_strstrip (copy);
  AmAtprotoIdentity found = { NULL, NULL, NULL };
  gboolean ok = FALSE;

  name += strspn (name, "@");
  if (g_str_has_prefix (name, "did:"))
    ok = am_atproto_resolve_did (client, name, identity, error);
  else
    {
      gchar *did = am_atproto_resolve_handle (client, name, error);

      if (did != NULL)
        {
          gchar *lower = g_ascii_strdown (name, -1);

          if (am_atproto_resolve_did (client, did, &found, error))
            {
              if (found.handle != NULL && strcmp (found.handle, lower) == 0)
                {
                  *identity = found;
                  memset (&found, 0, sizeof found);
                  ok = TRUE;
                }
              else
                g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s does not claim the handle %s", did, name);
            }
          am_atproto_identity_clear (&found);
          g_free (lower);
          g_free (did);
        }
    }
  g_free (copy);
  return ok;
}

gchar *
am_atproto_verified_handle (AmAtprotoClient *client, const AmAtprotoIdentity *identity)
{
  GError *error = NULL;
  gchar *did;
  gchar *verified = NULL;

  if (identity->handle == NULL)
    return NULL;
  did = am_atproto_resolve_handle (client, identity->handle, &error);
  if (did != NULL && strcmp (did, identity->did) == 0)
    verified = g_strdup (identity->handle);
  g_free (did);
  g_clear_error (&error);
  return verified;
}

gboolean
am_atproto_error_is_temporary (const GError *error)
{
  if (error == NULL || error->domain != AM_ERROR)
    return FALSE;
  return error->code == AM_ERROR_TEMPORARY || error->code == AM_ERROR_NETWORK ||
         error->code == AM_ERROR_ACCOUNT_INACTIVE;
}

/* A blob reference's CID and MIME type, as Python's _blob_ref: the CID is kept only
 * if it has the CID shape. Both are new strings, or NULL. */
static void
blob_ref (JsonObject *value, gchar **cid, gchar **mime)
{
  JsonObject *blob = member_object (value, "avatar");
  JsonObject *ref;
  const gchar *link = NULL;
  const gchar *mime_type;

  *cid = NULL;
  *mime = NULL;
  if (blob == NULL)
    return;
  mime_type = member_string (blob, "mimeType");
  ref = member_object (blob, "ref");
  if (ref != NULL)
    link = member_string (ref, "$link");
  else
    link = member_string (blob, "cid");
  if (cid_shape (link))
    {
      *cid = g_strdup (link);
      *mime = mime_type != NULL ? g_strdup (mime_type) : NULL;
    }
}

/* Whether the PDS says the repo is active (Python's _require_active). A refusal that is
 * not temporary means the repo cannot be confirmed active; a transport or temporary
 * failure is passed on as it is. */
static gboolean
require_active (AmAtprotoClient *client, const AmAtprotoIdentity *ident, GError **error)
{
  wf_xrpc_param params[1] = { { "did", ident->did } };
  Refusal refusal = { 0, NULL };
  GError *local = NULL;
  JsonParser *parser;
  JsonObject *object;
  GBytes *body;
  const gchar *status;
  const gchar *data = NULL;
  gsize len = 0;
  gboolean ok = FALSE;

  body = xrpc_query (ident->pds, client->ca_file, "com.atproto.sync.getRepoStatus", params, 1,
                     AM_ATPROTO_MAX_JSON_BYTES, &refusal, &local);
  if (body == NULL)
    {
      if (refusal.status != 0 && !is_temporary_http (refusal.status))
        {
          if (g_strcmp0 (refusal.name, "RepoNotFound") == 0)
            g_set_error (error, AM_ERROR, AM_ERROR_ACCOUNT_INACTIVE,
                         "%s does not host %s (migrating?)", ident->pds, ident->did);
          else
            g_set_error (error, AM_ERROR, AM_ERROR_ACCOUNT_INACTIVE,
                         "cannot confirm %s is active: %s", ident->did, local->message);
        }
      else
        {
          g_propagate_error (error, local);
          local = NULL;   /* the error now belongs to the caller */
        }
      g_clear_error (&local);
      refusal_clear (&refusal);
      return FALSE;
    }
  parser = json_parser_new ();
  data = g_bytes_get_data (body, &len);
  object = parse_object (parser, data, len, ident->did, error);
  if (object != NULL)
    {
      status = member_string (object, "status");
      if (member_true (object, "active"))
        ok = TRUE;
      else
        g_set_error (error, AM_ERROR, AM_ERROR_ACCOUNT_INACTIVE, "account %s is %s", ident->did,
                     status != NULL ? status : "inactive");
    }
  g_object_unref (parser);
  g_bytes_unref (body);
  return ok;
}

gboolean
am_atproto_profile (AmAtprotoClient *client, const AmAtprotoIdentity *identity, AmAtprotoProfile *profile,
                    GError **error)
{
  wf_xrpc_param params[3] = { { "repo", identity->did }, { "collection", PROFILE_COLLECTION }, { "rkey", "self" } };
  Refusal refusal = { 0, NULL };
  GError *local = NULL;
  JsonParser *parser;
  JsonObject *object = NULL;
  JsonObject *value = NULL;
  GBytes *body;
  const gchar *name;
  gchar *cid = NULL;
  gchar *mime = NULL;
  gsize len = 0;
  const gchar *data = NULL;
  gboolean ok = FALSE;

  body = xrpc_query (identity->pds, client->ca_file, "com.atproto.repo.getRecord", params, 3,
                     AM_ATPROTO_MAX_JSON_BYTES, &refusal, &local);
  parser = json_parser_new ();
  if (body == NULL)
    {
      /* A PDS answers "could not locate record" alike for a missing profile, a
       * deactivated account and a repo it no longer hosts: only a confirmed-active
       * repo means "this person has no profile". */
      if (refusal.status != 400 && refusal.status != 404)
        {
          g_propagate_error (error, local);
          local = NULL;   /* the error now belongs to the caller */
          refusal_clear (&refusal);
          g_object_unref (parser);
          return FALSE;
        }
      g_clear_error (&local);
      refusal_clear (&refusal);
      if (!require_active (client, identity, error))
        {
          g_object_unref (parser);
          return FALSE;
        }
    }
  else
    {
      data = g_bytes_get_data (body, &len);
      object = parse_object (parser, data, len, identity->did, error);
      if (object == NULL)
        {
          g_object_unref (parser);
          g_bytes_unref (body);
          return FALSE;
        }
      value = member_object (object, "value");
      g_bytes_unref (body);
    }

  name = value != NULL ? member_string (value, "displayName") : NULL;
  if (value != NULL)
    blob_ref (value, &cid, &mime);
  if (name != NULL && is_blank (name))
    name = NULL;

  profile->identity.did = g_strdup (identity->did);
  profile->identity.handle = identity->handle != NULL ? g_strdup (identity->handle) : NULL;
  profile->identity.pds = g_strdup (identity->pds);
  profile->display_name = name != NULL ? g_strdup (name) : NULL;
  profile->avatar_cid = cid;
  profile->avatar_mime = mime;
  ok = TRUE;
  g_object_unref (parser);
  return ok;
}

/* Check data against a blob CID. Only the raw sha2-256 form (bafkrei...) is judged; the
 * others pass, as Python's cid_matches. */
gboolean
am_atproto_cid_matches (const gchar *cid, const guint8 *data, gsize len)
{
  wf_cid computed;
  char *text;
  gboolean same;

  if (!cid_shape (cid))
    return FALSE;
  if (!g_str_has_prefix (cid, "bafkrei"))
    return TRUE;
  if (wf_cid_of_bytes (data != NULL ? data : (const guint8 *) "", len, &computed) != WF_OK)
    return FALSE;
  text = wf_cid_to_string (&computed);
  same = text != NULL && strcmp (text, cid) == 0;
  free (text);
  return same;
}

GBytes *
am_atproto_avatar (AmAtprotoClient *client, const AmAtprotoProfile *profile, GError **error)
{
  wf_xrpc_param params[2] = { { "did", profile->identity.did }, { "cid", profile->avatar_cid } };
  Refusal refusal = { 0, NULL };
  GError *local = NULL;
  GBytes *body;
  gsize len = 0;
  const guint8 *data;

  if (profile->avatar_cid == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "profile has no avatar");
      return NULL;
    }
  body = xrpc_query (profile->identity.pds, client->ca_file, "com.atproto.sync.getBlob", params, 2,
                     AM_ATPROTO_MAX_BLOB_BYTES, &refusal, &local);
  if (body == NULL)
    {
      if (g_strcmp0 (refusal.name, "RepoDeactivated") == 0 || g_strcmp0 (refusal.name, "RepoTakendown") == 0 ||
          g_strcmp0 (refusal.name, "RepoSuspended") == 0)
        g_set_error (error, AM_ERROR, AM_ERROR_ACCOUNT_INACTIVE, "account %s: %s", profile->identity.did,
                     refusal.name);
      else
        {
          g_propagate_error (error, local);
          local = NULL;   /* the error now belongs to the caller */
        }
      g_clear_error (&local);
      refusal_clear (&refusal);
      return NULL;
    }
  data = g_bytes_get_data (body, &len);
  if (!am_atproto_cid_matches (profile->avatar_cid, data, len))
    {
      g_bytes_unref (body);
      g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "avatar %s: downloaded data does not match its CID",
                   profile->avatar_cid);
      return NULL;
    }
  return body;
}

/* Read one record from the PDS of its repo and return its value. The parser owns the value:
 * the caller unrefs it. identity is already resolved and is the repo's own identity. */
static gboolean
fetch_record (AmAtprotoClient *client, const AmAtprotoIdentity *identity, const gchar *collection,
              const gchar *rkey, JsonParser **parser, JsonObject **value, GError **error)
{
  wf_xrpc_param params[3] = { { "repo", identity->did }, { "collection", collection }, { "rkey", rkey } };
  Refusal refusal = { 0, NULL };
  GError *local = NULL;
  GBytes *body;
  JsonObject *object;
  const gchar *data;
  gsize len = 0;

  body = xrpc_query (identity->pds, client->ca_file, "com.atproto.repo.getRecord", params, 3,
                     AM_ATPROTO_MAX_JSON_BYTES, &refusal, &local);
  if (body == NULL)
    {
      g_propagate_error (error, local);
      refusal_clear (&refusal);
      return FALSE;
    }
  *parser = json_parser_new ();
  data = g_bytes_get_data (body, &len);
  object = parse_object (*parser, data, len, identity->did, error);
  if (object == NULL)
    {
      g_bytes_unref (body);
      g_object_unref (*parser);
      *parser = NULL;
      return FALSE;
    }
  *value = member_object (object, "value");
  g_bytes_unref (body);
  if (*value == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "record has no value");
      g_object_unref (*parser);
      *parser = NULL;
      return FALSE;
    }
  return TRUE;
}

gchar *
am_atproto_document_web_url (AmAtprotoClient *client, const AmAtprotoIdentity *identity, const gchar *uri,
                             GError **error)
{
  GError *local = NULL;
  AmAtprotoIdentity site_identity = { NULL, NULL, NULL };
  JsonParser *parser = NULL;
  JsonParser *site_parser = NULL;
  JsonObject *value = NULL;
  JsonObject *site_value = NULL;
  g_autofree gchar *authority = NULL;
  g_autofree gchar *collection = NULL;
  g_autofree gchar *rkey = NULL;
  g_autofree gchar *site_authority = NULL;
  g_autofree gchar *site_collection = NULL;
  g_autofree gchar *site_rkey = NULL;
  g_autofree gchar *base = NULL;
  g_autofree gchar *trimmed = NULL;
  const gchar *site;
  const gchar *path;
  gchar *result = NULL;
  size_t n;

  if (!am_links_parse_at_uri (uri, &authority, &collection, &rkey, error))
    return NULL;
  if (collection == NULL || strcmp (collection, DOCUMENT_COLLECTION) != 0 || rkey == NULL)
    return NULL;
  if (strcmp (authority, identity->did) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "document is not in the identity's repo");
      return NULL;
    }
  if (!fetch_record (client, identity, DOCUMENT_COLLECTION, rkey, &parser, &value, error))
    return NULL;

  site = member_string (value, "site");
  path = member_string (value, "path");
  if (site == NULL)
    goto out;
  if (g_str_has_prefix (site, "https://"))
    base = g_strdup (site);
  else if (am_links_parse_at_uri (site, &site_authority, &site_collection, &site_rkey, &local) &&
           site_collection != NULL && strcmp (site_collection, PUBLICATION_COLLECTION) == 0 &&
           site_rkey != NULL &&
           am_atproto_resolve_did (client, site_authority, &site_identity, &local) &&
           fetch_record (client, &site_identity, PUBLICATION_COLLECTION, site_rkey, &site_parser, &site_value,
                         &local))
    {
      /* A publication record names its web address in its url field. Any failure here
       * falls back to the record viewer, so it is not an error for the caller. */
      const gchar *url = member_string (site_value, "url");

      if (url != NULL && g_str_has_prefix (url, "https://"))
        base = g_strdup (url);
    }
  g_clear_error (&local);
  if (base == NULL)
    goto out;

  trimmed = g_strdup (base);
  n = strlen (trimmed);
  while (n > 0 && trimmed[n - 1] == '/')
    trimmed[--n] = '\0';
  if (path != NULL && path[0] != '\0')
    result = g_strdup_printf ("%s%s%s", trimmed, path[0] == '/' ? "" : "/", path);
  else
    result = g_strdup (trimmed);

out:
  if (site_parser != NULL)
    g_object_unref (site_parser);
  if (parser != NULL)
    g_object_unref (parser);
  am_atproto_identity_clear (&site_identity);
  return result;
}

/* The canonical web address of a standard.site document at an at:// URI, or NULL. Any
 * failure (not a document, the author cannot be resolved, the record is missing) returns
 * NULL with no error, so the caller opens the record viewer instead. */
gchar *
am_atproto_standard_site_url (AmAtprotoClient *client, const gchar *uri)
{
  AmAtprotoIdentity author = { NULL, NULL, NULL };
  GError *local = NULL;
  gchar *url = NULL;
  g_autofree gchar *authority = NULL;
  g_autofree gchar *collection = NULL;
  g_autofree gchar *rkey = NULL;

  if (!am_links_parse_at_uri (uri, &authority, &collection, &rkey, &local))
    {
      g_clear_error (&local);
      return NULL;
    }
  if (collection == NULL || strcmp (collection, DOCUMENT_COLLECTION) != 0)
    return NULL;
  if (am_atproto_resolve_did (client, authority, &author, &local))
    url = am_atproto_document_web_url (client, &author, uri, &local);
  g_clear_error (&local);
  am_atproto_identity_clear (&author);
  return url;
}
