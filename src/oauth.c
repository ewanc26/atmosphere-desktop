#include "oauth.h"

#include <string.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include <wolfram/auth_client.h>
#include <wolfram/identity.h>
#include <wolfram/oauth.h>
#include <wolfram/xrpc.h>

#include "atproto.h"

#define CALLBACK_OK "200 OK"
#define CALLBACK_PAGE "<!doctype html><meta charset=utf-8><title>Signed in</title>" \
  "<p>Signed in. You can close this window.</p>"
#define REQUEST_HEAD_MAX 8192
#define REQUEST_READ_TIMEOUT 5          /* seconds a client may stall the listener */
#define METADATA_MAX_BYTES 4096
#define HTTP_DEADLINE_MS (AM_ATPROTO_DEADLINE * 1000L)

/* The callback listener runs its own main context on a thread. wait() is a
 * GCond with a deadline, so a synchronous client on the caller's thread cannot
 * deadlock against it. */
struct _AmOAuthCallbackServer
{
  GMainContext *context;
  GMainLoop *loop;
  GThread *thread;
  GSocketService *service;
  guint16 port;
  GMutex mutex;
  GCond cond;
  gboolean done;       /* the first redirect has arrived */
  GVariant *result;    /* a{ss}: its query parameters */
};

struct _AmOAuthSession
{
  gchar *did;
  gchar *handle;
  gchar *pds;
  gchar *plc_url;
  gchar *ca_file;
  gchar *appview;
  AmKeyring *store;     /* not owned */
  gchar *session_json;  /* the Wolfram session state, as stored */
  gchar *server_doc;    /* the authorisation server metadata, as stored */
  gchar *client_id;
  GMutex lock;          /* wf_auth_client is not thread-safe */
  /* Opened on the first call, as the Python version does. */
  wf_oauth_server_metadata *server;
  wf_oauth_session_state *state;
  wf_xrpc_client *transport;
  wf_oauth_client_auth auth;
  wf_auth_client *live;
};

static gboolean
is_temporary_status (long status)
{
  return status == 408 || status == 425 || status == 429 ||
         status == 500 || status == 502 || status == 503 || status == 504;
}

static gboolean
is_network_status (wf_status status)
{
  return status == WF_ERR_NETWORK || status == WF_ERR_TIMEOUT || status == WF_ERR_RATE_LIMIT;
}

/* The message a failed Wolfram call reports (codes only, never a token). */
static void
set_wolfram_error (GError **error, AmErrorCode code, const gchar *what, wf_status status,
                   wf_xrpc_client *transport)
{
  const gchar *why = transport ? wf_xrpc_last_error (transport) : NULL;

  g_set_error (error, AM_ERROR, code, "%s (wolfram status %d%s%s)", what, status,
               why ? ": " : "", why ? why : "");
}

static wf_xrpc_client *
new_transport (const gchar *base, const gchar *ca_file)
{
  wf_xrpc_client *transport = wf_xrpc_client_new (base);

  if (transport == NULL)
    return NULL;
  /* As Python's Http: https only for an https base, and at most five redirects. */
  if (g_str_has_prefix (base, "https://"))
    wf_xrpc_client_set_https_only (transport, 1);
  wf_xrpc_client_set_max_redirects (transport, 5);
  if (ca_file != NULL)
    wf_xrpc_client_set_ca_bundle (transport, ca_file);
  wf_xrpc_client_set_user_agent (transport, AM_ATPROTO_USER_AGENT);
  wf_xrpc_client_set_total_timeout_ms (transport, HTTP_DEADLINE_MS);
  wf_xrpc_client_set_max_response_bytes (transport, AM_ATPROTO_MAX_JSON_BYTES);
  return transport;
}

/* ----- XRPC call helpers ---------------------------------------------- */

