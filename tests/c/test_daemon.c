/* Tests for the C daemon (src/daemon.c), ported from the Python daemon module and the
 * daemon paths of the Python cli tests. The AppView is a local fake on 127.0.0.1 (am-fake-server),
 * never the public one. Links are recorded by a fake opener, so no browser is launched.
 * The bus cases need the private bus (tests/c/private-bus.sh) and skip without it. */
#include <string.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>

#include "daemon.h"
#include "links.h"
#include "plugin.h"
#include "search.h"
#include "am-error.h"
#include "am-fake-server.h"
#include "am-test-util.h"

#define DID "did:plc:aaaaaaaaaaaaaaaaaaaaaaaa"
#define WEB_CLIENT "https://bsky.app"
#define PROFILE_URL WEB_CLIENT "/profile/" DID
#define PLUGIN_URI "at://alice.test/app.bsky.feed.post/3kabc"

/* A realistic AppView reply, with one entry that must be dropped (no handle). */
#define TYPEAHEAD_JSON "{\"actors\":[" \
  "{\"did\":\"" DID "\",\"handle\":\"alice.test\",\"displayName\":\" Alice \",\"avatar\":null}," \
  "{\"did\":\"did:plc:bbbbbbbbbbbbbbbbbbbbbbbb\",\"displayName\":\"No handle\"}]}"

#define PACK_URI "at://" DID "/app.bsky.graph.starterpack/3kaaaaaaaaaaa"

/* The starter-pack skeleton (URIs only) and the hydrated pack for it. */
#define SKELETON_JSON "{\"starterPacks\":[{\"uri\":\"" PACK_URI "\"}]}"
#define HYDRATE_JSON "{\"starterPacks\":[{\"uri\":\"" PACK_URI "\",\"cid\":\"bafyreiabc\"," \
  "\"record\":{\"name\":\"Rust starter\"},\"creator\":{\"did\":\"" DID "\",\"handle\":\"alice.test\"}}]}"

typedef struct
{
  AmDaemon *daemon;
  void (*body) (gpointer fixture);
  AmFakeServer *appview;
  gint searches;        /* requests the AppView received */
  gint polls;           /* notification polls run */
  gint refreshes;       /* timed list refreshes run */
  gint busy;            /* polls and refreshes in flight: must never exceed 1 */
  gint overlaps;        /* times a job started while another was in flight */
  GMutex lock;
  GPtrArray *opened;    /* URLs the daemon asked to open, guarded by lock */
  AmPlugins *plugins;   /* borrowed by the daemon: NULL unless a case loads some */
} Fixture;

static gboolean
have_private_bus (void)
{
  return g_getenv ("AM_TEST_PRIVATE_BUS") != NULL;
}

static void
fake_appview (const AmFakeRequest *request, AmFakeReply *reply, gpointer user_data)
{
  gint *searches = user_data;

  reply->status = 200;
  reply->headers = g_strdup ("Content-Type: application/json\r\n");
  if (g_str_has_prefix (request->target, "/xrpc/app.bsky.actor.searchActorsTypeahead"))
    {
      g_atomic_int_inc (searches);
      reply->body = g_strdup (TYPEAHEAD_JSON);
    }
  else if (g_str_has_prefix (request->target, "/xrpc/app.bsky.unspecced.searchStarterPacksSkeleton"))
    {
      g_atomic_int_inc (searches);
      reply->body = g_strdup (SKELETON_JSON);
    }
  else
    reply->body = g_strdup (HYDRATE_JSON);
}

/* The opener the daemon uses in place of a browser: it records the URL only. */
static gboolean
record_open (const gchar *url, gpointer user_data, GError **error)
{
  (void) error;
  Fixture *f = user_data;

  g_mutex_lock (&f->lock);
  g_ptr_array_add (f->opened, g_strdup (url));
  g_mutex_unlock (&f->lock);
  return TRUE;
}

static gpointer
client_thread (gpointer user_data)
{
  Fixture *f = user_data;

  f->body (f);
  am_daemon_quit (f->daemon);
  return NULL;
}

