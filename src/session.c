#include "session.h"

#include <string.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include <wolfram/agent.h>
#include <wolfram/moderation.h>
#include <wolfram/session.h>
#include <wolfram/xrpc.h>

#include "atproto.h"

#define RENEW_MARGIN 60  /* seconds: renew a token this close to its expiry */
#define REQUEST_HTTP_DEADLINE_MS (AM_ATPROTO_DEADLINE * 1000L)

struct _AmSession
{
  AmOAuthSession *oauth;     /* set for an OAuth session; the rest is then unused */
  gchar *did;
  gchar *handle;
  gchar *pds;
  AmKeyring *store;          /* not owned */
  gchar *ca_file;
  gchar *appview;
  gchar *password;           /* the app password, kept in the keyring as before */
  gchar *access;
  gchar *refresh;
  wf_session *wolfram;       /* the libwolfram session; owns its XRPC client */
};

static gboolean is_network (wf_status status);
static gboolean is_temporary_http (long http_status);
static gboolean renew (AmSession *session, GError **error);
static const gchar *secret_string (GVariant *secret, const gchar *key);

static AmSession *
session_new (const AmAtprotoIdentity *ident, AmKeyring *store, const gchar *ca_file,
             const gchar *appview)
{
  AmSession *session = g_new0 (AmSession, 1);

  session->did = g_strdup (ident->did);
  session->handle = g_strdup (ident->handle ? ident->handle : "");
  session->pds = g_strdup (ident->pds);
  session->store = store;
  session->ca_file = g_strdup (ca_file);
  session->appview = g_strdup (appview);
  session->wolfram = wf_session_new (ident->pds);
  if (session->ca_file != NULL)
    wf_xrpc_client_set_ca_bundle (session->wolfram->client, session->ca_file);
  /* As Python's Http: https only for an https base, at most five redirects,
   * the JSON size limit and the deadline. */
  if (g_str_has_prefix (ident->pds, "https://"))
    wf_xrpc_client_set_https_only (session->wolfram->client, 1);
  wf_xrpc_client_set_max_redirects (session->wolfram->client, 5);
  wf_xrpc_client_set_max_response_bytes (session->wolfram->client, AM_ATPROTO_MAX_JSON_BYTES);
  wf_xrpc_client_set_user_agent (session->wolfram->client, AM_ATPROTO_USER_AGENT);
  wf_xrpc_client_set_total_timeout_ms (session->wolfram->client, REQUEST_HTTP_DEADLINE_MS);
  return session;
}

static gboolean
is_network (wf_status status)
{
  return status == WF_ERR_NETWORK || status == WF_ERR_TIMEOUT || status == WF_ERR_RATE_LIMIT;
}

/* A response that says try again later, rather than refusing the request. */
static gboolean
is_temporary_http (long http_status)
{
  return http_status == 408 || http_status == 425 || http_status == 429 ||
         (http_status >= 500 && http_status <= 599);
}

/* Install the stored tokens on the libwolfram session without a network call
 * (wf_session_resume would refresh at once). The strings are malloc'd, as
 * wf_session_data expects. */
static void
install_tokens (AmSession *session)
{
  wf_session_data *data = &session->wolfram->data;

  free (data->access_jwt);
  free (data->refresh_jwt);
  free (data->did);
  free (data->handle);
  data->access_jwt = g_strdup (session->access);
  data->refresh_jwt = g_strdup (session->refresh);
  data->did = g_strdup (session->did);
  data->handle = g_strdup (session->handle);
  session->wolfram->has_session = 1;
  wf_xrpc_client_set_auth (session->wolfram->client, session->access);
}

/* Take the tokens libwolfram now holds (after a login or a refresh). */
static void
take_tokens (AmSession *session)
{
  wf_session_data *data = &session->wolfram->data;

  g_free (session->access);
  g_free (session->refresh);
  session->access = g_strdup (data->access_jwt ? data->access_jwt : "");
  session->refresh = g_strdup (data->refresh_jwt ? data->refresh_jwt : "");
}

static gboolean
save_tokens (AmSession *session, GError **error)
{
  GVariantBuilder builder;
  GVariant *secret;
  gboolean ok;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", "password", g_variant_new_string (session->password));
  g_variant_builder_add (&builder, "{sv}", "accessJwt", g_variant_new_string (session->access));
  g_variant_builder_add (&builder, "{sv}", "refreshJwt", g_variant_new_string (session->refresh));
  secret = g_variant_ref_sink (g_variant_builder_end (&builder));
  ok = am_keyring_save (session->store, session->did, secret, error);
  g_variant_unref (secret);
  return ok;
}