static void
append_item (GString *query, const gchar *key, GVariant *item)
{
  if (g_variant_is_of_type (item, G_VARIANT_TYPE_VARIANT))
    {
      GVariant *inner = g_variant_get_variant (item);

      append_item (query, key, inner);
      g_variant_unref (inner);
    }
  else if (g_variant_is_of_type (item, G_VARIANT_TYPE_ARRAY))
    {
      GVariantIter iter;
      GVariant *child;

      g_variant_iter_init (&iter, item);
      while ((child = g_variant_iter_next_value (&iter)) != NULL)
        {
          append_item (query, key, child);
          g_variant_unref (child);
        }
    }
  else if (g_variant_is_of_type (item, G_VARIANT_TYPE_MAYBE))
    {
      if (g_variant_n_children (item) > 0)
        {
          GVariant *child = g_variant_get_child_value (item, 0);

          append_item (query, key, child);
          g_variant_unref (child);
        }
    }
  else
    {
      gchar *text = g_variant_is_of_type (item, G_VARIANT_TYPE_STRING)
                      ? g_strdup (g_variant_get_string (item, NULL))
                      : g_variant_print (item, FALSE);
      gchar *escaped = g_uri_escape_string (key, NULL, FALSE);
      gchar *value = g_uri_escape_string (text, NULL, FALSE);

      if (query->len > 0)
        g_string_append_c (query, '&');
      g_string_append_printf (query, "%s=%s", escaped, value);
      g_free (escaped);
      g_free (value);
      g_free (text);
    }
}

gchar *
am_call_query_string (GVariant *params)
{
  GString *query = g_string_new (NULL);

  if (params != NULL)
    {
      GVariantIter iter;
      gchar *key;
      GVariant *value;

      g_variant_iter_init (&iter, params);
      while (g_variant_iter_next (&iter, "{sv}", &key, &value))
        {
          append_item (query, key, value);
          g_variant_unref (value);
          g_free (key);
        }
    }
  return g_string_free (query, FALSE);
}

gchar *
am_call_body_json (GVariant *body)
{
  if (body == NULL)
    return g_strdup ("{}");
  return json_gvariant_serialize_data (body, NULL);
}

GVariant *
am_call_reply (const guint8 *json, gsize len, GError **error)
{
  JsonParser *parser;
  JsonNode *root;
  GVariant *value;
  GError *err = NULL;
  gsize i;

  for (i = 0; json != NULL && i < len; i++)
    if (json[i] != ' ' && json[i] != '\t' && json[i] != '\r' && json[i] != '\n')
      break;
  if (json == NULL || i == len)
    return g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE ("{sv}"), NULL, 0));

  parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, (const gchar *) json, (gssize) len, &err))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "invalid JSON: %s", err->message);
      g_clear_error (&err);
      g_object_unref (parser);
      return NULL;
    }
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "expected a JSON object");
      g_object_unref (parser);
      return NULL;
    }
  value = json_gvariant_deserialize (root, "a{sv}", &err);
  g_object_unref (parser);
  if (value == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "JSON reply: %s", err->message);
      g_clear_error (&err);
    }
  return value;
}

/* ----- loopback redirect ---------------------------------------------- */

/* Percent-encoding as Python's urlencode does it: spaces become '+'. */
static gchar *
form_escape (const gchar *text)
{
  gchar *escaped = g_uri_escape_string (text, NULL, FALSE);
  gchar **parts = g_strsplit (escaped, "%20", -1);
  gchar *out = g_strjoinv ("+", parts);

  g_strfreev (parts);
  g_free (escaped);
  return out;
}

gboolean
am_oauth_loopback_ids (guint16 port, gchar **client_id, gchar **redirect_uri, GError **error)
{
  gchar *redirect = g_strdup_printf ("http://%s:%u%s", AM_OAUTH_LOOPBACK_HOST, port,
                                     AM_OAUTH_CALLBACK_PATH);
  gchar *redirect_enc = form_escape (redirect);
  gchar *scope_enc = form_escape (AM_OAUTH_SCOPE);

  (void) error;
  *client_id = g_strdup_printf ("http://localhost?redirect_uri=%s&scope=%s", redirect_enc, scope_enc);
  *redirect_uri = redirect;
  g_free (redirect_enc);
  g_free (scope_enc);
  return TRUE;
}

static void
send_page (GSocketConnection *connection, const gchar *status, const gchar *content_type,
           const gchar *body)
{
  GString *response = g_string_new (NULL);

  g_string_append_printf (response,
                          "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                          "Cache-Control: no-store\r\nConnection: close\r\n\r\n%s",
                          status, content_type, strlen (body), body);
  g_output_stream_write_all (g_io_stream_get_output_stream (G_IO_STREAM (connection)),
                             response->str, response->len, NULL, NULL, NULL);
  g_string_free (response, TRUE);
}