/* A bus call to the daemon. Any failure is a test failure. */
static GVariant *
call (GDBusConnection *conn, const gchar *path, const gchar *iface, const gchar *method,
      GVariant *params, const gchar *reply_type)
{
  g_autoptr (GError) error = NULL;
  GVariant *reply = g_dbus_connection_call_sync (conn, AM_DAEMON_BUS_NAME, path, iface, method, params,
                                                 G_VARIANT_TYPE (reply_type), G_DBUS_CALL_FLAGS_NONE,
                                                 10000, NULL, &error);

  g_assert_no_error (error);
  g_assert_nonnull (reply);
  return reply;
}

#define GNOME_IFACE "org.gnome.Shell.SearchProvider2"
#define KRUNNER_IFACE "org.kde.krunner1"

static void
wait_for_daemon (GDBusConnection *conn)
{
  for (gint i = 0; i < 500; i++)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (GVariant) reply = g_dbus_connection_call_sync (conn, AM_DAEMON_BUS_NAME, AM_DAEMON_KRUNNER_PATH,
                                                                KRUNNER_IFACE, "Actions", NULL,
                                                                G_VARIANT_TYPE ("(a(sss))"),
                                                                G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &error);
      if (reply != NULL)
        return;
      g_usleep (10 * 1000);
    }
  g_error ("the daemon did not take %s", AM_DAEMON_BUS_NAME);
}

/* GetInitialResultSet or GetSubsearchResultSet, which takes the terms last. */
static GStrv
gnome_ids (GDBusConnection *conn, const gchar *method, const gchar *terms)
{
  const gchar *none[] = { NULL };
  const gchar *words[] = { terms, NULL };
  g_autoptr (GVariant) reply = NULL;
  GStrv ids = NULL;

  if (g_strcmp0 (method, "GetSubsearchResultSet") == 0)
    reply = call (conn, AM_DAEMON_GNOME_PATH, GNOME_IFACE, method,
                  g_variant_new ("(^as^as)", none, words), "(as)");
  else
    reply = call (conn, AM_DAEMON_GNOME_PATH, GNOME_IFACE, method,
                  g_variant_new ("(^as)", words), "(as)");
  g_variant_get (reply, "(^as)", &ids);
  return ids;
}

static void
expect_ids (GStrv ids, const gchar *expected)
{
  g_assert_nonnull (ids);
  if (expected == NULL)
    g_assert_cmpuint (g_strv_length (ids), ==, 0);
  else
    {
      g_assert_cmpuint (g_strv_length (ids), ==, 1);
      g_assert_cmpstr (ids[0], ==, expected);
    }
}

