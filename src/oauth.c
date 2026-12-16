#include "oauth.h"

gboolean
am_oauth_loopback_ids (guint16 port, gchar **client_id, gchar **redirect_uri, GError **error)
{
  (void) port; (void) client_id; (void) redirect_uri;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

AmOAuthCallbackServer *
am_oauth_callback_server_new (GError **error)
{
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

void
am_oauth_callback_server_free (AmOAuthCallbackServer *server)
{
  (void) server;
}

GVariant *
am_oauth_callback_server_wait (AmOAuthCallbackServer *server, gdouble timeout_seconds, GError **error)
{
  (void) server; (void) timeout_seconds;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

AmOAuthSession *
am_oauth_sign_in (gpointer client, gpointer ident, gpointer store, gpointer open_url, GError **error)
{
  (void) client; (void) ident; (void) store; (void) open_url;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

GVariant *
am_oauth_session_call (AmOAuthSession *session, const gchar *nsid, GVariant *params, GVariant *body, GError **error)
{
  (void) session; (void) nsid; (void) params; (void) body;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_oauth_session_logout (AmOAuthSession *session, GError **error)
{
  (void) session;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

void
am_oauth_session_free (AmOAuthSession *session)
{
  (void) session;
}