/* Read the request head (up to the blank line), capped so a client cannot grow it. */
static gchar *
read_request_head (GSocketConnection *connection)
{
  GInputStream *input = g_io_stream_get_input_stream (G_IO_STREAM (connection));
  GString *head = g_string_new (NULL);
  gchar chunk[1024];

  while (head->len < REQUEST_HEAD_MAX && strstr (head->str, "\r\n\r\n") == NULL)
    {
      gssize n = g_input_stream_read (input, chunk, sizeof chunk, NULL, NULL);

      if (n <= 0)
        break;
      g_string_append_len (head, chunk, MIN ((gsize) n, REQUEST_HEAD_MAX - head->len));
    }
  return g_string_free (head, FALSE);
}

/* Only the first redirect counts; the page is sent for any later one too. Query
 * values are never logged. */
static void
handle_callback (AmOAuthCallbackServer *server, const gchar *query)
{
  GHashTable *params = query ? g_uri_parse_params (query, -1, "&", G_URI_PARAMS_WWW_FORM, NULL) : NULL;
  GVariantBuilder builder;
  GHashTableIter iter;
  gpointer key, value;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{ss}"));
  if (params != NULL)
    {
      g_hash_table_iter_init (&iter, params);
      while (g_hash_table_iter_next (&iter, &key, &value))
        g_variant_builder_add (&builder, "{ss}", (const gchar *) key, (const gchar *) value);
      g_hash_table_unref (params);
    }

  g_mutex_lock (&server->mutex);
  if (!server->done)
    {
      server->result = g_variant_ref_sink (g_variant_builder_end (&builder));
      server->done = TRUE;
      g_cond_broadcast (&server->cond);
    }
  else
    g_variant_unref (g_variant_builder_end (&builder));
  g_mutex_unlock (&server->mutex);
}

static gboolean
on_incoming (GSocketService *service, GSocketConnection *connection, GObject *source,
             gpointer user_data)
{
  AmOAuthCallbackServer *server = user_data;
  gchar *head;
  gchar *line;
  gchar **parts;
  gchar *target;
  gchar *question;

  (void) service;
  (void) source;
  g_socket_set_timeout (g_socket_connection_get_socket (connection), REQUEST_READ_TIMEOUT);
  head = read_request_head (connection);
  line = g_strndup (head, strcspn (head, "\r\n"));
  parts = g_strsplit (line, " ", 3);

  if (parts[0] == NULL || parts[1] == NULL || parts[2] == NULL)
    send_page (connection, "400 Bad Request", "text/plain", "Bad Request");
  else if (g_strcmp0 (parts[0], "GET") != 0)
    send_page (connection, "501 Not Implemented", "text/plain", "Unsupported method");
  else
    {
      target = parts[1];
      question = strchr (target, '?');
      if (question != NULL)
        *question = '\0';
      if (g_strcmp0 (target, AM_OAUTH_CALLBACK_PATH) != 0)
        send_page (connection, "404 Not Found", "text/plain", "Not Found");
      else
        {
          handle_callback (server, question != NULL ? question + 1 : NULL);
          send_page (connection, CALLBACK_OK, "text/html; charset=utf-8", CALLBACK_PAGE);
        }
    }

  g_strfreev (parts);
  g_free (line);
  g_free (head);
  return TRUE;
}

static gboolean
quit_loop (gpointer loop)
{
  g_main_loop_quit (loop);
  return G_SOURCE_REMOVE;
}

static gpointer
run_callback_loop (gpointer data)
{
  AmOAuthCallbackServer *server = data;

  g_main_context_push_thread_default (server->context);
  g_main_loop_run (server->loop);
  g_main_context_pop_thread_default (server->context);
  return NULL;
}

AmOAuthCallbackServer *
am_oauth_callback_server_new (GError **error)
{
  AmOAuthCallbackServer *server = g_new0 (AmOAuthCallbackServer, 1);
  GInetAddress *loopback = g_inet_address_new_loopback (G_SOCKET_FAMILY_IPV4);
  GSocketAddress *bind_address = g_inet_socket_address_new (loopback, 0);
  GSocketAddress *effective = NULL;
  gboolean ok;

  g_object_unref (loopback);
  g_mutex_init (&server->mutex);
  g_cond_init (&server->cond);
  server->context = g_main_context_new ();
  server->loop = g_main_loop_new (server->context, FALSE);

  /* The service attaches its sources to the thread default context, so push the
   * listener's own context while it is set up. */
  g_main_context_push_thread_default (server->context);
  server->service = g_socket_service_new ();
  g_signal_connect (server->service, "incoming", G_CALLBACK (on_incoming), server);
  ok = g_socket_listener_add_address (G_SOCKET_LISTENER (server->service), bind_address,
                                      G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL,
                                      &effective, error);
  if (ok)
    {
      g_socket_service_start (server->service);
      server->port = g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (effective));
    }
  g_main_context_pop_thread_default (server->context);
  g_object_unref (bind_address);
  g_clear_object (&effective);

  if (!ok)
    {
      g_object_unref (server->service);
      g_main_loop_unref (server->loop);
      g_main_context_unref (server->context);
      g_mutex_clear (&server->mutex);
      g_cond_clear (&server->cond);
      g_free (server);
      return NULL;
    }

  server->thread = g_thread_new ("am-oauth-callback", run_callback_loop, server);
  return server;
}