/* Create a session with the app password (createSession). The DID must be the
 * one asked for, as in Python. */
static gboolean
create_session (AmSession *session, GError **error)
{
  wf_status status = wf_session_login (session->wolfram, session->did, session->password);
  long http = wf_session_last_http_status (session->wolfram);
  const gchar *why = wf_session_last_xrpc_error (session->wolfram);

  if (status == WF_OK)
    {
      if (g_strcmp0 (session->wolfram->data.did, session->did) != 0)
        {
          g_set_error (error, AM_ERROR, AM_ERROR_AUTH, "the PDS signed in %s, not %s",
                       session->wolfram->data.did ? session->wolfram->data.did : "nobody",
                       session->did);
          return FALSE;
        }
      if (session->wolfram->data.access_jwt == NULL || session->wolfram->data.refresh_jwt == NULL)
        {
          g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "createSession returned no tokens");
          return FALSE;
        }
      take_tokens (session);
      return TRUE;
    }

  /* libwolfram maps a 401, and a 400 or 403 credential error such as
   * AuthFactorTokenRequired, to WF_ERR_AUTH; 429 to WF_ERR_RATE_LIMIT; and keeps
   * the HTTP status and XRPC error name readable on the session. */
  if (status == WF_ERR_AUTH)
    g_set_error (error, AM_ERROR, AM_ERROR_AUTH, "the PDS refused the app password%s%s",
                 why ? ": " : "", why ? why : "");
  else if (status == WF_ERR_RATE_LIMIT || is_network (status) ||
           (status == WF_ERR_HTTP && is_temporary_http (http)))
    {
      if (status == WF_ERR_HTTP)
        g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "createSession: the PDS is busy (HTTP %ld): try again later", http);
      else
        g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "createSession: offline, or the PDS is limiting logins");
    }
  else
    g_set_error (error, AM_ERROR, AM_ERROR_XRPC, "createSession failed (HTTP %ld%s%s)",
                 http, why ? ": " : "", why ? why : "");
  return FALSE;
}

AmSession *
am_session_login (const AmAtprotoIdentity *ident, AmKeyring *store, const gchar *password,
                  const gchar *ca_file, const gchar *appview, GError **error)
{
  AmSession *session = session_new (ident, store, ca_file, appview);

  session->password = g_strdup (password);
  if (!create_session (session, error) || !save_tokens (session, error))
    {
      am_session_free (session);
      return NULL;
    }
  return session;
}

