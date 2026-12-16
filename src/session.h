/* Replaces atmosphere_desktop/session.py: the app-password session (create,
 * renew, call). Built on libwolfram sessions. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_SESSION_DEFAULT_APPVIEW "did:web:api.bsky.app#bsky_appview"

typedef struct _AmSession AmSession;

/* Sign in with an app password and store the tokens (Session.login).
 * Signature inferred from use; confirm in the port. */
AmSession *am_session_login (gpointer client, gpointer ident, const gchar *password, gpointer store,
                             const gchar *appview, GError **error);

/* Open a session from the stored secret, or fail with AM_ERROR_AUTH (open_session, Session.__init__). */
AmSession *am_session_open (gpointer client, gpointer ident, gpointer store, const gchar *appview, GError **error);

/* Revoke and forget the session (Session.logout). */
gboolean am_session_logout (AmSession *session, GError **error);

/* Call an XRPC method with query params a{sv} and optional body a{sv} (Session.call). */
GVariant *am_session_call (AmSession *session, const gchar *nsid, GVariant *params, GVariant *body, GError **error);

void am_session_free (AmSession *session);

G_END_DECLS