guint16
am_oauth_callback_server_port (const AmOAuthCallbackServer *server)
{
  return server->port;
}

void
am_oauth_callback_server_free (AmOAuthCallbackServer *server)
{
  if (server == NULL)
    return;

  /* Queued on the listener's context, so it also works if the loop has not run yet. */
  g_main_context_invoke (server->context, quit_loop, server->loop);
  g_thread_join (server->thread);
  g_socket_listener_close (G_SOCKET_LISTENER (server->service));
  g_object_unref (server->service);
  g_main_loop_unref (server->loop);
  g_main_context_unref (server->context);
  g_clear_pointer (&server->result, g_variant_unref);
  g_mutex_clear (&server->mutex);
  g_cond_clear (&server->cond);
  g_free (server);
}

GVariant *
am_oauth_callback_server_wait (AmOAuthCallbackServer *server, gdouble timeout_seconds, GError **error)
{
  gint64 deadline = g_get_monotonic_time () + (gint64) (timeout_seconds * G_TIME_SPAN_SECOND);
  GVariant *result = NULL;

  (void) error;
  g_mutex_lock (&server->mutex);
  while (!server->done)
    if (!g_cond_wait_until (&server->cond, &server->mutex, deadline))
      break;
  if (server->done)
    result = g_variant_ref (server->result);
  g_mutex_unlock (&server->mutex);
  return result;
}

/* ----- sign-in -------------------------------------------------------- */

/* The public loopback client has no hosted metadata, so the app builds it from
 * the values in its client_id, as the Python version does. */
static gchar *
client_metadata_json (const gchar *client_id, const gchar *redirect)
{
  JsonBuilder *builder = json_builder_new ();
  JsonGenerator *generator = json_generator_new ();
  JsonNode *root;
  gchar *json;

  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "client_id");
  json_builder_add_string_value (builder, client_id);
  json_builder_set_member_name (builder, "application_type");
  json_builder_add_string_value (builder, "native");
  json_builder_set_member_name (builder, "dpop_bound_access_tokens");
  json_builder_add_boolean_value (builder, TRUE);
  json_builder_set_member_name (builder, "grant_types");
  json_builder_begin_array (builder);
  json_builder_add_string_value (builder, "authorization_code");
  json_builder_add_string_value (builder, "refresh_token");
  json_builder_end_array (builder);
  json_builder_set_member_name (builder, "response_types");
  json_builder_begin_array (builder);
  json_builder_add_string_value (builder, "code");
  json_builder_end_array (builder);
  json_builder_set_member_name (builder, "redirect_uris");
  json_builder_begin_array (builder);
  json_builder_add_string_value (builder, redirect);
  json_builder_end_array (builder);
  json_builder_set_member_name (builder, "scope");
  json_builder_add_string_value (builder, AM_OAUTH_SCOPE);
  json_builder_set_member_name (builder, "token_endpoint_auth_method");
  json_builder_add_string_value (builder, "none");
  json_builder_end_object (builder);

  root = json_builder_get_root (builder);
  json_generator_set_root (generator, root);
  json = json_generator_to_data (generator, NULL);
  json_node_free (root);
  g_object_unref (generator);
  g_object_unref (builder);
  return json;
}

/* The authorisation server's metadata, fetched and checked as Python did. The raw
 * document is kept (as the keyring stores it) and parsed with the PDS as issuer. */