static void
bus_body (gpointer user_data)
{
  Fixture *f = user_data;
  g_autoptr (GDBusConnection) conn = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
  const gchar *none[] = { NULL };
  const gchar *alice[] = { "@alice smith", NULL };
  const gchar *holiday[] = { "holiday", NULL };
  const gchar *did_list[] = { DID, NULL };

  g_assert_nonnull (conn);
  wait_for_daemon (conn);

  /* An unmarked query and a too-short one send nothing to the AppView (the search gate). */
  g_auto (GStrv) ids = gnome_ids (conn, "GetInitialResultSet", "alice");
  expect_ids (ids, NULL);
  g_clear_pointer (&ids, g_strfreev);
  ids = gnome_ids (conn, "GetInitialResultSet", "@a");
  expect_ids (ids, NULL);
  g_clear_pointer (&ids, g_strfreev);
  g_assert_cmpint (g_atomic_int_get (&f->searches), ==, 0);

  /* A marked query is searched once, and the match is cached for the metas. */
  ids = gnome_ids (conn, "GetInitialResultSet", "@alice");
  expect_ids (ids, DID);
  g_clear_pointer (&ids, g_strfreev);
  g_assert_cmpint (g_atomic_int_get (&f->searches), ==, 1);

  {
    g_autoptr (GVariant) reply = call (conn, AM_DAEMON_GNOME_PATH, GNOME_IFACE, "GetResultMetas",
                                       g_variant_new ("(^as)", did_list), "(aa{sv})");
    g_autoptr (GVariant) metas = g_variant_get_child_value (reply, 0);
    const gchar *name = NULL, *description = NULL, *id = NULL;

    g_assert_cmpuint (g_variant_n_children (metas), ==, 1);
    g_autoptr (GVariant) meta = g_variant_get_child_value (metas, 0);
    g_assert_true (g_variant_lookup (meta, "id", "&s", &id));
    g_assert_true (g_variant_lookup (meta, "name", "&s", &name));
    g_assert_true (g_variant_lookup (meta, "description", "&s", &description));
    g_assert_cmpstr (id, ==, DID);
    g_assert_cmpstr (name, ==, "Alice");
    g_assert_cmpstr (description, ==, "@alice.test");
  }

  /* The subsearch takes its terms from the second argument. */
  ids = gnome_ids (conn, "GetSubsearchResultSet", "@alice");
  expect_ids (ids, DID);
  g_clear_pointer (&ids, g_strfreev);
  g_assert_cmpint (g_atomic_int_get (&f->searches), ==, 2);

  /* KRunner: an unmarked query gives no rows and sends nothing; a marked one gives a row. */
  {
    g_autoptr (GVariant) reply = call (conn, AM_DAEMON_KRUNNER_PATH, KRUNNER_IFACE, "Match",
                                       g_variant_new ("(s)", "alice"), "(a(sssida{sv}))");
    g_autoptr (GVariant) rows = g_variant_get_child_value (reply, 0);

    g_assert_cmpuint (g_variant_n_children (rows), ==, 0);
    g_assert_cmpint (g_atomic_int_get (&f->searches), ==, 2);
  }
  {
    g_autoptr (GVariant) reply = call (conn, AM_DAEMON_KRUNNER_PATH, KRUNNER_IFACE, "Match",
                                       g_variant_new ("(s)", "@alice"), "(a(sssida{sv}))");
    g_autoptr (GVariant) rows = g_variant_get_child_value (reply, 0);
    g_autoptr (GVariant) row = NULL;
    g_autoptr (GVariant) extra = NULL;
    const gchar *did = NULL, *title = NULL, *subtext = NULL;

    g_assert_cmpuint (g_variant_n_children (rows), ==, 1);
    row = g_variant_get_child_value (rows, 0);
    g_variant_get_child (row, 0, "&s", &did);
    g_variant_get_child (row, 1, "&s", &title);
    extra = g_variant_get_child_value (row, 5);
    g_assert_true (g_variant_lookup (extra, "subtext", "&s", &subtext));
    g_assert_cmpstr (did, ==, DID);
    g_assert_cmpstr (title, ==, "Alice");
    g_assert_cmpstr (subtext, ==, "@alice.test");
    g_assert_cmpint (g_atomic_int_get (&f->searches), ==, 3);
  }
  g_variant_unref (call (conn, AM_DAEMON_KRUNNER_PATH, KRUNNER_IFACE, "Actions", NULL, "(a(sss))"));

  /* Starter packs: a % query goes to the skeleton (one search), then hydrates, and the pack is
   * the one row, whose id is its at:// URI. */
  {
    g_auto (GStrv) ids = gnome_ids (conn, "GetInitialResultSet", "%rust");

    g_assert_cmpuint (g_strv_length (ids), ==, 1);
    g_assert_cmpstr (ids[0], ==, PACK_URI);
    g_assert_cmpint (g_atomic_int_get (&f->searches), ==, 4);
  }

  /* Opening: a profile from KRunner and from the search provider, and a search page. */
  g_variant_unref (call (conn, AM_DAEMON_KRUNNER_PATH, KRUNNER_IFACE, "Run",
                         g_variant_new ("(ss)", DID, ""), "()"));
  g_variant_unref (call (conn, AM_DAEMON_GNOME_PATH, GNOME_IFACE, "ActivateResult",
                         g_variant_new ("(s^asu)", DID, none, 0u), "()"));
  g_variant_unref (call (conn, AM_DAEMON_GNOME_PATH, GNOME_IFACE, "LaunchSearch",
                         g_variant_new ("(^asu)", alice, 0u), "()"));
  g_variant_unref (call (conn, AM_DAEMON_GNOME_PATH, GNOME_IFACE, "LaunchSearch",
                         g_variant_new ("(^asu)", holiday, 0u), "()"));

  g_mutex_lock (&f->lock);
  g_assert_cmpuint (f->opened->len, ==, 3);
  g_assert_cmpstr (g_ptr_array_index (f->opened, 0), ==, PROFILE_URL);
  g_assert_cmpstr (g_ptr_array_index (f->opened, 1), ==, PROFILE_URL);
  g_assert_cmpstr (g_ptr_array_index (f->opened, 2), ==, WEB_CLIENT "/search?q=alice%20smith");
  g_mutex_unlock (&f->lock);
}

