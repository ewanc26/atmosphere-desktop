/* Replaces atmosphere_desktop/oauth.py: OAuth sign-in through libwolfram with a
 * loopback redirect listener on 127.0.0.1, and DPoP-bound XRPC calls. Wolfram
 * does the protocol work; this module drives it and runs the callback listener. */
#pragma once

#include <glib.h>
#include "am-error.h"
#include "atproto.h"
#include "keyring.h"

G_BEGIN_DECLS

#define AM_OAUTH_SCOPE "atproto transition:generic"
#define AM_OAUTH_LOOPBACK_HOST "127.0.0.1"
#define AM_OAUTH_CALLBACK_PATH "/callback"
#define AM_OAUTH_SIGN_IN_TIMEOUT 300   /* seconds to wait for the browser */
#define AM_OAUTH_STATE_TTL 600         /* seconds the PAR request stays valid */
#define AM_OAUTH_SECRET_KEY "oauth"    /* keyring field holding the OAuth material */

typedef struct _AmOAuthCallbackServer AmOAuthCallbackServer;
typedef struct _AmOAuthSession AmOAuthSession;

/* One XRPC call: the keyword arguments of Session.call. Shared by the OAuth
 * and app-password sessions (session.h). */
typedef struct {
  gboolean appview;          /* send to the session's AppView (atproto-proxy) */
  gboolean procedure;        /* POST even with no body */
  const gchar *content_type; /* with data: the blob's type */
  GBytes *data;              /* raw upload (uploadBlob); NULL for a JSON call */
} AmCallOptions;

/* Hands the authorisation URL to the browser. Must return at once. */
typedef gboolean (*AmOAuthOpenUrlFunc) (const gchar *url, gpointer user_data, GError **error);

/* client_id and redirect URI for a loopback port (loopback_ids). Both new strings. */
gboolean am_oauth_loopback_ids (guint16 port, gchar **client_id, gchar **redirect_uri, GError **error);

/* Listen for the redirect on 127.0.0.1, on a port the kernel picks (CallbackServer). */
AmOAuthCallbackServer *am_oauth_callback_server_new (GError **error);
guint16 am_oauth_callback_server_port (const AmOAuthCallbackServer *server);
void am_oauth_callback_server_free (AmOAuthCallbackServer *server);

/* Wait up to timeout_seconds for the redirect. Returns the query parameters a{ss}
 * (the first redirect only), or NULL on timeout. Free with g_variant_unref. */
GVariant *am_oauth_callback_server_wait (AmOAuthCallbackServer *server, gdouble timeout_seconds, GError **error);

/* Sign in for ident and keep the session in the keyring under the OAuth key (sign_in). */
AmOAuthSession *am_oauth_sign_in (const AmAtprotoIdentity *ident, AmKeyring *store,
                                  const gchar *plc_url, const gchar *ca_file, const gchar *appview,
                                  AmOAuthOpenUrlFunc open_url, gpointer user_data, GError **error);

/* A session over the OAuth material in the keyring (OAuthSession.__init__). Nothing
 * is read or checked until the first call, so a bad entry fails there. */
AmOAuthSession *am_oauth_session_open (const AmAtprotoIdentity *ident, AmKeyring *store,
                                       const gchar *plc_url, const gchar *ca_file, const gchar *appview,
                                       GVariant *material);

/* An XRPC call with DPoP (OAuthSession.call). params and body are a{sv} or NULL. */
GVariant *am_oauth_session_call (AmOAuthSession *session, const gchar *nsid, GVariant *params,
                                 GVariant *body, const AmCallOptions *options, GError **error);

/* Revoke on the server if possible, then forget the session (OAuthSession.logout).
 * A failed revocation does not stop the local sign-out. */
gboolean am_oauth_session_logout (AmOAuthSession *session, GError **error);

void am_oauth_session_free (AmOAuthSession *session);

/* The account DID the session belongs to. Borrowed from the session. */
const gchar *am_oauth_session_did (const AmOAuthSession *session);

/* XRPC call helpers shared with session.c. */

/* The query string (without '?') for params: lists repeat, booleans are lower case, None is left out. */
gchar *am_call_query_string (GVariant *params);

/* The JSON text of a request body; "{}" for NULL. */
gchar *am_call_body_json (GVariant *body);

/* A JSON object reply as a{sv}. An empty reply is an empty dict (Python returned {}). */
GVariant *am_call_reply (const guint8 *json, gsize len, GError **error);

G_END_DECLS