static gboolean
fetch_server (wf_xrpc_client *transport, const AmAtprotoIdentity *ident, gchar **document,
              wf_oauth_server_metadata *server, GError **error)
{
  gchar *url = g_strconcat (ident->pds, "/.well-known/oauth-authorization-server", NULL);
  wf_response res;
  wf_status status;
  gboolean ok = FALSE;

  memset (&res, 0, sizeof res);
  status = wf_http_get_limited (transport, url, METADATA_MAX_BYTES, &res);
  if (status != WF_OK)
    {
      if (is_network_status (status))
        g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "%s: offline or unreachable", url);
      else if (status == WF_ERR_HTTP)
        g_set_error (error, AM_ERROR, AM_ERROR_XRPC, "%s: HTTP %ld", url, res.status);
      else
        g_set_error (error, AM_ERROR, AM_ERROR_PROFILE, "%s: request failed (wolfram status %d)",
                     url, status);
    }
  else
    {
      *document = res.body ? g_strndup (res.body, res.body_len) : g_strdup ("");
      status = wf_oauth_server_metadata_parse (*document, strlen (*document), ident->pds, server);
      if (status != WF_OK)
        set_wolfram_error (error, AM_ERROR_OAUTH, "authorisation server metadata", status, NULL);
      else
        ok = TRUE;
    }
  wf_response_free (&res);
  g_free (url);
  return ok;
}

static gboolean
callback_string (GVariant *params, const gchar *key, const gchar **value)
{
  return g_variant_lookup (params, key, "&s", value);
}

static GVariant *
oauth_material (const gchar *session_json, const gchar *server_doc, const gchar *client_id)
{
  GVariantBuilder builder;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", "session", g_variant_new_string (session_json));
  g_variant_builder_add (&builder, "{sv}", "server", g_variant_new_string (server_doc));
  g_variant_builder_add (&builder, "{sv}", "client_id", g_variant_new_string (client_id));
  return g_variant_ref_sink (g_variant_builder_end (&builder));
}

AmOAuthSession *
am_oauth_sign_in (const AmAtprotoIdentity *ident, AmKeyring *store, const gchar *plc_url,
                  const gchar *ca_file, const gchar *appview, AmOAuthOpenUrlFunc open_url,
                  gpointer user_data, GError **error)
{
  AmOAuthCallbackServer *callback = NULL;
  AmOAuthSession *session = NULL;
  wf_xrpc_client *transport = NULL;
  wf_oauth_server_metadata server;
  wf_oauth_client_metadata client;
  wf_oauth_client_auth auth;
  wf_oauth_authorization_begin_result begun;
  wf_oauth_authorization_complete_result done;
  wf_oauth_callback_params cb;
  wf_oauth_authorization_begin_options begin_opts;
  wf_status status;
  gchar *server_doc = NULL, *client_id = NULL, *redirect = NULL, *client_doc = NULL;
  gchar *url = NULL, *state = NULL, *state_json = NULL, *session_json = NULL;
  GVariant *params = NULL;
  GVariant *inner = NULL;
  GVariant *secret = NULL;
  GVariantBuilder builder;
  const gchar *value;
  const gchar *subject;

  memset (&server, 0, sizeof server);
  memset (&client, 0, sizeof client);
  memset (&begun, 0, sizeof begun);
  memset (&done, 0, sizeof done);

  wf_did_set_plc_directory (plc_url);
  transport = new_transport (ident->pds, ca_file);
  if (transport == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_OAUTH, "sign-in: could not create the libwolfram client");
      goto out;
    }
  if (!fetch_server (transport, ident, &server_doc, &server, error))
    goto out;

  callback = am_oauth_callback_server_new (error);
  if (callback == NULL)
    goto out;
  if (!am_oauth_loopback_ids (am_oauth_callback_server_port (callback), &client_id, &redirect, error))
    goto out;

  client_doc = client_metadata_json (client_id, redirect);
  status = wf_oauth_client_metadata_parse (client_doc, strlen (client_doc), client_id, &client);
  if (status != WF_OK)
    {
      set_wolfram_error (error, AM_ERROR_OAUTH, "sign-in: client metadata", status, NULL);
      goto out;
    }

  memset (&auth, 0, sizeof auth);
  auth.client_id = client_id;
  memset (&begin_opts, 0, sizeof begin_opts);
  begin_opts.redirect_uri = redirect;
  begin_opts.scope = AM_OAUTH_SCOPE;
  begin_opts.login_hint = ident->handle ? ident->handle : ident->did;
  begin_opts.now = g_get_real_time () / G_USEC_PER_SEC;
  begin_opts.state_ttl = AM_OAUTH_STATE_TTL;

  status = wf_oauth_authorization_begin (transport, &server, &client, &auth, &begin_opts, &begun);
  if (status != WF_OK)
    {
      set_wolfram_error (error, AM_ERROR_OAUTH, "sign-in could not start", status, transport);
      goto out;
    }
  url = g_strdup (begun.authorization_url);
  state = g_strdup (begun.state);
  state_json = g_strdup (begun.state_json);
  wf_oauth_authorization_begin_result_free (&begun);
  memset (&begun, 0, sizeof begun);

  if (!open_url (url, user_data, error))
    goto out;

  params = am_oauth_callback_server_wait (callback, AM_OAUTH_SIGN_IN_TIMEOUT, error);
  if (params == NULL)
    {
      if (error != NULL && *error == NULL)
        g_set_error (error, AM_ERROR, AM_ERROR_OAUTH,
                     "no sign-in within %d seconds; try again", AM_OAUTH_SIGN_IN_TIMEOUT);
      goto out;
    }
  if (g_variant_lookup (params, "error", "&s", &value))
    {
      const gchar *description = NULL;

      g_variant_lookup (params, "error_description", "&s", &description);
      g_set_error (error, AM_ERROR, AM_ERROR_OAUTH, "sign-in refused: %s",
                   description ? description : value);
      goto out;
    }

  memset (&cb, 0, sizeof cb);
  value = NULL;
  callback_string (params, "state", &value);
  cb.state = value ? value : "";
  value = NULL;
  callback_string (params, "code", &value);
  cb.code = value ? value : "";
  value = NULL;
  callback_string (params, "iss", &value);
  cb.issuer = (value && *value) ? value : NULL;

  status = wf_oauth_authorization_complete (transport, &server, &client, &auth, &cb, state,
                                            state_json, strlen (state_json), redirect,
                                            g_get_real_time () / G_USEC_PER_SEC, &done);
  if (status != WF_OK)
    {
      set_wolfram_error (error, AM_ERROR_OAUTH, "sign-in could not finish", status, transport);
      goto out;
    }
  if (done.error != NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_OAUTH, "sign-in refused: %s",
                   done.error_description ? done.error_description : done.error);
      goto out;
    }
  subject = done.session.subject ? done.session.subject : "";
  if (g_strcmp0 (subject, ident->did) != 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_OAUTH, "the session is for %s, not %s",
                   *subject ? subject : "nobody", ident->did);
      goto out;
    }
  session_json = g_strdup (done.session_json);

  inner = oauth_material (session_json, server_doc, client_id);
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", AM_OAUTH_SECRET_KEY, inner);
  secret = g_variant_ref_sink (g_variant_builder_end (&builder));
  if (!am_keyring_save (store, ident->did, secret, error))
    goto out;

  session = am_oauth_session_open (ident, store, plc_url, ca_file, appview, inner);

