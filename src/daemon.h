/* Replaces atmosphere_desktop/daemon.py: the background service on a GMainLoop,
 * exporting the GNOME search provider and KRunner interfaces on the session bus. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_DAEMON_BUS_NAME "uk.ewancroft.AtmosphereDesktop"
#define AM_DAEMON_GNOME_PATH "/uk/ewancroft/AtmosphereDesktop/SearchProvider"
#define AM_DAEMON_KRUNNER_PATH "/uk/ewancroft/AtmosphereDesktop/krunner"
#define AM_DAEMON_IDLE_EXIT_SECONDS 300

typedef struct _AmDaemon AmDaemon;

/* Create the service (Daemon). Signature inferred from use; confirm in the port. */
AmDaemon *am_daemon_new (const gchar *web_client, guint poll_seconds, GError **error);
void am_daemon_free (AmDaemon *daemon);

/* Run the main loop until it quits. Returns the process exit code (Daemon.run). */
gint am_daemon_run (AmDaemon *daemon, GError **error);

/* Write one line to the log (log). */
void am_daemon_log (const gchar *msg);

G_END_DECLS