static void
poll_body (gpointer user_data)
{
  Fixture *f = user_data;

  for (gint i = 0; i < 500 && g_atomic_int_get (&f->polls) == 0; i++)
    g_usleep (10 * 1000);
  g_assert_cmpint (g_atomic_int_get (&f->polls), >, 0);
}

/* The first poll fails as a temporary error, the rest succeed. */
static gint
poll_once (gpointer user_data, GError **error)
{
  Fixture *f = user_data;

  if (g_atomic_int_add (&f->polls, 1) == 0)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_TEMPORARY, "offline");
      return -1;
    }
  return 0;
}

/* The daemon gives the name back asynchronously, so wait until the bus no longer owns it
 * before the next daemon asks for it. */
static void
wait_name_free (void)
{
  g_autoptr (GDBusConnection) conn = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);

  for (gint i = 0; i < 500; i++)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (GVariant) reply = g_dbus_connection_call_sync (conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                                "org.freedesktop.DBus", "NameHasOwner",
                                                                g_variant_new ("(s)", AM_DAEMON_BUS_NAME),
                                                                G_VARIANT_TYPE ("(b)"), G_DBUS_CALL_FLAGS_NONE,
                                                                1000, NULL, &error);
      gboolean owned = TRUE;

      g_assert_no_error (error);
      g_variant_get (reply, "(b)", &owned);
      if (!owned)
        return;
      g_usleep (10 * 1000);
    }
  g_error ("the bus still owns %s", AM_DAEMON_BUS_NAME);
}

/* Build a daemon with the fake AppView, run it with body on a client thread, and check it quit. */
static void
run_fixture_refresh (Fixture *f, AmDaemonPollFunc poll, AmDaemonRefreshFunc refresh, guint refresh_seconds,
                     guint idle_exit_seconds, void (*body) (gpointer))
{
  g_autoptr (GError) error = NULL;
  gchar *url;
  AmDaemonConfig config = { 0 };
  GThread *client;
  gint rc;

  g_mutex_init (&f->lock);
  f->opened = g_ptr_array_new_with_free_func (g_free);
  f->appview = am_fake_server_new (fake_appview, &f->searches);
  url = am_fake_server_url (f->appview);
  config.searcher = am_searcher_new (url, NULL);
  config.web_client = WEB_CLIENT;
  config.poll_seconds = 60;
  config.poll = poll;
  config.poll_data = f;
  config.refresh = refresh;
  config.refresh_data = f;
  config.refresh_seconds = refresh_seconds;
  config.open = record_open;
  config.open_data = f;
  config.idle_exit_seconds = idle_exit_seconds;
  config.plugins = f->plugins;
  f->daemon = am_daemon_new (&config, &error);
  g_assert_no_error (error);
  g_assert_nonnull (f->daemon);
  f->body = body;

  client = g_thread_new ("daemon-client", client_thread, f);
  rc = am_daemon_run (f->daemon, &error);
  g_assert_no_error (error);
  g_assert_cmpint (rc, ==, 0);
  g_thread_join (client);
  wait_name_free ();

  am_daemon_free (f->daemon);
  am_fake_server_free (f->appview);
  g_free (url);
  g_ptr_array_unref (f->opened);
  g_mutex_clear (&f->lock);
}