out:
  g_clear_pointer (&secret, g_variant_unref);
  g_clear_pointer (&inner, g_variant_unref);
  g_clear_pointer (&params, g_variant_unref);
  wf_oauth_authorization_complete_result_free (&done);
  wf_oauth_authorization_begin_result_free (&begun);
  wf_oauth_client_metadata_free (&client);
  wf_oauth_server_metadata_free (&server);
  if (transport != NULL)
    wf_xrpc_client_free (transport);
  am_oauth_callback_server_free (callback);
  g_free (server_doc);
  g_free (client_id);
  g_free (redirect);
  g_free (client_doc);
  g_free (url);
  g_free (state);
  g_free (state_json);
  g_free (session_json);
  return session;
}

/* ----- the session ---------------------------------------------------- */

AmOAuthSession *
am_oauth_session_open (const AmAtprotoIdentity *ident, AmKeyring *store, const gchar *plc_url,
                       const gchar *ca_file, const gchar *appview, GVariant *material)
{
  AmOAuthSession *session = g_new0 (AmOAuthSession, 1);
  const gchar *value;

  session->did = g_strdup (ident->did);
  session->handle = g_strdup (ident->handle);
  session->pds = g_strdup (ident->pds);
  session->plc_url = g_strdup (plc_url);
  session->ca_file = g_strdup (ca_file);
  session->appview = g_strdup (appview);
  session->store = store;

  value = NULL;
  g_variant_lookup (material, "session", "&s", &value);
  session->session_json = g_strdup (value ? value : "");
  value = NULL;
  g_variant_lookup (material, "server", "&s", &value);
  session->server_doc = g_strdup (value ? value : "");
  value = NULL;
  g_variant_lookup (material, "client_id", "&s", &value);
  session->client_id = g_strdup (value ? value : "");
  g_mutex_init (&session->lock);
  return session;
}

