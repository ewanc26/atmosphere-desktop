/* Replaces the Python daemon module: the background service on a GMainLoop,
 * exporting the GNOME search provider and KRunner interfaces on the session bus,
 * and polling notifications when they are on. Search only sends queries the user
 * marked with @. The daemon reads and notifies only: it never writes to an account. */
#pragma once

#include <glib.h>
#include "am-error.h"
#include "atproto.h"
#include "plugin.h"
#include "search.h"

G_BEGIN_DECLS

#define AM_DAEMON_BUS_NAME "uk.ewancroft.AtmosphereDesktop"
#define AM_DAEMON_GNOME_PATH "/uk/ewancroft/AtmosphereDesktop/SearchProvider"
#define AM_DAEMON_KRUNNER_PATH "/uk/ewancroft/AtmosphereDesktop/krunner"
#define AM_DAEMON_IDLE_EXIT_SECONDS 300
#define AM_DAEMON_MIN_POLL 60
#define AM_DAEMON_MAX_POLL 1800
#define AM_DAEMON_REFRESH_SECONDS 900

typedef struct _AmDaemon AmDaemon;

/* One notification poll, run on a worker thread: returns how many were shown, or -1
 * with error set. Its errors decide the retry delay (TemporaryError or not). */
typedef gint (*AmDaemonPollFunc) (gpointer user_data, GError **error);

/* One timed refresh (the mute and block lists), run on the poll worker so it never runs
 * with a poll. Returns FALSE with error set when it fails; the daemon logs it and goes on. */
typedef gboolean (*AmDaemonRefreshFunc) (gpointer user_data, GError **error);

/* Opens a link in the browser; the shape of am_links_open_url. */
typedef gboolean (*AmDaemonOpenFunc) (const gchar *url, gpointer user_data, GError **error);

typedef struct {
  AmSearcher *searcher;       /* taken: the daemon frees it */
  const gchar *web_client;    /* NULL: AM_LINKS_DEFAULT_WEB_CLIENT */
  guint poll_seconds;         /* at least AM_DAEMON_MIN_POLL */
  AmDaemonPollFunc poll;      /* NULL: notifications are off, and the daemon quits when idle */
  gpointer poll_data;
  AmDaemonRefreshFunc refresh; /* NULL: no timer */
  gpointer refresh_data;
  guint refresh_seconds;       /* 0: AM_DAEMON_REFRESH_SECONDS */
  AmDaemonOpenFunc open;      /* NULL: am_links_open_url */
  gpointer open_data;
  guint idle_exit_seconds;    /* 0: AM_DAEMON_IDLE_EXIT_SECONDS (tests shorten it) */
  AmPlugins *plugins;         /* borrowed: the search hook (plugin.h); the caller keeps them alive while the daemon runs. NULL: none */
  AmAtprotoClient *atproto;   /* taken: the daemon frees it; NULL: a standard.site link opens its record viewer page */
} AmDaemonConfig;

/* Create the service (Daemon.__init__). The config is copied; the searcher is taken. */
AmDaemon *am_daemon_new (const AmDaemonConfig *config, GError **error);
void am_daemon_free (AmDaemon *daemon);

/* Own the bus name, serve the interfaces and run the main loop until it quits (Daemon.run).
 * Returns 0 when it stops, including when the name is already taken; 1 with error if the
 * interfaces cannot be exported. */
gint am_daemon_run (AmDaemon *daemon, GError **error);

/* Stop the main loop. Safe to call from another thread. */
void am_daemon_quit (AmDaemon *daemon);

/* The retry delay after a temporary poll error: twice current, at most AM_DAEMON_MAX_POLL. */
guint am_daemon_retry_delay (guint current);

/* Write one line to stderr (log). */
void am_daemon_log (const gchar *msg);

G_END_DECLS