static void
run_fixture (Fixture *f, AmDaemonPollFunc poll, guint idle_exit_seconds, void (*body) (gpointer))
{
  run_fixture_refresh (f, poll, NULL, 0, idle_exit_seconds, body);
}

static void
test_bus_search_and_open (void)
{
  Fixture f = { 0 };

  if (!have_private_bus ())
    g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
  run_fixture (&f, NULL, 600, bus_body);
}

/* The plugin writes this file each time it runs, so a case can tell whether it was asked. */
static gchar *plugin_ran;

/* The search hook on the bus: a plugin's rows come after the built-in ones, a plugin's broken
 * row is dropped, an unmarked query runs no plugin, and a plugin row opens its record. */
static void
plugin_bus_body (gpointer user_data)
{
  Fixture *f = user_data;
  g_autoptr (GDBusConnection) conn = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
  g_autoptr (GError) error = NULL;
  g_autofree gchar *expected = NULL;
  g_auto (GStrv) ids = NULL;
  const gchar *none[] = { NULL };
  const gchar *plugin_ids[] = { PLUGIN_URI, NULL };

  g_assert_nonnull (conn);
  wait_for_daemon (conn);

  ids = gnome_ids (conn, "GetInitialResultSet", "alice");
  expect_ids (ids, NULL);
  g_clear_pointer (&ids, g_strfreev);
  g_assert_false (g_file_test (plugin_ran, G_FILE_TEST_EXISTS));

  ids = gnome_ids (conn, "GetInitialResultSet", "@alice");
  g_assert_cmpuint (g_strv_length (ids), ==, 2);
  g_assert_cmpstr (ids[0], ==, DID);
  g_assert_cmpstr (ids[1], ==, PLUGIN_URI);
  g_clear_pointer (&ids, g_strfreev);

  {
    g_autoptr (GVariant) reply = call (conn, AM_DAEMON_GNOME_PATH, GNOME_IFACE, "GetResultMetas",
                                       g_variant_new ("(^as)", plugin_ids), "(aa{sv})");
    g_autoptr (GVariant) metas = g_variant_get_child_value (reply, 0);
    g_autoptr (GVariant) meta = NULL;
    const gchar *name = NULL, *description = NULL;

    g_assert_cmpuint (g_variant_n_children (metas), ==, 1);
    meta = g_variant_get_child_value (metas, 0);
    g_assert_true (g_variant_lookup (meta, "name", "&s", &name));
    g_assert_true (g_variant_lookup (meta, "description", "&s", &description));
    g_assert_cmpstr (name, ==, "Plugin row");
    g_assert_cmpstr (description, ==, "from a plugin");
  }

  {
    g_autoptr (GVariant) reply = call (conn, AM_DAEMON_KRUNNER_PATH, KRUNNER_IFACE, "Match",
                                       g_variant_new ("(s)", "@alice"), "(a(sssida{sv}))");
    g_autoptr (GVariant) rows = g_variant_get_child_value (reply, 0);
    g_autoptr (GVariant) first = NULL;
    g_autoptr (GVariant) second = NULL;
    const gchar *id = NULL;
    gdouble first_rank = 0, second_rank = 0;

    g_assert_cmpuint (g_variant_n_children (rows), ==, 2);
    first = g_variant_get_child_value (rows, 0);
    second = g_variant_get_child_value (rows, 1);
    g_variant_get_child (first, 4, "d", &first_rank);
    g_variant_get_child (second, 4, "d", &second_rank);
    g_variant_get_child (second, 0, "&s", &id);
    g_assert_cmpstr (id, ==, PLUGIN_URI);
    g_assert_cmpfloat (first_rank, >, second_rank);
  }

  g_variant_unref (call (conn, AM_DAEMON_GNOME_PATH, GNOME_IFACE, "ActivateResult",
                         g_variant_new ("(s^asu)", PLUGIN_URI, none, 0u), "()"));
  expected = am_links_web_url (PLUGIN_URI, WEB_CLIENT, &error);
  g_assert_no_error (error);
  g_mutex_lock (&f->lock);
  g_assert_cmpuint (f->opened->len, ==, 1);
  g_assert_cmpstr (g_ptr_array_index (f->opened, 0), ==, expected);
  g_mutex_unlock (&f->lock);
}