/* The expiry of a JWT in seconds, or FALSE when it has none (or is not a JWT). */
static gboolean
jwt_expiry (const gchar *jwt, gdouble *expiry)
{
  gchar **parts;
  gchar *b64;
  gsize len = 0, i;
  guchar *raw;
  JsonParser *parser;
  gboolean found = FALSE;

  if (jwt == NULL)
    return FALSE;
  parts = g_strsplit (jwt, ".", -1);
  if (parts[0] == NULL || parts[1] == NULL)
    {
      g_strfreev (parts);
      return FALSE;
    }
  b64 = g_strdup (parts[1]);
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
  parser = json_parser_new ();
  if (json_parser_load_from_data (parser, (const gchar *) raw, (gssize) len, NULL) &&
      JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
    {
      JsonObject *claims = json_node_get_object (json_parser_get_root (parser));
      JsonNode *exp = json_object_has_member (claims, "exp") ? json_object_get_member (claims, "exp") : NULL;

      if (exp != NULL && JSON_NODE_HOLDS_VALUE (exp) &&
          (json_node_get_value_type (exp) == G_TYPE_INT64 || json_node_get_value_type (exp) == G_TYPE_DOUBLE))
        {
          *expiry = json_object_get_double_member (claims, "exp");
          found = TRUE;
        }
    }
  g_object_unref (parser);
  g_free (raw);
  g_free (b64);
  g_strfreev (parts);
  return found;
}

/* Renew when the access token is missing or about to expire (_access). */
static gboolean
ensure_access (AmSession *session, GError **error)
{
  gdouble expiry;

  if (session->access == NULL || *session->access == '\0')
    return renew (session, error);
  if (jwt_expiry (session->access, &expiry) &&
      expiry - (gdouble) (g_get_real_time () / G_USEC_PER_SEC) < RENEW_MARGIN)
    return renew (session, error);
  return TRUE;
}

/* Another process (the CLI or the daemon) may have rotated this account's tokens
 * since this session loaded them. The keyring holds the newest pair, so take it
 * before a refresh spends the refresh token. Returns TRUE when the refresh token
 * changed. A missing or unreadable entry keeps the tokens held here (wolfram#368,
 * atmosphere-desktop#40). */
static gboolean
adopt_stored_tokens (AmSession *session)
{
  GError *error = NULL;
  GVariant *secret;
  const gchar *access, *refresh;
  gboolean changed = FALSE;

  secret = am_keyring_load (session->store, session->did, &error);
  if (secret == NULL)
    {
      g_clear_error (&error);
      return FALSE;
    }
  refresh = secret_string (secret, "refreshJwt");
  access = secret_string (secret, "accessJwt");
  if (refresh != NULL && *refresh != '\0' && g_strcmp0 (refresh, session->refresh) != 0)
    {
      g_free (session->access);
      g_free (session->refresh);
      session->access = g_strdup (access ? access : "");
      session->refresh = g_strdup (refresh);
      changed = TRUE;
    }
  g_variant_unref (secret);
  return changed;
}

/* Refresh the tokens, or create a new session with the password when the refresh
 * token is dead (_renew). A network failure is not a reason to fall back.
 *
 * A refused refresh is retried once with the keyring's tokens, when another
 * process has rotated them in the meantime. Only then does the password sign-in
 * run, so a stale copy cannot replace the account's newer tokens (#40). */
static gboolean
renew (AmSession *session, GError **error)
{
  guint attempt;

  for (attempt = 0; attempt < 2; attempt++)
    {
      wf_status status;

      if (attempt == 0)
        adopt_stored_tokens (session);
      else if (!adopt_stored_tokens (session))
        break;
      if (session->refresh == NULL || *session->refresh == '\0')
        break;

      install_tokens (session);
      status = wf_session_refresh (session->wolfram);
      if (status == WF_OK)
        {
          take_tokens (session);
          return save_tokens (session, error);
        }
      /* WF_ERR_AUTH means libwolfram has dropped the session: the refresh token
       * is refused. Any other failure keeps the session and must not send the
       * password again. */
      if (status != WF_ERR_AUTH)
        {
          long http = wf_session_last_http_status (session->wolfram);
          const gchar *why = wf_session_last_xrpc_error (session->wolfram);

          if (status == WF_ERR_RATE_LIMIT || is_network (status) ||
              (status == WF_ERR_HTTP && is_temporary_http (http)))
            g_set_error (error, AM_ERROR, AM_ERROR_NETWORK,
                         "session refresh: offline, or the PDS is busy (HTTP %ld): try again later", http);
          else
            g_set_error (error, AM_ERROR, AM_ERROR_XRPC, "session refresh failed (HTTP %ld%s%s)",
                         http, why ? ": " : "", why ? why : "");
          return FALSE;
        }
    }
  if (session->password == NULL || *session->password == '\0')
    {
      g_set_error (error, AM_ERROR, AM_ERROR_AUTH, "not signed in as %s; run 'atmosphere-desktop login'",
                   session->did);
      return FALSE;
    }
  return create_session (session, error) && save_tokens (session, error);
}

static const gchar *
secret_string (GVariant *secret, const gchar *key)
{
  const gchar *value = NULL;

  g_variant_lookup (secret, key, "&s", &value);
  return value;
}

AmSession *
am_session_open (const AmAtprotoIdentity *ident, AmKeyring *store, const gchar *plc_url,
                 const gchar *ca_file, const gchar *appview, GError **error)
{
  GVariant *secret;
  GVariant *material;
  AmSession *session;
  const gchar *password, *access, *refresh;

  secret = am_keyring_load (store, ident->did, error);
  if (secret == NULL)
    {
      if (error == NULL || *error == NULL)
        g_set_error (error, AM_ERROR, AM_ERROR_AUTH, "not signed in as %s; run 'atmosphere-desktop login'",
                     ident->did);
      return NULL;
    }

  material = g_variant_lookup_value (secret, AM_OAUTH_SECRET_KEY, G_VARIANT_TYPE ("a{sv}"));
  if (material != NULL)
    {
      AmOAuthSession *oauth = am_oauth_session_open (ident, store, plc_url, ca_file, appview, material);

      g_variant_unref (material);
      g_variant_unref (secret);
      session = session_new (ident, store, ca_file, appview);
      session->oauth = oauth;
      return session;
    }

  password = secret_string (secret, "password");
  if (password == NULL || *password == '\0')
    {
      g_variant_unref (secret);
      g_set_error (error, AM_ERROR, AM_ERROR_AUTH, "not signed in as %s; run 'atmosphere-desktop login'",
                   ident->did);
      return NULL;
    }

  session = session_new (ident, store, ca_file, appview);
  session->password = g_strdup (password);
  access = secret_string (secret, "accessJwt");
  refresh = secret_string (secret, "refreshJwt");
  session->access = g_strdup (access ? access : "");
  session->refresh = g_strdup (refresh ? refresh : "");
  install_tokens (session);
  g_variant_unref (secret);
  return session;
}

gboolean
am_session_is_oauth (const AmSession *session)
{
  return session->oauth != NULL;
}

const gchar *
am_session_did (const AmSession *session)
{
  return session->oauth != NULL ? am_oauth_session_did (session->oauth) : session->did;
}

/* One XRPC request on the libwolfram session. The AppView is reached by the
 * atproto-proxy header on the client, set just before the call. */
static wf_status
perform (AmSession *session, const gchar *nsid, GVariant *params, GVariant *body,
         const AmCallOptions *options, wf_response *res)
{
  wf_xrpc_client *client = session->wolfram->client;
  gchar *json = NULL, *query = NULL;
  wf_status status;

  wf_xrpc_client_set_proxy (client, (options != NULL && options->appview) ? session->appview : NULL);
  if (options != NULL && options->data != NULL)
    {
      gsize len;
      gconstpointer data = g_bytes_get_data (options->data, &len);

      wf_xrpc_client_set_proxy (client, NULL);
      status = wf_xrpc_upload_blob (client, nsid, data, len,
                                    options->content_type ? options->content_type : "application/octet-stream",
                                    res);
    }
  else if (body != NULL || (options != NULL && options->procedure))
    {
      json = am_call_body_json (body);
      status = wf_xrpc_procedure (client, nsid, json, res);
    }
  else
    {
      query = am_call_query_string (params);
      status = wf_xrpc_query (client, nsid, query, res);
    }
  g_free (json);
  g_free (query);
  return status;
}

/* The code of an XRPC error reply, or NULL. Caller frees. */
static gchar *
error_code (wf_response *res)
{
  gchar *code = NULL, *message = NULL;

  wf_xrpc_error (res, &code, &message);
  g_free (message);
  return code;
}

GVariant *
am_session_call (AmSession *session, const gchar *nsid, GVariant *params, GVariant *body,
                 const AmCallOptions *options, GError **error)
{
  gchar *url;
  GVariant *result = NULL;
  gint attempt;

  if (session->oauth != NULL)
    return am_oauth_session_call (session->oauth, nsid, params, body, options, error);

  url = g_strconcat (session->pds, "/xrpc/", nsid, NULL);
  for (attempt = 0; attempt < 2; attempt++)
    {
      wf_response res;
      wf_status status;
      gchar *code = NULL;

      if (!ensure_access (session, error))
        break;
      install_tokens (session);

      memset (&res, 0, sizeof res);
      status = perform (session, nsid, params, body, options, &res);
      if (status == WF_OK)
        {
          result = am_call_reply ((const guint8 *) res.body, res.body_len, error);
          wf_response_free (&res);
          break;
        }

      if (status == WF_ERR_HTTP)
        code = error_code (&res);
      /* A 401, or an expired or invalid token, renews once and retries (Session.call). */
      if (attempt == 0 && (status == WF_ERR_AUTH ||
                           (status == WF_ERR_HTTP && (res.status == 401 ||
                                                      (code && (g_strcmp0 (code, "ExpiredToken") == 0 ||
                                                                g_strcmp0 (code, "InvalidToken") == 0))))))
        {
          g_free (code);
          wf_response_free (&res);
          if (!renew (session, error))
            break;
          continue;
        }

      if (status == WF_ERR_HTTP)
        {
          if (res.status == 408 || res.status == 425 || res.status == 429 || res.status == 500 ||
              res.status == 502 || res.status == 503 || res.status == 504)
            g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "%s: HTTP %ld", url, res.status);
          else
            g_set_error (error, AM_ERROR, AM_ERROR_XRPC, "%s: HTTP %ld%s%s", url, res.status,
                         code ? " " : "", code ? code : "");
        }
      else if (is_network (status))
        g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "%s: offline or unreachable", url);
      else
        g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s failed (wolfram status %d)", url, status);

      g_free (code);
      wf_response_free (&res);
      break;
    }
  g_free (url);
  return result;
}

