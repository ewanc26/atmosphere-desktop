#include "daemon.h"

AmDaemon *
am_daemon_new (const gchar *web_client, guint poll_seconds, GError **error)
{
  (void) web_client; (void) poll_seconds;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

void
am_daemon_free (AmDaemon *daemon)
{
  (void) daemon;
}

gint
am_daemon_run (AmDaemon *daemon, GError **error)
{
  (void) daemon;
  am_error_not_implemented (error, G_STRFUNC);
  return 1;
}

void
am_daemon_log (const gchar *msg)
{
  (void) msg;
}