static void
test_bus_plugin_rows (void)
{
  Fixture f = { 0 };
  g_autofree gchar *dir = g_dir_make_tmp ("am-daemon-plugin-XXXXXX", NULL);
  g_autofree gchar *path = g_build_filename (dir, "finder", NULL);
  g_autofree gchar *manifest = g_strconcat (path, ".json", NULL);
  g_autofree gchar *script = NULL;
  const gchar *enabled[] = { "finder", NULL };

  if (!have_private_bus ())
    {
      g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
      return;
    }
  plugin_ran = g_build_filename (dir, "ran", NULL);
  script = g_strdup_printf ("#!/bin/sh\necho x >> '%s'\nread line\necho '{\"protocol\":1,\"results\":["
                            "{\"title\":\"Plugin row\",\"subtitle\":\"from a plugin\",\"uri\":\"%s\"},"
                            "{\"title\":\"Broken\",\"subtitle\":\"x\",\"uri\":\"not-a-uri\"}]}'\n",
                            plugin_ran, PLUGIN_URI);
  g_assert_true (g_file_set_contents (path, script, -1, NULL));
  g_assert_cmpint (g_chmod (path, 0755), ==, 0);
  g_assert_true (g_file_set_contents (manifest, "{\"name\":\"finder\",\"protocol\":1,\"hooks\":[\"search\"]}", -1, NULL));
  /* Pin the mode: the loader refuses group-writable manifests, and the umask varies by host. */
  g_assert_cmpint (g_chmod (manifest, 0644), ==, 0);
  f.plugins = am_plugins_load (dir, enabled, 0);
  g_assert_true (am_plugins_is_active (f.plugins, "finder"));

  run_fixture (&f, NULL, 600, plugin_bus_body);
  am_plugins_free (f.plugins);
  g_assert_true (g_file_test (plugin_ran, G_FILE_TEST_EXISTS));
  g_remove (plugin_ran);
  g_clear_pointer (&plugin_ran, g_free);
  g_remove (path);
  g_remove (manifest);
  g_rmdir (dir);
}

static void
test_notifications_poll (void)
{
  Fixture f = { 0 };

  if (!have_private_bus ())
    g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
  run_fixture (&f, poll_once, 0, poll_body);
  g_assert_cmpint (g_atomic_int_get (&f.polls), >, 0);
}

/* Polls and refreshes share one worker, so a job never starts while another runs. */
static void
enter_job (Fixture *f)
{
  if (g_atomic_int_add (&f->busy, 1) != 0)
    g_atomic_int_inc (&f->overlaps);
}

static void
leave_job (Fixture *f)
{
  g_atomic_int_add (&f->busy, -1);
}

static gint
poll_checked (gpointer user_data, GError **error)
{
  Fixture *f = user_data;

  (void) error;
  enter_job (f);
  g_usleep (5 * 1000);
  g_atomic_int_inc (&f->polls);
  leave_job (f);
  return 0;
}

/* The first refresh fails (the AppView is down); the timer must keep going regardless. */
static gboolean
refresh_flaky (gpointer user_data, GError **error)
{
  Fixture *f = user_data;
  gboolean fail;

  enter_job (f);
  fail = g_atomic_int_add (&f->refreshes, 1) == 0;
  g_usleep (5 * 1000);
  leave_job (f);
  if (fail)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_TEMPORARY, "lists offline");
      return FALSE;
    }
  return TRUE;
}

static void
refresh_body (gpointer user_data)
{
  Fixture *f = user_data;

  /* Refreshes come one second apart; the poll runs at start (its interval is at least a
   * minute, so only the first runs here). Wait for the refreshes. */
  for (gint i = 0; i < 500 && g_atomic_int_get (&f->refreshes) < 3; i++)
    g_usleep (10 * 1000);
  g_assert_cmpint (g_atomic_int_get (&f->refreshes), >=, 3);
  g_assert_cmpint (g_atomic_int_get (&f->polls), >=, 1);
  g_assert_cmpint (g_atomic_int_get (&f->overlaps), ==, 0);
}

