/* Replaces the Python session module: signed-in XRPC calls with an app
 * password, and the choice between that and an OAuth session (open_session).
 * The app-password session is a libwolfram session (wf_session). OAuth is in
 * oauth.h. */
#pragma once

#include <glib.h>
#include "am-error.h"
#include "atproto.h"
#include "keyring.h"
#include "oauth.h"

G_BEGIN_DECLS

#define AM_SESSION_DEFAULT_APPVIEW "did:web:api.bsky.app#bsky_appview"

typedef struct _AmSession AmSession;

/* Sign in with an app password and keep the tokens in the keyring (Session.login).
 * The password is stored too, so an expired session can be renewed. */
AmSession *am_session_login (const AmAtprotoIdentity *ident, AmKeyring *store, const gchar *password,
                             const gchar *ca_file, const gchar *appview, GError **error);

/* The session the keyring holds: OAuth when the entry has OAuth material, otherwise
 * the app password (open_session). AM_ERROR_AUTH when neither is there. */
AmSession *am_session_open (const AmAtprotoIdentity *ident, AmKeyring *store, const gchar *plc_url,
                            const gchar *ca_file, const gchar *appview, GError **error);

/* TRUE for an OAuth session. */
gboolean am_session_is_oauth (const AmSession *session);

/* The signed-in account's DID (Session.ident.did). Borrowed from the session. */
const gchar *am_session_did (const AmSession *session);

/* Revoke or delete the session on the server if possible, then forget it locally (Session.logout). */
gboolean am_session_logout (AmSession *session, GError **error);

/* libwolfram's wf_mod_opts, declared by tag here so this header needs no wolfram include. */
struct wf_mod_opts;

/* The label moderation options for the signed-in account: preferences and labeler
 * definitions, loaded through libwolfram (wf_agent_moderate_init_opts). App-password
 * sessions only; an OAuth session fails with AM_ERROR_AUTH. On failure *opts is zeroed.
 * Free with am_moderation_opts_free. */
gboolean am_session_moderation_load (AmSession *session, struct wf_mod_opts *opts, GError **error);
void am_moderation_opts_free (struct wf_mod_opts *opts);
void am_session_set_accept_labelers (AmSession *session, const struct wf_mod_opts *opts);

/* An XRPC call. params and body are a{sv} or NULL (Session.call). */
GVariant *am_session_call (AmSession *session, const gchar *nsid, GVariant *params, GVariant *body,
                           const AmCallOptions *options, GError **error);

void am_session_free (AmSession *session);

G_END_DECLS
