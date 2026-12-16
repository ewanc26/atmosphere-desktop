/* Replaces atmosphere_desktop/oauth.py: OAuth sign-in through libwolfram with a
 * loopback redirect listener on 127.0.0.1. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_OAUTH_SCOPE "atproto transition:generic"
#define AM_OAUTH_LOOPBACK_HOST "127.0.0.1"
#define AM_OAUTH_CALLBACK_PATH "/callback"
#define AM_OAUTH_SIGN_IN_TIMEOUT 300   /* seconds to wait for the browser */
#define AM_OAUTH_STATE_TTL 600         /* seconds the PAR request stays valid */
#define AM_OAUTH_SECRET_KEY "oauth"    /* keyring field holding the OAuth material */

typedef struct _AmOAuthCallbackServer AmOAuthCallbackServer;
typedef struct _AmOAuthSession AmOAuthSession;

/* client_id and redirect URI for a loopback port (loopback_ids). Both new strings. */
gboolean am_oauth_loopback_ids (guint16 port, gchar **client_id, gchar **redirect_uri, GError **error);

/* Listen on the loopback callback path (CallbackServer). */
AmOAuthCallbackServer *am_oauth_callback_server_new (GError **error);
void am_oauth_callback_server_free (AmOAuthCallbackServer *server);

/* Wait for the redirect; returns the query parameters a{sv}, or NULL on timeout (CallbackServer.wait). */
GVariant *am_oauth_callback_server_wait (AmOAuthCallbackServer *server, gdouble timeout_seconds, GError **error);

/* Run the browser sign-in and return the session (sign_in). Signature inferred from use. */
AmOAuthSession *am_oauth_sign_in (gpointer client, gpointer ident, gpointer store, gpointer open_url, GError **error);

/* Call an XRPC method with the OAuth session (OAuthSession.call). */
GVariant *am_oauth_session_call (AmOAuthSession *session, const gchar *nsid, GVariant *params, GVariant *body, GError **error);

/* Revoke and forget the session (OAuthSession.logout). */
gboolean am_oauth_session_logout (AmOAuthSession *session, GError **error);

void am_oauth_session_free (AmOAuthSession *session);

G_END_DECLS