/* Opens the wolfram objects on first use. Parsing is where a bad entry shows up. */
static gboolean
open_live (AmOAuthSession *session, GError **error)
{
  wf_status status;

  if (session->live != NULL)
    return TRUE;

  if (session->server == NULL)
    {
      session->server = g_new0 (wf_oauth_server_metadata, 1);
      status = wf_oauth_server_metadata_parse (session->server_doc, strlen (session->server_doc),
                                               session->pds, session->server);
      if (status != WF_OK)
        {
          g_clear_pointer (&session->server, g_free);
          g_set_error (error, AM_ERROR, AM_ERROR_OAUTH,
                       "stored server metadata is not valid; sign in again");
          return FALSE;
        }
    }
  if (session->state == NULL)
    {
      session->state = g_new0 (wf_oauth_session_state, 1);
      status = wf_oauth_session_state_parse (session->session_json, strlen (session->session_json),
                                             session->did, session->state);
      if (status != WF_OK)
        {
          g_clear_pointer (&session->state, g_free);
          g_set_error (error, AM_ERROR, AM_ERROR_OAUTH, "stored session is not valid; sign in again");
          return FALSE;
        }
    }
  if (session->transport == NULL)
    session->transport = new_transport (session->pds, session->ca_file);
  if (session->transport == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_OAUTH, "could not create the libwolfram client");
      return FALSE;
    }

  memset (&session->auth, 0, sizeof session->auth);
  session->auth.client_id = session->client_id;
  session->live = wf_auth_client_new (session->transport, session->state, session->server,
                                      &session->auth);
  if (session->live == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_OAUTH, "could not create the OAuth client");
      return FALSE;
    }
  return TRUE;
}

/* The session state as Wolfram serialises it, or NULL when it is not open. */
static gchar *
state_snapshot (AmOAuthSession *session)
{
  gchar *json = NULL;

  if (session->state != NULL)
    wf_oauth_session_state_serialize (session->state, &json);
  return json;
}

static gboolean
save_session (AmOAuthSession *session, GError **error)
{
  GVariantBuilder builder;
  GVariant *inner;
  GVariant *secret;
  gboolean ok;
  gchar *json = state_snapshot (session);

  inner = oauth_material (json ? json : session->session_json, session->server_doc,
                          session->client_id);
  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", AM_OAUTH_SECRET_KEY, inner);
  g_variant_unref (inner);
  secret = g_variant_ref_sink (g_variant_builder_end (&builder));
  ok = am_keyring_save (session->store, session->did, secret, error);
  g_variant_unref (secret);
  g_free (json);
  return ok;
}

GVariant *
am_oauth_session_call (AmOAuthSession *session, const gchar *nsid, GVariant *params, GVariant *body,
                       const AmCallOptions *options, GError **error)
{
  GVariant *result = NULL;
  wf_response res;
  wf_status status;
  gchar *before = NULL, *query = NULL, *json = NULL;
  gchar *url = g_strconcat (session->pds, "/xrpc/", nsid, NULL);
  GError *local = NULL;
  gboolean appview = options != NULL && options->appview;

  memset (&res, 0, sizeof res);
  g_mutex_lock (&session->lock);

  /* Refresh tokens rotate: whatever the call leaves behind is saved on every exit path. */
  wf_did_set_plc_directory (session->plc_url);
  if (!open_live (session, &local))
    goto out;

  before = state_snapshot (session);
  wf_xrpc_client_set_proxy (session->transport, appview ? session->appview : NULL);

  status = wf_auth_client_ensure_valid (session->live);
  if (status != WF_OK)
    {
      if (is_network_status (status))
        g_set_error (&local, AM_ERROR, AM_ERROR_NETWORK, "session refresh failed (wolfram status %d)", status);
      else
        g_set_error (&local, AM_ERROR, AM_ERROR_OAUTH,
                     "session refresh failed (wolfram status %d); sign in again", status);
      goto out;
    }

  if (options != NULL && options->data != NULL)
    {
      gsize len;
      gconstpointer data = g_bytes_get_data (options->data, &len);

      status = wf_auth_client_upload_blob (session->live, nsid, data, len,
                                           options->content_type ? options->content_type
                                                                 : "application/octet-stream",
                                           &res);
    }
  else if (body != NULL || (options != NULL && options->procedure))
    {
      json = am_call_body_json (body);
      status = wf_auth_client_procedure (session->live, nsid, json, &res);
    }
  else
    {
      query = am_call_query_string (params);
      status = wf_auth_client_query (session->live, nsid, query, &res);
    }

  if (status == WF_OK)
    result = am_call_reply ((const guint8 *) res.body, res.body_len, &local);
  else if (status == WF_ERR_HTTP)
    {
      gchar *code = NULL, *message = NULL;

      wf_xrpc_error (&res, &code, &message);
      if (is_temporary_status (res.status))
        g_set_error (&local, AM_ERROR, AM_ERROR_NETWORK, "%s: HTTP %ld", url, res.status);
      else
        g_set_error (&local, AM_ERROR, AM_ERROR_XRPC, "%s: HTTP %ld%s%s", url, res.status,
                     code ? " " : "", code ? code : "");
      g_free (code);
      g_free (message);
    }
  else if (is_network_status (status))
    g_set_error (&local, AM_ERROR, AM_ERROR_NETWORK, "%s: offline or unreachable", url);
  else
    set_wolfram_error (&local, AM_ERROR_PROFILE, url, status, session->transport);

  wf_response_free (&res);

out:
  if (session->state != NULL)
    {
      gchar *after = state_snapshot (session);

      if (after != NULL && before != NULL && g_strcmp0 (before, after) != 0)
        {
          GError *save_error = NULL;

          if (!save_session (session, &save_error) && local == NULL)
            g_propagate_error (&local, save_error);
          else
            g_clear_error (&save_error);
        }
      g_free (after);
    }
  g_mutex_unlock (&session->lock);

  g_free (before);
  g_free (query);
  g_free (json);
  g_free (url);
  if (local != NULL)
    {
      g_clear_pointer (&result, g_variant_unref);
      g_propagate_error (error, local);
    }
  return result;
}

