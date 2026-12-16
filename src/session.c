#include "session.h"

AmSession *
am_session_login (gpointer client, gpointer ident, const gchar *password, gpointer store,
                  const gchar *appview, GError **error)
{
  (void) client; (void) ident; (void) password; (void) store; (void) appview;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

AmSession *
am_session_open (gpointer client, gpointer ident, gpointer store, const gchar *appview, GError **error)
{
  (void) client; (void) ident; (void) store; (void) appview;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_session_logout (AmSession *session, GError **error)
{
  (void) session;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

GVariant *
am_session_call (AmSession *session, const gchar *nsid, GVariant *params, GVariant *body, GError **error)
{
  (void) session; (void) nsid; (void) params; (void) body;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

void
am_session_free (AmSession *session)
{
  (void) session;
}