gboolean
am_session_logout (AmSession *session, GError **error)
{
  if (session->oauth != NULL)
    return am_oauth_session_logout (session->oauth, error);

  /* deleteSession with the refresh token; the local entry goes either way. */
  if (session->refresh != NULL && *session->refresh != '\0')
    {
      install_tokens (session);
      wf_session_delete (session->wolfram);
    }
  return am_keyring_clear (session->store, session->did, error);
}

gboolean
am_session_moderation_load (AmSession *session, wf_mod_opts *opts, GError **error)
{
  wf_agent *agent;
  wf_session_data rotated;
  wf_status status;

  memset (opts, 0, sizeof *opts);
  memset (&rotated, 0, sizeof rotated);
  if (session->oauth != NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_AUTH, "label moderation needs an app-password session");
      return FALSE;
    }
  agent = wf_agent_new (session->pds);
  if (agent == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_UNAVAILABLE, "could not start the moderation agent");
      return FALSE;
    }
  if (session->ca_file != NULL)
    wf_agent_set_ca_bundle (agent, session->ca_file);

  /* wf_agent_restore checks the access token and refreshes only when it is refused,
   * so a read here does not rotate the refresh token on every poll. A refresh does
   * rotate it, so the tokens the agent now holds are taken back below. */
  status = wf_agent_restore (agent, &session->wolfram->data);
  if (status == WF_OK)
    status = wf_agent_moderate_init_opts (agent, opts);
  /* init sets user_did to a pointer into the agent's session, which wf_agent_free frees;
   * keep a copy the options own (released in am_moderation_opts_free). */
  if (status == WF_OK && opts->user_did != NULL)
    opts->user_did = g_strdup (opts->user_did);
  if (status == WF_OK && wf_agent_get_session_data (agent, &rotated) == WF_OK &&
      rotated.refresh_jwt != NULL && g_strcmp0 (rotated.refresh_jwt, session->refresh) != 0)
    {
      free (session->wolfram->data.access_jwt);
      free (session->wolfram->data.refresh_jwt);
      session->wolfram->data.access_jwt = rotated.access_jwt;
      session->wolfram->data.refresh_jwt = rotated.refresh_jwt;
      rotated.access_jwt = NULL;
      rotated.refresh_jwt = NULL;
      take_tokens (session);
      save_tokens (session, NULL);
    }
  wf_agent_session_data_free (&rotated);
  wf_agent_free (agent);

  if (status != WF_OK)
    {
      wf_mod_prefs_free (&opts->prefs);
      wf_mod_label_defs_free (opts->label_defs, opts->label_def_count);
      memset (opts, 0, sizeof *opts);
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "could not load the moderation preferences (%d)",
                   (int) status);
      return FALSE;
    }
  return TRUE;
}