/* Revocation is best effort: it needs the metadata, and any failure is ignored
 * because its message could name a token. */
static void
revoke_best_effort (AmOAuthSession *session)
{
  wf_xrpc_client *transport;
  wf_oauth_client_auth auth;
  const gchar *token;
  GError *ignored = NULL;

  if (open_live (session, &ignored) == FALSE)
    {
      g_clear_error (&ignored);
      return;
    }
  if (session->server->revocation_endpoint == NULL || session->state->dpop_key == NULL)
    return;
  token = session->state->refresh_token ? session->state->refresh_token : session->state->access_token;
  if (token == NULL || *token == '\0')
    return;

  transport = new_transport (session->pds, session->ca_file);
  if (transport == NULL)
    return;
  memset (&auth, 0, sizeof auth);
  auth.client_id = session->client_id;
  wf_oauth_revoke (transport, session->server->revocation_endpoint, session->state->dpop_key,
                   &auth, token);
  wf_xrpc_client_free (transport);
}

gboolean
am_oauth_session_logout (AmOAuthSession *session, GError **error)
{
  gboolean ok;

  g_mutex_lock (&session->lock);
  revoke_best_effort (session);
  g_mutex_unlock (&session->lock);
  ok = am_keyring_clear (session->store, session->did, error);
  return ok;
}

const gchar *
am_oauth_session_did (const AmOAuthSession *session)
{
  return session->did;
}

void
am_oauth_session_free (AmOAuthSession *session)
{
  if (session == NULL)
    return;

  if (session->live != NULL)
    wf_auth_client_free (session->live);
  if (session->transport != NULL)
    wf_xrpc_client_free (session->transport);
  if (session->state != NULL)
    {
      wf_oauth_session_state_free (session->state);
      g_free (session->state);
    }
  if (session->server != NULL)
    {
      wf_oauth_server_metadata_free (session->server);
      g_free (session->server);
    }
  g_mutex_clear (&session->lock);
  g_free (session->did);
  g_free (session->handle);
  g_free (session->pds);
  g_free (session->plc_url);
  g_free (session->ca_file);
  g_free (session->appview);
  g_free (session->session_json);
  g_free (session->server_doc);
  g_free (session->client_id);
  g_free (session);
}

/* Test seam, not used by the app: a session whose authorisation server metadata
 * is already parsed. libwolfram parses only https issuers, and the tests' PDS is
 * plain HTTP on 127.0.0.1. Takes ownership of server (a wf_oauth_server_metadata
 * allocated with g_new0). */
AmOAuthSession *
am_oauth_session_new_for_test (const AmAtprotoIdentity *ident, AmKeyring *store, const gchar *appview,
                               const gchar *session_json, const gchar *client_id,
                               wf_oauth_server_metadata *server)
{
  GVariant *material = oauth_material (session_json, "", client_id);
  AmOAuthSession *session = am_oauth_session_open (ident, store, NULL, NULL, appview, material);

  g_variant_unref (material);
  session->server = server;
  return session;
}