static void
test_refresh_timer_runs_and_survives_failure (void)
{
  Fixture f = { 0 };

  if (!have_private_bus ())
    g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
  run_fixture_refresh (&f, poll_checked, refresh_flaky, 1, 0, refresh_body);
}

static void
test_idle_quit_without_notifications (void)
{
  g_autoptr (GError) error = NULL;
  AmDaemonConfig config = { 0 };
  AmDaemon *daemon;
  gint64 start;

  if (!have_private_bus ())
    g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
  config.searcher = am_searcher_new (NULL, NULL);
  config.idle_exit_seconds = 1;
  daemon = am_daemon_new (&config, &error);
  g_assert_no_error (error);
  start = g_get_monotonic_time ();
  /* Nothing calls the daemon, so it quits by itself after the idle timeout. */
  g_assert_cmpint (am_daemon_run (daemon, &error), ==, 0);
  g_assert_no_error (error);
  g_assert_cmpint (g_get_monotonic_time () - start, <, 60 * G_USEC_PER_SEC);
  wait_name_free ();
  am_daemon_free (daemon);
}

static void
on_name_acquired (GDBusConnection *connection, const gchar *name, gpointer user_data)
{
  (void) connection;
  (void) name;
  *(gboolean *) user_data = TRUE;
}

static void
test_name_taken_exits (void)
{
  g_autoptr (GError) error = NULL;
  AmDaemonConfig config = { 0 };
  AmDaemon *daemon;
  gboolean owned = FALSE;
  guint owner;

  if (!have_private_bus ())
    g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
  /* Another process owns the name first. */
  owner = g_bus_own_name (G_BUS_TYPE_SESSION, AM_DAEMON_BUS_NAME, G_BUS_NAME_OWNER_FLAGS_NONE,
                          NULL, on_name_acquired, NULL, &owned, NULL);
  for (gint i = 0; i < 500 && !owned; i++)
    g_main_context_iteration (NULL, FALSE), g_usleep (10 * 1000);
  g_assert_true (owned);

  config.searcher = am_searcher_new (NULL, NULL);
  config.idle_exit_seconds = 600;
  daemon = am_daemon_new (&config, &error);
  g_assert_no_error (error);
  /* The daemon is refused the name, logs, and returns without an error. */
  g_assert_cmpint (am_daemon_run (daemon, &error), ==, 0);
  g_assert_no_error (error);
  am_daemon_free (daemon);
  g_bus_unown_name (owner);
}

static void
test_config_and_retry (void)
{
  g_autoptr (GError) error = NULL;

  g_assert_null (am_daemon_new (NULL, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);

  /* Python: min(MAX_POLL, backoff * 2) after each temporary error. */
  g_assert_cmpuint (am_daemon_retry_delay (60), ==, 120);
  g_assert_cmpuint (am_daemon_retry_delay (120), ==, 240);
  g_assert_cmpuint (am_daemon_retry_delay (1000), ==, AM_DAEMON_MAX_POLL);
  g_assert_cmpuint (am_daemon_retry_delay (AM_DAEMON_MAX_POLL), ==, AM_DAEMON_MAX_POLL);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/daemon/config-and-retry", test_config_and_retry);
  g_test_add_func ("/daemon/bus-search-and-open", test_bus_search_and_open);
  g_test_add_func ("/daemon/bus-plugin-rows", test_bus_plugin_rows);
  g_test_add_func ("/daemon/notifications-poll", test_notifications_poll);
  g_test_add_func ("/daemon/idle-quit", test_idle_quit_without_notifications);
  g_test_add_func ("/daemon/name-taken-exits", test_name_taken_exits);
  g_test_add_func ("/daemon/refresh-timer", test_refresh_timer_runs_and_survives_failure);
  return g_test_run ();
}