void
am_moderation_opts_free (wf_mod_opts *opts)
{
  wf_mod_prefs_free (&opts->prefs);
  wf_mod_label_defs_free (opts->label_defs, opts->label_def_count);
  g_free ((gpointer) opts->user_did);
  memset (opts, 0, sizeof *opts);
}

/* Send atproto-accept-labelers with this session's queries: the labelers the user has
 * subscribed to in the preferences (comma-separated DIDs). NULL opts, or no labelers,
 * clears the header. App-password sessions only; an OAuth session keeps its own client. */
void
am_session_set_accept_labelers (AmSession *session, const wf_mod_opts *opts)
{
  GString *list = g_string_new (NULL);
  size_t i;

  if (session->oauth == NULL)
    {
      for (i = 0; opts != NULL && i < opts->prefs.labeler_count; i++)
        {
          const char *did = opts->prefs.labelers[i].did;

          if (did == NULL || *did == '\0')
            continue;
          if (list->len > 0)
            g_string_append_c (list, ',');
          g_string_append (list, did);
        }
      wf_xrpc_client_set_accept_labelers (session->wolfram->client, list->len > 0 ? list->str : NULL);
    }
  g_string_free (list, TRUE);
}

void
am_session_free (AmSession *session)
{
  if (session == NULL)
    return;

  am_oauth_session_free (session->oauth);
  if (session->wolfram != NULL)
    wf_session_free (session->wolfram);
  g_free (session->did);
  g_free (session->handle);
  g_free (session->pds);
  g_free (session->ca_file);
  g_free (session->appview);
  g_free (session->password);
  g_free (session->access);
  g_free (session->refresh);
  g_free (session);
}
