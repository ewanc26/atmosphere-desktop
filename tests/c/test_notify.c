/* Ports the notification tests of the Python desktop tests (Notifications,
 * NotificationState and DesktopNotifier) to the C notify module.
 *
 * The AppView and PDS are a local fake (am-fake-server) that answers createSession
 * and listNotifications. The notification server is a fake org.freedesktop.Notifications
 * served on the private session bus that tests/c/private-bus.sh sets up. The D-Bus
 * cases are skipped without that bus. The gsettings checks run a fake gsettings from
 * a throwaway PATH entry. Nothing here touches a real PDS, the host's session bus or
 * the user's gsettings. */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

#include "notify.h"
#include "plugin.h"
#include "session.h"
#include "keyring.h"
#include "am-fake-server.h"
#include "am-test-util.h"

#define DID "did:plc:abcdefghijklmnopqrstuvwx"
#define OTHER "did:plc:otherotherotherother2222"
#define PASSWORD "app-pass"
#define WEB "https://bsky.app"
#define NOTIF_NSID "app.bsky.notification.listNotifications"
#define NOTIF_BUS_NAME "org.freedesktop.Notifications"
#define NOTIF_PATH "/org/freedesktop/Notifications"
#define NOTIF_IFACE "org.freedesktop.Notifications"

/* ----- the fake AppView and PDS ------------------------------------------ */

typedef struct
{
  gchar *notes;                 /* the JSON members of "notifications", without brackets */
  guint status;                 /* listNotifications answers with this (200 when 0) */
  void (*hook) (gpointer data); /* run on the server thread during a fetch */
  gpointer hook_data;
  gchar *mutes;                 /* getMutes "mutes" members, without brackets (empty when NULL) */
  gchar *blocks;                /* getBlocks "blocks" members, without brackets */
  gchar *mutes_page2;           /* when set, getMutes is paged: this is the second page */
  guint list_status;            /* getMutes and getBlocks answer with this (200 when 0) */
  gchar *prefs;                 /* getPreferences body (an empty preferences list when NULL) */
  guint prefs_status;           /* getPreferences answers with this (200 when 0) */
} FakePds;

static void
handle_pds (const AmFakeRequest *request, AmFakeReply *reply, gpointer user_data)
{
  FakePds *fake = user_data;

  if (g_str_has_prefix (request->target, "/xrpc/com.atproto.server.createSession") ||
      g_str_has_prefix (request->target, "/xrpc/com.atproto.server.getSession"))
    {
      /* getSession answers too: label moderation restores the session with it (wf_agent_restore). */
      reply->status = 200;
      reply->body = g_strdup_printf ("{\"did\":\"%s\",\"handle\":\"alice.test\","
                                     "\"accessJwt\":\"access1\",\"refreshJwt\":\"refresh1\"}", DID);
    }
  else if (g_str_has_prefix (request->target, "/xrpc/" NOTIF_NSID))
    {
      if (fake->hook != NULL)
        fake->hook (fake->hook_data);
      reply->status = fake->status != 0 ? fake->status : 200;
      reply->body = g_strdup_printf ("{\"notifications\":[%s]}", fake->notes != NULL ? fake->notes : "");
    }
  else if (g_str_has_prefix (request->target, "/xrpc/app.bsky.graph.getMutes"))
    {
      /* A second page is asked for with the cursor the first page gave. */
      gboolean second = strstr (request->target, "cursor=page2") != NULL;

      reply->status = fake->list_status != 0 ? fake->list_status : 200;
      if (second)
        reply->body = g_strdup_printf ("{\"mutes\":[%s]}", fake->mutes_page2 != NULL ? fake->mutes_page2 : "");
      else if (fake->mutes_page2 != NULL)
        reply->body = g_strdup_printf ("{\"mutes\":[%s],\"cursor\":\"page2\"}",
                                       fake->mutes != NULL ? fake->mutes : "");
      else
        reply->body = g_strdup_printf ("{\"mutes\":[%s]}", fake->mutes != NULL ? fake->mutes : "");
    }
  else if (g_str_has_prefix (request->target, "/xrpc/app.bsky.graph.getBlocks"))
    {
      reply->status = fake->list_status != 0 ? fake->list_status : 200;
      reply->body = g_strdup_printf ("{\"blocks\":[%s]}", fake->blocks != NULL ? fake->blocks : "");
    }
  else if (g_str_has_prefix (request->target, "/xrpc/com.atproto.repo.getRecord"))
    {
      /* A labeler service record for label moderation (one per subscribed labeler). */
      reply->status = 200;
      reply->body = g_strdup ("{\"uri\":\"at://did:plc:ar7c4by46qjdydhdevvrndac/app.bsky.labeler.service/self\","
                              "\"cid\":\"bafyreilabeler\",\"value\":{\"$type\":\"app.bsky.labeler.service\","
                              "\"policies\":{\"labelValues\":[\"graphic-media\"],\"labelValueDefinitions\":["
                              "{\"identifier\":\"graphic-media\",\"blurs\":\"media\",\"severity\":\"alert\","
                              "\"defaultSetting\":\"warn\",\"adultOnly\":false,\"locales\":[{\"lang\":\"en\","
                              "\"name\":\"Graphic Media\",\"description\":\"Graphic media\"}]}]},"
                              "\"createdAt\":\"2026-12-15T00:00:00Z\"}}");
    }
  else if (g_str_has_prefix (request->target, "/xrpc/app.bsky.actor.getPreferences"))
    {
      reply->status = fake->prefs_status != 0 ? fake->prefs_status : 200;
      reply->body = g_strdup (fake->prefs != NULL ? fake->prefs : "{\"preferences\":[]}");
    }
  else
    {
      reply->status = 404;
      reply->body = g_strdup ("{\"error\":\"NotFound\"}");
    }
}

/* One notification as the AppView sends it. extra starts with a comma, or is NULL. */
static gchar *
note_full (const gchar *reason, guint at, const gchar *indexed, const gchar *extra)
{
  gchar *stamp = indexed != NULL ? g_strdup (indexed) : g_strdup_printf ("2026-12-15T10:00:%02uZ", at);
  gchar *json = g_strdup_printf ("{\"uri\":\"at://%s/app.bsky.feed.post/r%u\",\"reason\":\"%s\","
                                 "\"indexedAt\":\"%s\",\"author\":{\"did\":\"%s\",\"handle\":\"bob.test\","
                                 "\"displayName\":\"Bob\"},\"record\":{\"text\":\"hello <b>there</b>\"}%s}",
                                 OTHER, at, reason, stamp, OTHER, extra != NULL ? extra : "");

  g_free (stamp);
  return json;
}

static gchar *
note (const gchar *reason, guint at)
{
  return note_full (reason, at, NULL, NULL);
}

static gchar *
text_copy (const gchar *text)
{
  return g_strdup (text);
}

/* Join notes with commas. Every part is freed. */
static gchar *
notes_join (gchar *first, ...)
{
  GString *out = g_string_new (NULL);
  va_list ap;
  gchar *part = first;

  va_start (ap, first);
  while (part != NULL)
    {
      if (out->len > 0)
        g_string_append_c (out, ',');
      g_string_append (out, part);
      g_free (part);
      part = va_arg (ap, gchar *);
    }
  va_end (ap);
  return g_string_free (out, FALSE);
}

#define JOIN(...) notes_join (__VA_ARGS__, NULL)

/* ----- fixture ----------------------------------------------------------- */

typedef struct
{
  FakePds pds;
  AmFakeServer *server;
  AmAtprotoIdentity ident;
  AmKeyring *store;
  AmSession *session;
  AmNotifyCursor *cursor;
  gchar *dir;
  gchar *state_path;
  gchar *lock_path;
  AmNotifyAccounts *accounts; /* the mute and block lists, as the daemon keeps them */
  GPtrArray *shown;          /* AmNotifyItem * of what show() received */
  gboolean fail_all;         /* show() fails for every item */
  const gchar *fail_on;      /* show() fails for an item whose summary contains this */
} Fixture;

static void
free_item (gpointer data)
{
  AmNotifyItem *item = data;

  am_notify_item_clear (item);
  g_free (item);
}

static gboolean
show_collect (const AmNotifyItem *item, gpointer user_data, GError **error)
{
  Fixture *f = user_data;
  AmNotifyItem *copy;

  if (f->fail_all || (f->fail_on != NULL && strstr (item->summary, f->fail_on) != NULL))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "notification server went away");
      return FALSE;
    }
  copy = g_new0 (AmNotifyItem, 1);
  copy->summary = g_strdup (item->summary);
  copy->body = g_strdup (item->body);
  copy->url = g_strdup (item->url);
  copy->indexed_at = g_strdup (item->indexed_at);
  copy->reason = g_strdup (item->reason);
  copy->icon_url = g_strdup (item->icon_url);
  g_ptr_array_add (f->shown, copy);
  return TRUE;
}

static void
fixture_setup (Fixture *f, gconstpointer data)
{
  GError *error = NULL;

  (void) data;
  f->dir = g_dir_make_tmp ("am-notify-XXXXXX", &error);
  g_assert_no_error (error);
  f->state_path = g_build_filename (f->dir, AM_NOTIFY_STATE_FILE, NULL);
  f->lock_path = g_strconcat (f->state_path, ".lock", NULL);
  f->server = am_fake_server_new (handle_pds, &f->pds);
  f->ident.did = g_strdup (DID);
  f->ident.handle = g_strdup ("alice.test");
  f->ident.pds = am_fake_server_url (f->server);
  f->store = am_keyring_new_memory ();
  f->session = am_session_login (&f->ident, f->store, PASSWORD, NULL, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  g_assert_nonnull (f->session);
  f->cursor = am_notify_cursor_new (f->dir, &error);
  g_assert_no_error (error);
  f->accounts = am_notify_accounts_new ();
  f->shown = g_ptr_array_new_with_free_func (free_item);
}

static void
fixture_teardown (Fixture *f, gconstpointer data)
{
  (void) data;
  am_session_free (f->session);
  am_notify_cursor_free (f->cursor);
  am_notify_accounts_free (f->accounts);
  am_fake_server_free (f->server);
  am_keyring_free (f->store);
  g_free (f->ident.did);
  g_free (f->ident.handle);
  g_free (f->ident.pds);
  g_free (f->pds.notes);
  g_free (f->pds.mutes);
  g_free (f->pds.blocks);
  g_free (f->pds.mutes_page2);
  g_free (f->pds.prefs);
  g_ptr_array_unref (f->shown);
  g_unlink (f->state_path);
  g_unlink (f->lock_path);
  g_rmdir (f->dir);
  g_free (f->state_path);
  g_free (f->lock_path);
  g_free (f->dir);
}

/* Poll with the notifications in the fake's answer. Returns am_notify_poll's value. */
static gint
poll_notes (Fixture *f, gchar *notes, gboolean hold, gboolean drop, const gchar * const *muted, const gchar *did)
{
  GError *error = NULL;
  gint result;

  g_free (f->pds.notes);
  f->pds.notes = notes;
  result = am_notify_poll (f->session, f->cursor, WEB, show_collect, f, muted, f->accounts, hold, drop, did, &error);
  if (error != NULL)
    {
      /* A failed poll reports -1; the error is checked by the caller that expects one. */
      g_assert_cmpint (result, ==, -1);
      g_test_message ("DEBUG poll error: %s", error->message);
      g_error_free (error);
    }
  return result;
}

/* Poll again with the notifications the fake already holds. */
static gint
poll_current (Fixture *f, gboolean hold, gboolean drop, const gchar * const *muted, const gchar *did)
{
  GError *error = NULL;
  gint result = am_notify_poll (f->session, f->cursor, WEB, show_collect, f, muted, f->accounts, hold, drop, did, &error);

  if (error != NULL)
    {
      g_assert_cmpint (result, ==, -1);
      g_error_free (error);
    }
  return result;
}

static gchar *
state_read_text (Fixture *f)
{
  gchar *text = NULL;

  g_file_get_contents (f->state_path, &text, NULL, NULL);
  return text;
}

static void
state_write_text (Fixture *f, const gchar *text)
{
  GError *error = NULL;

  g_file_set_contents (f->state_path, text, -1, &error);
  g_assert_no_error (error);
}

static gchar *
cursor_value (Fixture *f)
{
  return am_notify_cursor_load (f->cursor, NULL);
}

static const gchar *
summary_at (Fixture *f, guint i)
{
  return ((AmNotifyItem *) g_ptr_array_index (f->shown, i))->summary;
}

static const AmNotifyItem *
shown_at (Fixture *f, guint i)
{
  return g_ptr_array_index (f->shown, i);
}

/* ----- the Notifications cases ------------------------------------------ */

static void
test_first_run_sets_cursor_without_showing (Fixture *f, gconstpointer data)
{
  gchar *cur;

  (void) data;
  g_assert_cmpint (poll_notes (f, JOIN (note ("like", 1), note ("reply", 2)), FALSE, FALSE, NULL, NULL), ==, 0);
  g_assert_cmpuint (f->shown->len, ==, 0);
  cur = cursor_value (f);
  g_assert_cmpstr (cur, ==, "2026-12-15T10:00:02Z");
  g_free (cur);
}

static void
test_first_run_with_no_notifications_still_shows_the_first_ones (Fixture *f, gconstpointer data)
{
  GDateTime *now = g_date_time_new_now_utc ();
  gchar *stamp = g_date_time_format (now, "%Y-%m-%dT%H:%M:%S.000Z");
  gchar *fresh;
  gchar *cur;

  (void) data;
  g_assert_cmpint (poll_notes (f, g_strdup (""), FALSE, FALSE, NULL, NULL), ==, 0);
  cur = cursor_value (f);
  g_assert_nonnull (cur);
  g_free (cur);
  fresh = note_full ("follow", 1, stamp, NULL);
  g_assert_cmpint (poll_notes (f, fresh, FALSE, FALSE, NULL, NULL), ==, 1);
  g_assert_cmpstr (summary_at (f, 0), ==, "Bob followed you");
  g_free (stamp);
  g_date_time_unref (now);
}

static void
test_only_new_shown_once (Fixture *f, gconstpointer data)
{
  gchar *notes_text;

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  notes_text = JOIN (note ("reply", 3), note ("follow", 2), note ("like", 1));
  g_assert_cmpint (poll_notes (f, notes_text, FALSE, FALSE, NULL, NULL), ==, 2);
  g_assert_cmpuint (f->shown->len, ==, 2);
  g_assert_cmpstr (summary_at (f, 0), ==, "Bob followed you");
  g_assert_cmpstr (summary_at (f, 1), ==, "Bob replied to you");
  g_assert_cmpstr (shown_at (f, 0)->url, ==, WEB "/profile/" OTHER);
  g_assert_cmpstr (shown_at (f, 1)->url, ==, WEB "/profile/" OTHER "/post/r3");
  /* The body is the record text, unescaped: escaping is the notifier's job. */
  g_assert_cmpstr (shown_at (f, 1)->body, ==, "hello <b>there</b>");
  g_assert_cmpint (poll_current (f, FALSE, FALSE, NULL, NULL), ==, 0);
}

static void
test_is_read_is_ignored (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  g_assert_cmpint (poll_notes (f,
                               JOIN (note ("mention", 4),
                                     note_full ("reply", 3, NULL, ",\"isRead\":true"),
                                     note_full ("follow", 2, NULL, ",\"isRead\":true")),
                               FALSE, FALSE, NULL, NULL), ==, 3);
}

static void
test_like_links_to_liked_post_without_body (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  poll_notes (f, note_full ("like", 2, NULL, ","
                            "\"reasonSubject\":\"at://" DID "/app.bsky.feed.post/mine\""),
              FALSE, FALSE, NULL, NULL);
  g_assert_cmpuint (f->shown->len, ==, 1);
  g_assert_cmpstr (shown_at (f, 0)->url, ==, WEB "/profile/" DID "/post/mine");
  g_assert_cmpstr (shown_at (f, 0)->body, ==, "");
}

static void
test_burst_is_summarised (Fixture *f, gconstpointer data)
{
  GString *burst = g_string_new (NULL);
  guint i;

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  for (i = 2; i < 12; i++)
    {
      gchar *one = note ("like", i);

      if (burst->len > 0)
        g_string_append_c (burst, ',');
      g_string_append (burst, one);
      g_free (one);
    }
  poll_notes (f, g_string_free (burst, FALSE), FALSE, FALSE, NULL, NULL);
  g_assert_cmpuint (f->shown->len, ==, 1);
  g_assert_cmpstr (summary_at (f, 0), ==, "10 new notifications");
  g_assert_cmpstr (shown_at (f, 0)->url, ==, WEB "/notifications");
}

static void
test_junk_ignored (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  poll_notes (f, JOIN (text_copy ("\"junk\""), text_copy ("{\"reason\":3}"),
                       text_copy ("{\"reason\":\"like\",\"indexedAt\":\"2026-12-15T10:00:05Z\","
                            "\"author\":\"x\",\"uri\":5,\"reasonSubject\":\"javascript:x\"}")),
              FALSE, FALSE, NULL, NULL);
  g_assert_cmpuint (f->shown->len, ==, 1);
  g_assert_cmpstr (summary_at (f, 0), ==, "Someone liked your post");
  g_assert_null (shown_at (f, 0)->url);
}

static void
test_failure_part_way_does_not_repeat_shown_ones (Fixture *f, gconstpointer data)
{
  gchar *cur;

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  f->fail_on = "replied";
  {
    GError *error = NULL;

    g_free (f->pds.notes);
    f->pds.notes = JOIN (note ("follow", 2), note ("reply", 3));
    g_assert_cmpint (am_notify_poll (f->session, f->cursor, WEB, show_collect, f, NULL, f->accounts, FALSE, FALSE, NULL, &error),
                     ==, -1);
    g_assert_error (error, AM_ERROR, AM_ERROR_FAILED);
    g_clear_error (&error);
  }
  cur = cursor_value (f);
  g_assert_cmpstr (cur, ==, "2026-12-15T10:00:02Z");
  g_free (cur);
  g_ptr_array_set_size (f->shown, 0);
  f->fail_on = NULL;
  g_assert_cmpint (poll_current (f, FALSE, FALSE, NULL, NULL), ==, 1);
  g_assert_cmpuint (f->shown->len, ==, 1);
  g_assert_cmpstr (summary_at (f, 0), ==, "Bob replied to you");
}

static void
test_offline_keeps_cursor (Fixture *f, gconstpointer data)
{
  gchar *cur;
  GError *error = NULL;

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  f->pds.status = 500;
  g_assert_cmpint (am_notify_poll (f->session, f->cursor, WEB, show_collect, f, NULL, f->accounts, FALSE, FALSE, NULL, &error),
                   ==, -1);
  g_assert_nonnull (error);
  g_clear_error (&error);
  f->pds.status = 0;
  cur = cursor_value (f);
  g_assert_cmpstr (cur, ==, "2026-12-15T10:00:01Z");
  g_free (cur);
}

static void
test_muted_type_is_skipped_but_cursor_advances (Fixture *f, gconstpointer data)
{
  GVariant *cfg = g_variant_new_parsed ("@a{sv} {'notification_types': <@a{sv} {'likes': <false>}>}");
  GStrv muted = am_notify_muted_reasons (cfg);
  gchar *cur;

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  g_assert_cmpint (poll_notes (f, JOIN (note ("like", 3), note ("mention", 2)), FALSE, FALSE,
                               (const gchar * const *) muted, NULL), ==, 1);
  g_assert_cmpuint (f->shown->len, ==, 1);
  g_assert_cmpstr (summary_at (f, 0), ==, "Bob mentioned you");
  cur = cursor_value (f);
  g_assert_cmpstr (cur, ==, "2026-12-15T10:00:03Z");
  g_free (cur);
  g_strfreev (muted);
  g_variant_unref (cfg);
}

static gchar *note_text (const gchar *reason, guint at, const gchar *author, const gchar *viewer,
                        const gchar *text);

/* A plugin that drops a notification keeps it from being shown, and the cursor still
 * moves past it (the same as a muted type). The plugin is a throwaway shell script in
 * the fixture's directory, enabled by name as the config would list it. */
static void
test_plugin_drop_is_not_shown_but_cursor_advances (Fixture *f, gconstpointer data)
{
  const gchar *enabled[] = { "spoiler-drop", NULL };
  gchar *script_path = g_build_filename (f->dir, "spoiler-drop", NULL);
  gchar *manifest_path = g_build_filename (f->dir, "spoiler-drop.json", NULL);
  const gchar *script = "#!/bin/sh\nread line\n"
                        "case \"$line\" in *spoiler*) echo '{\"protocol\":1,\"decision\":\"drop\"}' ;;\n"
                        "*) echo '{\"protocol\":1,\"decision\":\"keep\"}' ;; esac\n";
  AmPlugins *plugins;
  gchar *cur;

  (void) data;
  g_assert_true (g_file_set_contents (script_path, script, -1, NULL));
  g_assert_cmpint (g_chmod (script_path, 0755), ==, 0);
  g_assert_true (g_file_set_contents (manifest_path,
                                      "{\"name\":\"spoiler-drop\",\"protocol\":1,\"hooks\":[\"notification\"]}",
                                      -1, NULL));
  /* Pin the mode: the loader refuses group-writable manifests, and the umask varies by host. */
  g_assert_cmpint (g_chmod (manifest_path, 0644), ==, 0);
  plugins = am_plugins_load (f->dir, enabled, 0);
  am_notify_cursor_set_plugins (f->cursor, plugins);

  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  g_assert_cmpint (poll_notes (f, JOIN (note_text ("reply", 2, DID, NULL, "a big spoiler"),
                                        note_text ("reply", 3, DID, NULL, "hello there")),
                               FALSE, FALSE, NULL, NULL), ==, 1);
  g_assert_cmpuint (f->shown->len, ==, 1);
  cur = cursor_value (f);
  g_assert_cmpstr (cur, ==, "2026-12-15T10:00:03Z");
  g_free (cur);

  /* Nothing more to show: the dropped one is not held or shown on a later poll. */
  g_assert_cmpint (poll_current (f, FALSE, FALSE, NULL, NULL), ==, 0);
  g_assert_cmpuint (f->shown->len, ==, 1);

  am_notify_cursor_set_plugins (f->cursor, NULL);
  am_plugins_free (plugins);
  g_unlink (script_path);
  g_unlink (manifest_path);
  g_free (script_path);
  g_free (manifest_path);
}

static void
test_only_a_json_false_mutes (void)
{
  GVariant *string_false = g_variant_new_parsed (
      "@a{sv} {'notification_types': <@a{sv} {'likes': <'false'>, 'other': <false>}>}");
  GVariant *not_a_dict = g_variant_new_parsed ("@a{sv} {'notification_types': <@as []>}");
  GStrv muted;

  muted = am_notify_muted_reasons (string_false);
  g_assert_cmpuint (g_strv_length (muted), ==, 0);
  g_strfreev (muted);
  muted = am_notify_muted_reasons (not_a_dict);
  g_assert_cmpuint (g_strv_length (muted), ==, 0);
  g_strfreev (muted);
  g_variant_unref (string_false);
  g_variant_unref (not_a_dict);
}

static void
test_held_notifications_come_out_as_one_quiet_summary (Fixture *f, gconstpointer data)
{
  gchar *notes_text;

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  notes_text = JOIN (note ("reply", 3), note ("follow", 2), note ("like", 1));
  g_assert_cmpint (poll_notes (f, notes_text, TRUE, FALSE, NULL, NULL), ==, 2);
  g_assert_cmpint (poll_current (f, TRUE, FALSE, NULL, NULL), ==, 0);
  g_assert_cmpuint (f->shown->len, ==, 0);
  g_assert_cmpint (poll_current (f, FALSE, FALSE, NULL, NULL), ==, 2);
  g_assert_cmpuint (f->shown->len, ==, 1);
  g_assert_cmpstr (summary_at (f, 0), ==, "2 new notifications");
  g_assert_cmpuint (am_notify_urgency_for (shown_at (f, 0)->reason), ==, 0);
  g_ptr_array_set_size (f->shown, 0);
  g_assert_cmpint (poll_current (f, FALSE, FALSE, NULL, NULL), ==, 0);
  g_assert_cmpuint (f->shown->len, ==, 0);
}

static void
test_one_held_notification_comes_out_as_itself (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  poll_notes (f, note ("reply", 2), TRUE, FALSE, NULL, NULL);
  poll_notes (f, note ("reply", 2), FALSE, FALSE, NULL, NULL);
  g_assert_cmpuint (f->shown->len, ==, 1);
  g_assert_cmpstr (summary_at (f, 0), ==, "Bob replied to you");
  g_assert_cmpstr (shown_at (f, 0)->url, ==, WEB "/profile/" OTHER "/post/r2");
}

static void
test_long_hold_counts_everything_but_keeps_only_the_latest (Fixture *f, gconstpointer data)
{
  GHashTable *counts = NULL;
  GPtrArray *items = NULL;
  gdouble since;
  guint i;

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  for (i = 2; i < 12; i++)
    poll_notes (f, note ("like", i), TRUE, FALSE, NULL, NULL);
  g_assert_true (am_notify_cursor_load_held (f->cursor, &counts, &items, &since, NULL));
  g_assert_cmpuint (items->len, ==, 3);
  g_hash_table_unref (counts);
  g_ptr_array_unref (items);
  g_assert_cmpint (poll_notes (f, note ("follow", 12), FALSE, FALSE, NULL, NULL), ==, 11);
  g_assert_cmpuint (f->shown->len, ==, 1);
  g_assert_cmpstr (summary_at (f, 0), ==, "11 new notifications");
}

static void
test_failed_summary_keeps_what_was_held (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  poll_notes (f, JOIN (note ("reply", 3), note ("follow", 2)), TRUE, FALSE, NULL, NULL);
  f->fail_all = TRUE;
  g_assert_cmpint (poll_current (f, FALSE, FALSE, NULL, NULL), ==, -1);
  f->fail_all = FALSE;
  g_assert_cmpint (poll_current (f, FALSE, FALSE, NULL, NULL), ==, 2);
  g_assert_cmpuint (f->shown->len, ==, 1);
}

static void
test_drop_discards_instead_of_holding (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  poll_notes (f, note ("reply", 2), TRUE, TRUE, NULL, NULL);
  g_assert_cmpint (poll_notes (f, note ("reply", 2), FALSE, FALSE, NULL, NULL), ==, 0);
  g_assert_cmpuint (f->shown->len, ==, 0);
}

static void
test_arrivals_after_the_last_hold_check_belong_to_the_hold (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  poll_notes (f, note ("like", 1), TRUE, FALSE, NULL, NULL);
  g_assert_cmpint (poll_notes (f, JOIN (note ("like", 2), note ("like", 3), note ("like", 4), note ("like", 5),
                                        note ("mention", 6)), FALSE, FALSE, NULL, NULL), ==, 5);
  g_assert_cmpuint (f->shown->len, ==, 1);
  g_assert_cmpstr (summary_at (f, 0), ==, "5 new notifications");
  g_assert_cmpuint (am_notify_urgency_for (shown_at (f, 0)->reason), ==, 0);
}

static void
test_drop_covers_arrivals_after_the_last_hold_check (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  poll_notes (f, note ("like", 1), TRUE, TRUE, NULL, NULL);
  g_assert_cmpint (poll_notes (f, note ("mention", 2), FALSE, TRUE, NULL, NULL), ==, 0);
  g_assert_cmpuint (f->shown->len, ==, 0);
  g_assert_cmpint (poll_notes (f, note ("reply", 3), FALSE, FALSE, NULL, NULL), ==, 1);
}

static void
test_an_old_hold_does_not_drop_later_arrivals (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  state_write_text (f, "{\"notified_until\":\"2026-12-15T10:00:01Z\","
                        "\"held\":{\"since\":1000,\"counts\":{},\"items\":[]}}");
  g_assert_cmpint (poll_notes (f, note ("mention", 2), FALSE, TRUE, NULL, NULL), ==, 1);
}

static void
test_hold_is_recorded_even_when_the_check_fails (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  f->pds.status = 500;
  g_assert_cmpint (poll_notes (f, note ("like", 2), TRUE, FALSE, NULL, NULL), ==, -1);
  f->pds.status = 0;
  g_assert_cmpint (poll_notes (f, JOIN (note ("like", 2), note ("like", 3)), FALSE, FALSE, NULL, NULL), ==, 2);
  g_assert_cmpuint (f->shown->len, ==, 1);
  g_assert_cmpstr (summary_at (f, 0), ==, "2 new notifications");
}

static void
test_type_muted_after_being_held_is_left_out (Fixture *f, gconstpointer data)
{
  const gchar *muted[] = {"like", NULL};

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  poll_notes (f, JOIN (note ("mention", 2), note ("like", 3), note ("like", 4), note ("like", 5),
                       note ("like", 6), note ("like", 7), note ("like", 8)), TRUE, FALSE, NULL, NULL);
  g_assert_cmpint (poll_current (f, FALSE, FALSE, muted, NULL), ==, 1);
  g_assert_cmpuint (f->shown->len, ==, 1);
  g_assert_cmpstr (summary_at (f, 0), ==, "Bob mentioned you");
}

static void
test_held_count_without_items_is_ignored (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  state_write_text (f, "{\"notified_until\":\"2026-12-15T10:00:01Z\","
                        "\"held\":{\"since\":0,\"counts\":{\"like\":3},\"items\":[]}}");
  g_assert_cmpint (poll_notes (f, note ("reply", 2), FALSE, FALSE, NULL, NULL), ==, 1);
}

static void
test_reads_only (Fixture *f, gconstpointer data)
{
  guint i;

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, NULL);
  poll_notes (f, note ("reply", 2), TRUE, FALSE, NULL, NULL);
  poll_notes (f, note ("reply", 2), FALSE, FALSE, NULL, NULL);
  for (i = 0; i < am_fake_server_count (f->server); i++)
    {
      const AmFakeRequest *req = am_fake_server_request (f->server, i);

      if (g_str_has_prefix (req->target, "/xrpc/" NOTIF_NSID))
        {
          g_assert_cmpstr (req->method, ==, "GET");
          g_assert_true (g_str_has_suffix (req->target, "?limit=50"));
          g_assert_cmpstr (g_hash_table_lookup (req->headers, "atproto-proxy"), ==, AM_SESSION_DEFAULT_APPVIEW);
        }
      else if (g_str_has_prefix (req->target, "/xrpc/app.bsky.graph.get") ||
               g_str_has_prefix (req->target, "/xrpc/app.bsky.actor.getPreferences") ||
               /* label moderation (am_session_moderation_load): reads only */
               g_str_has_prefix (req->target, "/xrpc/com.atproto.server.getSession") ||
               g_str_has_prefix (req->target, "/xrpc/app.bsky.labeler.getServices") ||
               g_str_has_prefix (req->target, "/xrpc/com.atproto.repo.getRecord") ||
               g_str_has_prefix (req->target, "/xrpc/com.atproto.label.queryLabels"))
        {
          g_assert_cmpstr (req->method, ==, "GET");
        }
      else
        {
          /* Only the sign-in is a write, and nothing marks notifications read. */
          g_assert_true (g_str_has_prefix (req->target, "/xrpc/com.atproto.server.createSession"));
          g_assert_cmpstr (req->method, ==, "POST");
        }
    }
}

/* The lock is free while the fetch is out (another process must not wait). */
static void
lock_free_during_fetch (gpointer data)
{
  Fixture *f = data;
  gint fd = open (f->lock_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
  gboolean free_lock;

  free_lock = fd >= 0 && flock (fd, LOCK_EX | LOCK_NB) == 0;
  if (fd >= 0)
    close (fd);
  g_ptr_array_add (f->shown, g_new0 (AmNotifyItem, 1));
  ((AmNotifyItem *) g_ptr_array_index (f->shown, f->shown->len - 1))->reason = g_strdup (free_lock ? "free" : "held");
}

static void
test_the_lock_is_free_while_fetching (Fixture *f, gconstpointer data)
{
  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, DID);
  g_ptr_array_set_size (f->shown, 0);
  f->pds.hook = lock_free_during_fetch;
  f->pds.hook_data = f;
  poll_notes (f, note ("like", 2), FALSE, FALSE, NULL, DID);
  f->pds.hook = NULL;
  g_assert_cmpuint (f->shown->len, ==, 2);
  g_assert_cmpstr (((AmNotifyItem *) g_ptr_array_index (f->shown, 0))->reason, ==, "free");
  g_ptr_array_set_size (f->shown, 0);
}

static void
reset_during_fetch (gpointer data)
{
  Fixture *f = data;

  g_assert_true (am_notify_cursor_reset (f->cursor, NULL));
}

static void
test_a_fetch_in_flight_when_state_is_reset_is_discarded (Fixture *f, gconstpointer data)
{
  gchar *cur;

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, DID);
  f->pds.hook = reset_during_fetch;
  f->pds.hook_data = f;
  g_assert_cmpint (poll_notes (f, note ("reply", 2), FALSE, FALSE, NULL, DID), ==, 0);
  f->pds.hook = NULL;
  g_assert_cmpuint (f->shown->len, ==, 0);
  cur = cursor_value (f);
  g_assert_null (cur);
}

static void
test_a_different_account_starts_afresh (Fixture *f, gconstpointer data)
{
  gchar *cur, *account;

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, DID);
  cur = cursor_value (f);
  g_assert_cmpstr (cur, ==, "2026-12-15T10:00:01Z");
  g_free (cur);
  g_assert_cmpint (poll_notes (f, note ("reply", 0), FALSE, FALSE, NULL, OTHER), ==, 0);
  cur = cursor_value (f);
  g_assert_cmpstr (cur, ==, "2026-12-15T10:00:00Z");
  g_free (cur);
  g_assert_cmpuint (f->shown->len, ==, 0);
  account = am_notify_cursor_account (f->cursor, NULL);
  g_assert_cmpstr (account, ==, OTHER);
  g_free (account);
}

static void
test_state_from_before_accounts_were_recorded_is_adopted (Fixture *f, gconstpointer data)
{
  gchar *account;

  (void) data;
  state_write_text (f, "{\"notified_until\":\"2026-12-15T10:00:01Z\"}");
  g_assert_cmpint (poll_notes (f, JOIN (note_full ("reply", 2, "2099-01-01T00:00:00Z", NULL)), FALSE, FALSE, NULL, DID),
                   ==, 1);
  g_assert_cmpuint (f->shown->len, ==, 1);
  account = am_notify_cursor_account (f->cursor, NULL);
  g_assert_cmpstr (account, ==, DID);
  g_free (account);
}

/* The stored cursor keeps the keys Python writes (notified_until, did, held). */
static void
test_state_file_keeps_the_python_keys (Fixture *f, gconstpointer data)
{
  gchar *text;

  (void) data;
  poll_notes (f, note ("like", 1), FALSE, FALSE, NULL, DID);
  poll_notes (f, note ("like", 2), TRUE, FALSE, NULL, DID);
  text = state_read_text (f);
  g_assert_nonnull (strstr (text, "\"did\""));
  g_assert_nonnull (strstr (text, "\"notified_until\""));
  g_assert_nonnull (strstr (text, "\"held\""));
  g_assert_nonnull (strstr (text, "\"since\""));
  g_assert_nonnull (strstr (text, "\"counts\""));
  g_assert_nonnull (strstr (text, "\"icon_url\""));
  g_free (text);
}

/* ----- quiet hours, Do Not Disturb and urgency (no bus) ----------------- */

static gboolean
night_at (gint hour, gint minute, gboolean *quiet, GVariant *cfg)
{
  GDateTime *when = g_date_time_new_local (2026, 12, 15, hour, minute, 0);
  gboolean result = am_notify_in_quiet_hours (cfg, when);

  g_date_time_unref (when);
  *quiet = result;
  return result;
}

static void
test_quiet_hours (void)
{
  GVariant *night = g_variant_new_parsed (
      "@a{sv} {'quiet_hours': <@a{sv} {'start': <'22:00'>, 'end': <'07:00'>}>}");
  GVariant *day = g_variant_new_parsed (
      "@a{sv} {'quiet_hours': <@a{sv} {'start': <'09:00'>, 'end': <'17:00'>}>}");
  struct { GVariant *cfg; gint hour; gint minute; gboolean quiet; } cases[] = {
    {night, 22, 0, TRUE}, {night, 0, 30, TRUE}, {night, 7, 0, FALSE},
    {day, 12, 0, TRUE}, {day, 17, 0, FALSE},
  };
  gsize i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      gboolean quiet;

      night_at (cases[i].hour, cases[i].minute, &quiet, cases[i].cfg);
      g_assert_cmpint (quiet, ==, cases[i].quiet);
    }
  g_variant_unref (night);
  g_variant_unref (day);
}

static void
test_unusable_quiet_hours_are_off (void)
{
  const gchar *configs[] = {
    "@a{sv} {}",
    "@a{sv} {'quiet_hours': <@a{sv} {}>}",
    "@a{sv} {'quiet_hours': <@a{sv} {'start': <'22:00'>}>}",
    "@a{sv} {'quiet_hours': <@a{sv} {'start': <'25:00'>, 'end': <'07:00'>}>}",
    "@a{sv} {'quiet_hours': <@a{sv} {'start': <'22:00'>, 'end': <'22:00'>}>}",
    "@a{sv} {'quiet_hours': <@a{sv} {'start': <'22:00'>, 'end': <'07:00'>, 'enabled': <false>}>}",
    "@a{sv} {'quiet_hours': <'soon'>}",
  };
  gsize i;

  for (i = 0; i < G_N_ELEMENTS (configs); i++)
    {
      GVariant *cfg = g_variant_new_parsed (configs[i]);
      gint start = -1, end = -1;

      g_assert_false (am_notify_quiet_hours (cfg, &start, &end));
      g_variant_unref (cfg);
    }
}

/* A fake gsettings in a throwaway directory on PATH: "false" for every key, or a
 * failure when AM_FAKE_GSETTINGS=fail. */
static gchar *
install_fake_gsettings (gchar **old_path)
{
  GError *error = NULL;
  gchar *dir = g_dir_make_tmp ("am-gsettings-XXXXXX", &error);
  gchar *script = g_build_filename (dir, "gsettings", NULL);
  gchar *path;

  g_assert_no_error (error);
  g_file_set_contents (script, "#!/bin/sh\nif [ \"$AM_FAKE_GSETTINGS\" = fail ]; then exit 1; fi\necho false\n", -1,
                       &error);
  g_assert_no_error (error);
  g_chmod (script, 0755);
  *old_path = g_strdup (g_getenv ("PATH"));
  path = g_strconcat (dir, ":", *old_path, NULL);
  g_setenv ("PATH", path, TRUE);
  g_free (path);
  g_free (script);
  return dir;
}

static void
remove_fake_gsettings (gchar *dir, gchar *old_path)
{
  gchar *script = g_build_filename (dir, "gsettings", NULL);

  g_setenv ("PATH", old_path, TRUE);
  g_unlink (script);
  g_rmdir (dir);
  g_free (script);
  g_free (dir);
  g_free (old_path);
}

static void
test_desktop_dnd_detection (void)
{
  gchar *old_path = NULL;
  gchar *dir = install_fake_gsettings (&old_path);

  g_assert_true (am_notify_desktop_dnd (1, NULL, NULL));
  g_assert_false (am_notify_desktop_dnd (0, NULL, NULL));
  g_assert_false (am_notify_desktop_dnd (-1, "Plasma", NULL));
  g_assert_false (am_notify_desktop_dnd (-1, NULL, NULL));
  /* GNOME Shell: its own setting, read through gsettings (the fake says false, so DND is on). */
  g_assert_true (am_notify_desktop_dnd (-1, "gnome-shell", NULL));
  g_assert_true (am_notify_desktop_dnd (-1, "other", "GNOME"));
  /* gsettings that cannot tell is not DND. */
  g_setenv ("AM_FAKE_GSETTINGS", "fail", TRUE);
  g_assert_false (am_notify_desktop_dnd (-1, "gnome-shell", NULL));
  g_unsetenv ("AM_FAKE_GSETTINGS");
  remove_fake_gsettings (dir, old_path);
}

static void
test_urgency (void)
{
  g_assert_cmpuint (am_notify_urgency_for ("mention"), ==, 1);
  g_assert_cmpuint (am_notify_urgency_for ("reply"), ==, 1);
  g_assert_cmpuint (am_notify_urgency_for ("quote"), ==, 1);
  g_assert_cmpuint (am_notify_urgency_for ("like"), ==, 0);
  g_assert_cmpuint (am_notify_urgency_for ("follow"), ==, 0);
  g_assert_cmpuint (am_notify_urgency_for ("new"), ==, 0);
}

/* ----- the notification server (private bus) ----------------------------- */

typedef struct
{
  GMutex lock;
  GCond cond;
  gboolean ready;
  gboolean stop_requested;
  GMainContext *ctx;
  GMainLoop *loop;
  GDBusConnection *conn;       /* the fake's connection, used on its own thread */
  GThread *thread;
  gboolean markup;             /* advertise body-markup */
  gboolean inhibited_present;  /* expose the Inhibited property */
  gboolean inhibited;
  guint next_id;
  /* What the last Notify call carried. */
  guint last_id;
  gchar *last_summary;
  gchar *last_body;
  guint8 last_urgency;
  guint notify_calls;
} FakeNotif;

static const gchar notif_xml[] =
    "<node>"
    " <interface name='" NOTIF_IFACE "'>"
    "  <method name='Notify'>"
    "   <arg type='s' name='app_name' direction='in'/>"
    "   <arg type='u' name='replaces_id' direction='in'/>"
    "   <arg type='s' name='app_icon' direction='in'/>"
    "   <arg type='s' name='summary' direction='in'/>"
    "   <arg type='s' name='body' direction='in'/>"
    "   <arg type='as' name='actions' direction='in'/>"
    "   <arg type='a{sv}' name='hints' direction='in'/>"
    "   <arg type='i' name='expire_timeout' direction='in'/>"
    "   <arg type='u' name='id' direction='out'/>"
    "  </method>"
    "  <method name='GetCapabilities'><arg type='as' direction='out'/></method>"
    "  <method name='GetServerInformation'>"
    "   <arg type='s' direction='out'/><arg type='s' direction='out'/>"
    "   <arg type='s' direction='out'/><arg type='s' direction='out'/>"
    "  </method>"
    "  <property name='Inhibited' type='b' access='read'/>"
    " </interface>"
    "</node>";

static void
fake_method_call (GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
                  const gchar *method, GVariant *params, GDBusMethodInvocation *invocation, gpointer data)
{
  FakeNotif *fake = data;

  (void) conn; (void) sender; (void) path; (void) iface;
  if (g_strcmp0 (method, "Notify") == 0)
    {
      const gchar *app, *icon, *summary, *body;
      const gchar **actions;
      GVariant *hints;
      gint32 timeout;
      guint32 replaces;
      guint8 urgency = 0;
      guint32 id;

      g_variant_get (params, "(&su&s&s&s^a&s@a{sv}i)", &app, &replaces, &icon, &summary, &body, &actions,
                     &hints, &timeout);
      (void) app; (void) replaces; (void) icon; (void) actions; (void) timeout;
      {
        GVariantIter iter;
        const gchar *key;
        GVariant *value;

        g_variant_iter_init (&iter, hints);
        while (g_variant_iter_next (&iter, "{&sv}", &key, &value))
          {
            if (strcmp (key, "urgency") == 0 && g_variant_is_of_type (value, G_VARIANT_TYPE_BYTE))
              urgency = g_variant_get_byte (value);
            g_variant_unref (value);
          }
      }
      g_mutex_lock (&fake->lock);
      id = ++fake->next_id;
      fake->last_id = id;
      g_free (fake->last_summary);
      g_free (fake->last_body);
      fake->last_summary = g_strdup (summary);
      fake->last_body = g_strdup (body);
      fake->last_urgency = urgency;
      fake->notify_calls++;
      g_mutex_unlock (&fake->lock);
      g_free ((gpointer) actions);
      g_variant_unref (hints);
      g_dbus_method_invocation_return_value (invocation, g_variant_new ("(u)", id));
    }
  else if (g_strcmp0 (method, "GetCapabilities") == 0)
    {
      const gchar *with_markup[] = {"actions", "body", "body-markup", NULL};
      const gchar *without[] = {"actions", NULL};

      g_dbus_method_invocation_return_value (invocation,
                                             g_variant_new ("(^as)", fake->markup ? with_markup : without));
    }
  else if (g_strcmp0 (method, "GetServerInformation") == 0)
    g_dbus_method_invocation_return_value (invocation,
                                           g_variant_new ("(ssss)", "gnome-shell", "GNOME", "46", "1.2"));
}

static GVariant *
fake_get_property (GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
                   const gchar *name, GError **error, gpointer data)
{
  FakeNotif *fake = data;

  (void) conn; (void) sender; (void) path; (void) iface;
  if (g_strcmp0 (name, "Inhibited") == 0 && fake->inhibited_present)
    {
      gboolean value;

      g_mutex_lock (&fake->lock);
      value = fake->inhibited;
      g_mutex_unlock (&fake->lock);
      return g_variant_new_boolean (value);
    }
  g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no Inhibited property");
  return NULL;
}

/* Emit a signal from the fake's own connection, on its thread: the subscriptions
 * match the sender, the well-known name, which the fake owns. */
typedef struct
{
  FakeNotif *fake;
  const gchar *name;
  GVariant *params;
} EmitRequest;

static gboolean
fake_emit (gpointer data)
{
  EmitRequest *req = data;
  GError *error = NULL;

  g_dbus_connection_emit_signal (req->fake->conn, NULL, NOTIF_PATH, NOTIF_IFACE, req->name, req->params, &error);
  g_assert_no_error (error);
  g_free (req);
  return G_SOURCE_REMOVE;
}

static gboolean
fake_quit (gpointer data)
{
  FakeNotif *fake = data;

  g_main_loop_quit (fake->loop);
  return G_SOURCE_REMOVE;
}

static void
fake_name_acquired (GDBusConnection *conn, const gchar *name, gpointer data)
{
  FakeNotif *fake = data;

  (void) conn; (void) name;
  g_mutex_lock (&fake->lock);
  fake->ready = TRUE;
  g_cond_signal (&fake->cond);
  g_mutex_unlock (&fake->lock);
}

static gpointer
fake_thread (gpointer data)
{
  FakeNotif *fake = data;
  GError *error = NULL;
  GDBusConnection *conn;
  GDBusNodeInfo *node;
  GDBusInterfaceVTable vtable = {fake_method_call, fake_get_property, NULL, {NULL}};
  gchar *address;
  guint owner;

  fake->ctx = g_main_context_new ();
  g_main_context_push_thread_default (fake->ctx);
  fake->loop = g_main_loop_new (fake->ctx, FALSE);
  /* A connection of its own, so the client's blocking calls never wait on it. */
  address = g_dbus_address_get_for_bus_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  conn = g_dbus_connection_new_for_address_sync (address,
                                                 G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                 G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                                 NULL, NULL, &error);
  g_assert_no_error (error);
  g_free (address);
  node = g_dbus_node_info_new_for_xml (notif_xml, &error);
  g_assert_no_error (error);
  fake->conn = conn;
  g_dbus_connection_register_object (conn, NOTIF_PATH, node->interfaces[0], &vtable, fake, NULL, &error);
  g_assert_no_error (error);
  owner = g_bus_own_name_on_connection (conn, NOTIF_BUS_NAME, G_BUS_NAME_OWNER_FLAGS_NONE,
                                        fake_name_acquired, NULL, fake, NULL);
  g_main_loop_run (fake->loop);
  g_bus_unown_name (owner);
  g_dbus_node_info_unref (node);
  g_object_unref (conn);
  g_main_context_pop_thread_default (fake->ctx);
  g_main_loop_unref (fake->loop);
  g_main_context_unref (fake->ctx);
  return NULL;
}

/* Start the fake on the private bus and wait until it owns the name. */
static void
fake_start (FakeNotif *fake)
{
  gint64 deadline = g_get_monotonic_time () + 10 * G_TIME_SPAN_SECOND;

  memset (fake, 0, sizeof *fake);
  g_mutex_init (&fake->lock);
  g_cond_init (&fake->cond);
  fake->thread = g_thread_new ("fake-notifications", fake_thread, fake);
  g_mutex_lock (&fake->lock);
  while (!fake->ready && g_cond_wait_until (&fake->cond, &fake->lock, deadline))
    ;
  g_assert_true (fake->ready);
  g_mutex_unlock (&fake->lock);
}

static void
fake_stop (FakeNotif *fake)
{
  g_main_context_invoke (fake->ctx, fake_quit, fake);
  g_thread_join (fake->thread);
  g_free (fake->last_summary);
  g_free (fake->last_body);
  g_mutex_clear (&fake->lock);
  g_cond_clear (&fake->cond);
}

/* The notification interface is only tested on the private session bus. */
static gboolean
private_bus_available (void)
{
  return g_getenv ("AM_TEST_PRIVATE_BUS") != NULL;
}

static gboolean
open_record (const gchar *url, gpointer data, GError **error)
{
  (void) error;
  g_ptr_array_add (data, g_strdup (url));
  return TRUE;
}

/* Run the default main context until ready() or the timeout (2 seconds). */
static gboolean
pump_until (GPtrArray *opened, guint want)
{
  gint64 deadline = g_get_monotonic_time () + 2 * G_TIME_SPAN_SECOND;

  while (opened->len < want && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (10000);
    }
  return opened->len >= want;
}

static void
emit_signal (FakeNotif *fake, const gchar *name, GVariant *params)
{
  EmitRequest *req = g_new0 (EmitRequest, 1);

  req->fake = fake;
  req->name = name;
  req->params = params;
  g_main_context_invoke (fake->ctx, fake_emit, req);
}

static AmNotifyItem *
make_item (const gchar *summary, const gchar *body, const gchar *url, const gchar *reason)
{
  AmNotifyItem *item = g_new0 (AmNotifyItem, 1);

  item->summary = g_strdup (summary);
  item->body = g_strdup (body);
  item->url = url != NULL ? g_strdup (url) : NULL;
  item->indexed_at = g_strdup ("2026-12-15T10:00:00Z");
  item->reason = g_strdup (reason);
  return item;
}

static void
test_dnd_from_inhibited_property (void)
{
  FakeNotif fake;
  AmNotifier *notifier;
  GError *error = NULL;

  if (!private_bus_available ())
    g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
  fake_start (&fake);
  fake.inhibited_present = TRUE;
  fake.inhibited = TRUE;
  notifier = am_notifier_new (open_record, NULL, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (am_notifier_do_not_disturb (notifier));
  fake.inhibited = FALSE;
  g_assert_false (am_notifier_do_not_disturb (notifier));
  am_notifier_free (notifier);
  fake_stop (&fake);
}

static void
test_dnd_from_the_server_information (void)
{
  FakeNotif fake;
  AmNotifier *notifier;
  GError *error = NULL;
  gchar *old_path = NULL;
  gchar *dir;

  if (!private_bus_available ())
    g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
  dir = install_fake_gsettings (&old_path);
  fake_start (&fake);
  fake.inhibited_present = FALSE;
  notifier = am_notifier_new (open_record, NULL, NULL, &error);
  g_assert_no_error (error);
  /* No Inhibited property: GNOME Shell's setting decides, and the fake says false. */
  g_assert_true (am_notifier_do_not_disturb (notifier));
  am_notifier_free (notifier);
  fake_stop (&fake);
  remove_fake_gsettings (dir, old_path);
}

static void
test_urgency_hint_is_sent (void)
{
  FakeNotif fake;
  AmNotifier *notifier;
  GError *error = NULL;
  AmNotifyItem *mention, *like;

  if (!private_bus_available ())
    g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
  fake_start (&fake);
  notifier = am_notifier_new (open_record, NULL, NULL, &error);
  g_assert_no_error (error);
  mention = make_item ("Bob mentioned you", "hi", NULL, "mention");
  g_assert_true (am_notifier_show (notifier, mention, &error));
  g_assert_no_error (error);
  g_mutex_lock (&fake.lock);
  g_assert_cmpuint (fake.last_urgency, ==, 1);
  g_mutex_unlock (&fake.lock);
  like = make_item ("Bob liked your post", "", NULL, "like");
  g_assert_true (am_notifier_show (notifier, like, &error));
  g_mutex_lock (&fake.lock);
  g_assert_cmpuint (fake.last_urgency, ==, 0);
  g_mutex_unlock (&fake.lock);
  am_notify_item_clear (mention);
  am_notify_item_clear (like);
  g_free (mention);
  g_free (like);
  am_notifier_free (notifier);
  fake_stop (&fake);
}

static void
test_body_is_escaped_only_with_markup (void)
{
  FakeNotif fake;
  AmNotifier *notifier;
  GError *error = NULL;
  AmNotifyItem *item;

  if (!private_bus_available ())
    g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
  fake_start (&fake);
  fake.markup = TRUE;
  notifier = am_notifier_new (open_record, NULL, NULL, &error);
  g_assert_no_error (error);
  item = make_item ("Bob <i>x</i>", "a <b> & c", NULL, "reply");
  g_assert_true (am_notifier_show (notifier, item, &error));
  g_mutex_lock (&fake.lock);
  g_assert_cmpstr (fake.last_body, ==, "a &lt;b&gt; &amp; c");
  g_assert_cmpstr (fake.last_summary, ==, "Bob <i>x</i>");
  g_mutex_unlock (&fake.lock);
  am_notifier_free (notifier);

  fake.markup = FALSE;
  notifier = am_notifier_new (open_record, NULL, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (am_notifier_show (notifier, item, &error));
  g_mutex_lock (&fake.lock);
  g_assert_cmpstr (fake.last_body, ==, "a <b> & c");
  g_mutex_unlock (&fake.lock);
  am_notifier_free (notifier);
  am_notify_item_clear (item);
  g_free (item);
  fake_stop (&fake);
}

static void
test_click_opens_the_link (void)
{
  FakeNotif fake;
  AmNotifier *notifier;
  GError *error = NULL;
  GPtrArray *opened = g_ptr_array_new_with_free_func (g_free);
  AmNotifyItem *item;
  guint nid;

  if (!private_bus_available ())
    g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
  fake_start (&fake);
  notifier = am_notifier_new (open_record, opened, NULL, &error);
  g_assert_no_error (error);
  item = make_item ("Bob followed you", "", WEB "/profile/" OTHER, "follow");
  g_assert_true (am_notifier_show (notifier, item, &error));
  g_mutex_lock (&fake.lock);
  nid = fake.last_id;
  g_mutex_unlock (&fake.lock);
  emit_signal (&fake, "ActionInvoked", g_variant_new ("(us)", nid, "default"));
  g_assert_true (pump_until (opened, 1));
  g_assert_cmpstr (g_ptr_array_index (opened, 0), ==, WEB "/profile/" OTHER);
  am_notify_item_clear (item);
  g_free (item);
  am_notifier_free (notifier);
  g_ptr_array_unref (opened);
  fake_stop (&fake);
}

static void
test_closed_notification_forgets_its_link (void)
{
  FakeNotif fake;
  AmNotifier *notifier;
  GError *error = NULL;
  GPtrArray *opened = g_ptr_array_new_with_free_func (g_free);
  AmNotifyItem *item;
  guint nid;

  if (!private_bus_available ())
    g_test_skip ("needs the private session bus (tests/c/private-bus.sh)");
  fake_start (&fake);
  notifier = am_notifier_new (open_record, opened, NULL, &error);
  g_assert_no_error (error);
  item = make_item ("Bob followed you", "", WEB "/profile/" OTHER, "follow");
  g_assert_true (am_notifier_show (notifier, item, &error));
  g_mutex_lock (&fake.lock);
  nid = fake.last_id;
  g_mutex_unlock (&fake.lock);
  emit_signal (&fake, "NotificationClosed", g_variant_new ("(uu)", nid, 2u));
  emit_signal (&fake, "ActionInvoked", g_variant_new ("(us)", nid, "default"));
  /* Let both signals through; the click after the close must open nothing. */
  g_assert_false (pump_until (opened, 1));
  g_assert_cmpuint (opened->len, ==, 0);
  am_notify_item_clear (item);
  g_free (item);
  am_notifier_free (notifier);
  g_ptr_array_unref (opened);
  fake_stop (&fake);
}

/* ----- entry ------------------------------------------------------------- */

/* ----- muted and blocked accounts ----------------------------------------- */

#define THIRD "did:plc:thirdthirdthirdthird333"

/* A notification of reason from author, with an optional author viewer state (JSON). */
static gchar *
note_from (const gchar *reason, guint at, const gchar *author, const gchar *viewer)
{
  gchar *extra = viewer != NULL ? g_strconcat (",\"viewer\":", viewer, NULL) : g_strdup ("");
  gchar *json = g_strdup_printf ("{\"uri\":\"at://%s/app.bsky.feed.post/r%u\",\"reason\":\"%s\","
                                 "\"indexedAt\":\"2026-12-15T10:00:%02uZ\",\"author\":{\"did\":\"%s\","
                                 "\"handle\":\"bob.test\",\"displayName\":\"Bob\"%s},\"record\":{\"text\":\"hi\"}}",
                                 author, at, reason, at, author, extra);

  g_free (extra);
  return json;
}

/* One entry of a mute or block list, as a profileView. */
static gchar *
actor_json (const gchar *did)
{
  return g_strdup_printf ("{\"did\":\"%s\",\"handle\":\"x.test\"}", did);
}

/* How many list reads (getMutes and getBlocks) the fake has answered. */
static guint
list_requests (Fixture *f)
{
  guint i, n = 0;

  for (i = 0; i < am_fake_server_count (f->server); i++)
    if (g_str_has_prefix (am_fake_server_request (f->server, i)->target, "/xrpc/app.bsky.graph.get"))
      n++;
  return n;
}

/* One author case: whether the author is on a list, and the viewer state a note carries. */
typedef struct
{
  const gchar *name;
  gboolean muted_listed;
  gboolean blocked_listed;
  const gchar *viewer;   /* the author's viewer state, or NULL */
  gboolean hidden;       /* expected: dropped before it is shown */
} AuthorCase;

static const AuthorCase AUTHOR_CASES[] = {
  {"muted on the list", TRUE, FALSE, NULL, TRUE},
  {"blocked on the list", FALSE, TRUE, NULL, TRUE},
  {"neither", FALSE, FALSE, NULL, FALSE},
  {"viewer muted", FALSE, FALSE, "{\"muted\":true}", TRUE},
  {"viewer blocked by", FALSE, FALSE, "{\"blockedBy\":true}", TRUE},
  {"viewer blocking", FALSE, FALSE, "{\"blocking\":\"at://did:plc:me/app.bsky.graph.block/3kabc\"}", TRUE},
  {"viewer not muted", FALSE, FALSE, "{\"muted\":false,\"blockedBy\":false}", FALSE},
};

static void
test_muted_and_blocked_are_dropped_for_every_reason (void)
{
  static const gchar *const REASONS[] = {"like", "repost", "reply", "mention", "quote", "follow"};
  guint r, c;

  for (r = 0; r < G_N_ELEMENTS (REASONS); r++)
    for (c = 0; c < G_N_ELEMENTS (AUTHOR_CASES); c++)
      {
        const AuthorCase *k = &AUTHOR_CASES[c];
        Fixture f = {0};
        gchar *note_json, *cur;

        fixture_setup (&f, NULL);
        f.pds.mutes = k->muted_listed ? actor_json (OTHER) : g_strdup ("");
        f.pds.blocks = k->blocked_listed ? actor_json (OTHER) : g_strdup ("");

        /* The first poll only sets the cursor; then one notification arrives. */
        g_assert_cmpint (poll_notes (&f, g_strdup (""), FALSE, FALSE, NULL, NULL), ==, 0);
        note_json = note_from (REASONS[r], 1, OTHER, k->viewer);
        g_assert_cmpint (poll_notes (&f, note_json, FALSE, FALSE, NULL, NULL), ==, k->hidden ? 0 : 1);
        g_assert_cmpuint (f.shown->len, ==, k->hidden ? 0 : 1);
        if (!k->hidden)
          g_assert_true (g_str_has_prefix (summary_at (&f, 0), "Bob "));

        /* Dropped or shown, the cursor has moved past it, so it is not seen again. */
        cur = cursor_value (&f);
        g_assert_cmpstr (cur, ==, "2026-12-15T10:00:01Z");
        g_free (cur);
        fixture_teardown (&f, NULL);
      }
}

/* Two pages of mutes: the second page's account is dropped too. */
static void
test_mute_list_is_read_page_by_page (Fixture *f, gconstpointer data)
{

  (void) data;
  f->pds.mutes = actor_json (OTHER);
  f->pds.mutes_page2 = actor_json (THIRD);
  poll_notes (f, g_strdup (""), FALSE, FALSE, NULL, NULL);
  g_assert_cmpint (poll_notes (f, note_from ("mention", 2, THIRD, NULL), FALSE, FALSE, NULL, NULL), ==, 0);
  g_assert_cmpuint (f->shown->len, ==, 0);
  g_assert_cmpuint (list_requests (f), >=, 3); /* getMutes twice, getBlocks once, in the first poll */
}

/* The lists are sent through the AppView, and the refresh follows the clock. */
static void
test_refresh_follows_the_clock (Fixture *f, gconstpointer data)
{
  GError *error = NULL;
  gint64 base = g_get_monotonic_time ();
  gint64 window = (gint64) AM_NOTIFY_ACCOUNTS_REFRESH_SECONDS * G_USEC_PER_SEC;
  guint i;

  (void) data;
  f->pds.mutes = actor_json (OTHER);
  g_assert_true (am_notify_accounts_refresh_if_due (f->accounts, f->session, base, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (list_requests (f), ==, 2);
  for (i = 0; i < am_fake_server_count (f->server); i++)
    {
      const AmFakeRequest *req = am_fake_server_request (f->server, i);

      if (g_str_has_prefix (req->target, "/xrpc/app.bsky.graph.get"))
        g_assert_cmpstr (g_hash_table_lookup (req->headers, "atproto-proxy"), ==, AM_SESSION_DEFAULT_APPVIEW);
    }

  /* Inside the window nothing is fetched. */
  g_assert_true (am_notify_accounts_refresh_if_due (f->accounts, f->session, base + window - 1, &error));
  g_assert_cmpuint (list_requests (f), ==, 2);

  /* At the window's end the lists are read again, and the change shows. */
  g_free (f->pds.mutes);
  f->pds.mutes = g_strdup ("");
  g_assert_true (am_notify_accounts_refresh_if_due (f->accounts, f->session, base + window, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (list_requests (f), ==, 4);

  /* The poll uses the lists just read, so the author is no longer dropped. */
  poll_notes (f, g_strdup (""), FALSE, FALSE, NULL, NULL);
  g_assert_cmpint (poll_notes (f, note_from ("mention", 4, OTHER, NULL), FALSE, FALSE, NULL, NULL), ==, 1);
  g_assert_cmpuint (f->shown->len, ==, 1);
}

/* A refresh that fails keeps the last good lists, so a blocked account stays hidden. */
static void
test_failed_refresh_keeps_the_last_good_lists (Fixture *f, gconstpointer data)
{
  GError *error = NULL;
  gint64 base = g_get_monotonic_time ();
  gint64 window = (gint64) AM_NOTIFY_ACCOUNTS_REFRESH_SECONDS * G_USEC_PER_SEC;

  (void) data;
  f->pds.blocks = actor_json (OTHER);
  g_assert_true (am_notify_accounts_refresh_if_due (f->accounts, f->session, base, &error));
  g_assert_no_error (error);

  /* The next refresh is due, and the AppView is down. */
  f->pds.list_status = 500;
  g_assert_false (am_notify_accounts_refresh_if_due (f->accounts, f->session, base + window, &error));
  g_assert_nonnull (error);
  g_clear_error (&error);
  g_assert_true (am_notify_accounts_loaded (f->accounts));

  /* The poll still runs off the stale list: the blocked author is dropped. */
  f->pds.list_status = 0;
  poll_notes (f, g_strdup (""), FALSE, FALSE, NULL, NULL);
  g_assert_cmpint (poll_notes (f, note_from ("reply", 3, OTHER, NULL), FALSE, FALSE, NULL, NULL), ==, 0);
  g_assert_cmpuint (f->shown->len, ==, 0);
}

/* Lists that have never loaded fail the poll: nothing is shown and the cursor does not move. */
static void
test_unloaded_lists_fail_closed (Fixture *f, gconstpointer data)
{
  gchar *cur;

  (void) data;
  f->pds.list_status = 500;
  g_assert_cmpint (poll_notes (f, g_strdup (""), FALSE, FALSE, NULL, NULL), ==, -1);
  g_assert_false (am_notify_accounts_loaded (f->accounts));
  g_assert_cmpuint (f->shown->len, ==, 0);
  cur = cursor_value (f);
  g_assert_null (cur);
  g_free (cur);
}

/* A notification whose record text is text, from author, with the author's viewer
 * state (a JSON object, or NULL). */
static gchar *
note_text (const gchar *reason, guint at, const gchar *author, const gchar *viewer, const gchar *text)
{
  gchar *extra = viewer != NULL ? g_strconcat (",\"viewer\":", viewer, NULL) : g_strdup ("");
  gchar *json = g_strdup_printf ("{\"uri\":\"at://%s/app.bsky.feed.post/r%u\",\"reason\":\"%s\","
                                 "\"indexedAt\":\"2026-12-15T10:00:%02uZ\",\"author\":{\"did\":\"%s\","
                                 "\"handle\":\"bob.test\",\"displayName\":\"Bob\"%s},\"record\":{\"text\":\"%s\"}}",
                                 author, at, reason, at, author, extra, text);

  g_free (extra);
  return json;
}

/* The preferences reply with one mutedWordsPref. actor_target may be NULL. */
static gchar *
muted_words_pref (const gchar *value, const gchar *actor_target)
{
  return g_strdup_printf ("{\"preferences\":[{\"$type\":\"app.bsky.actor.defs#mutedWordsPref\",\"items\":["
                          "{\"value\":\"%s\",\"targets\":[\"content\"]%s%s%s}]}]}",
                          value, actor_target != NULL ? ",\"actorTarget\":\"" : "",
                          actor_target != NULL ? actor_target : "", actor_target != NULL ? "\"" : "");
}

/* One muted-word case: the word, its actorTarget, whether the author is followed, and
 * whether the reply to the post containing "there" is dropped. */
typedef struct
{
  const gchar *name;
  const gchar *value;
  const gchar *actor_target; /* NULL for the default, "all" */
  gboolean following;
  gboolean hidden;
} MutedWordCase;

static const MutedWordCase MUTED_WORD_CASES[] = {
  {"whole word", "there", NULL, FALSE, TRUE},
  {"case-insensitive", "THERE", NULL, FALSE, TRUE},
  {"not a part of a word", "ther", NULL, FALSE, FALSE},
  {"not the end of a word", "here", NULL, FALSE, FALSE},
  {"all targets an unfollowed author", "there", "all", FALSE, TRUE},
  {"exclude-following spares a followed author", "there", "exclude-following", TRUE, FALSE},
  {"exclude-following hides an unfollowed author", "there", "exclude-following", FALSE, TRUE},
};

/* Muted words drop mentions, replies and quotes before they are shown, as the mute and
 * block lists do, and the cursor still moves past them. The post text is "hello
 * there, friend": the word "there" is followed by a comma, which is punctuation at
 * its end and does not stop it matching. */
static void
test_muted_words_drop_matching_notifications (void)
{
  static const gchar *const REASONS[] = {"mention", "reply", "quote"};
  guint r, c;

  for (r = 0; r < G_N_ELEMENTS (REASONS); r++)
    for (c = 0; c < G_N_ELEMENTS (MUTED_WORD_CASES); c++)
      {
        const MutedWordCase *k = &MUTED_WORD_CASES[c];
        Fixture f = {0};
        gchar *note_json, *cur, *viewer = NULL, *prefs;

        fixture_setup (&f, NULL);
        prefs = muted_words_pref (k->value, k->actor_target);
        f.pds.prefs = prefs;
        if (k->following)
          viewer = g_strdup ("{\"following\":\"at://did:plc:me/app.bsky.graph.follow/3k\"}");

        /* The first poll only sets the cursor; then one post arrives. */
        g_assert_cmpint (poll_notes (&f, g_strdup (""), FALSE, FALSE, NULL, NULL), ==, 0);
        note_json = note_text (REASONS[r], 1, OTHER, viewer, "hello there, friend");
        g_test_message ("%s, %s", REASONS[r], k->name);
        g_assert_cmpint (poll_notes (&f, note_json, FALSE, FALSE, NULL, NULL), ==, k->hidden ? 0 : 1);
        g_assert_cmpuint (f.shown->len, ==, k->hidden ? 0 : 1);

        cur = cursor_value (&f);
        g_assert_cmpstr (cur, ==, "2026-12-15T10:00:01Z");
        g_free (cur);
        g_free (viewer);
        fixture_teardown (&f, NULL);
      }
}

/* A notification with no record text (a like) is not hidden by a muted word. */
static void
test_muted_word_ignores_a_notification_without_text (Fixture *f, gconstpointer data)
{
  gchar *like;

  (void) data;
  f->pds.prefs = muted_words_pref ("there", NULL);
  g_assert_cmpint (poll_notes (f, g_strdup (""), FALSE, FALSE, NULL, NULL), ==, 0);
  like = g_strdup_printf ("{\"uri\":\"at://%s/app.bsky.feed.like/r1\",\"reason\":\"like\","
                          "\"indexedAt\":\"2026-12-15T10:00:01Z\",\"author\":{\"did\":\"%s\",\"handle\":\"bob.test\","
                          "\"displayName\":\"Bob\"},\"record\":{\"$type\":\"app.bsky.feed.like\"}}", OTHER, OTHER);
  g_assert_cmpint (poll_notes (f, like, FALSE, FALSE, NULL, NULL), ==, 1);
  g_assert_cmpuint (f->shown->len, ==, 1);
}

/* Preferences that cannot be read fail the poll while the lists have never loaded:
 * nothing is shown and the cursor does not move (the same rule as the mute lists). */
static void
test_unreadable_preferences_fail_closed (Fixture *f, gconstpointer data)
{
  gchar *cur;

  (void) data;
  f->pds.prefs_status = 500;
  g_assert_cmpint (poll_notes (f, g_strdup (""), FALSE, FALSE, NULL, NULL), ==, -1);
  g_assert_false (am_notify_accounts_loaded (f->accounts));
  cur = cursor_value (f);
  g_assert_null (cur);
  g_free (cur);
}

/* Sign-in loads the lists whatever their age, and a reset (another account) unloads
 * them, so the next poll fetches again rather than filtering with the old lists. */
static void
test_sign_in_loads_and_reset_unloads (Fixture *f, gconstpointer data)
{
  GError *error = NULL;
  gint64 base = g_get_monotonic_time ();

  (void) data;
  g_assert_false (am_notify_accounts_loaded (f->accounts));
  f->pds.blocks = actor_json (OTHER);
  g_assert_true (am_notify_accounts_refresh (f->accounts, f->session, base, &error));
  g_assert_no_error (error);
  g_assert_true (am_notify_accounts_loaded (f->accounts));
  g_assert_cmpuint (list_requests (f), ==, 2);

  /* A forced refresh fetches even inside the window; the timed one does not. */
  g_assert_true (am_notify_accounts_refresh (f->accounts, f->session, base + 1, &error));
  g_assert_cmpuint (list_requests (f), ==, 4);
  g_assert_true (am_notify_accounts_refresh_if_due (f->accounts, f->session, base + 2, &error));
  g_assert_cmpuint (list_requests (f), ==, 4);

  am_notify_accounts_reset (f->accounts);
  g_assert_false (am_notify_accounts_loaded (f->accounts));
  poll_notes (f, g_strdup (""), FALSE, FALSE, NULL, NULL);
  g_assert_true (am_notify_accounts_loaded (f->accounts));
  g_assert_cmpuint (list_requests (f), >=, 6);
}

/* One reply whose author carries an account label (!hide), as listNotifications
 * sends a labelled profile. */
static gchar *
note_labelled_author (guint at)
{
  return g_strdup_printf ("{\"uri\":\"at://%s/app.bsky.feed.post/l%u\",\"reason\":\"reply\","
                          "\"indexedAt\":\"2026-12-15T10:00:%02uZ\",\"author\":{\"did\":\"%s\","
                          "\"handle\":\"bob.test\",\"labels\":[{\"src\":\"did:plc:ar7c4by46qjdydhdevvrndac\","
                          "\"uri\":\"at://%s\",\"val\":\"!hide\","
                          "\"cts\":\"2026-12-15T09:00:00Z\"}]},\"record\":{\"text\":\"hello there\"}}",
                          OTHER, at, at, OTHER, OTHER);
}

/* Label moderation: with the default preferences, an account labelled !hide is hidden, and a
 * warned author is left out of a notification (its text may sit on the lock screen).
 * The unlabelled author in the same poll still shows. */
static void
test_warned_author_is_hidden_plain_author_shown (Fixture *f, gconstpointer data)
{
  (void) data;
  /* Labels count only from a labeler the user subscribes to (labelersPref). */
  f->pds.prefs = g_strdup ("{\"preferences\":[{\"$type\":\"app.bsky.actor.defs#labelersPref\","
                           "\"labelers\":[{\"did\":\"did:plc:ar7c4by46qjdydhdevvrndac\"}]}]}");
  g_assert_cmpint (poll_notes (f, g_strdup (""), FALSE, FALSE, NULL, NULL), ==, 0);
  /* poll_notes takes the string; notes_join frees its parts and joins them with commas. */
  g_assert_cmpint (poll_notes (f, notes_join (note_labelled_author (1), note ("reply", 2), NULL),
                               FALSE, FALSE, NULL, NULL), ==, 1);
  g_assert_cmpuint (f->shown->len, ==, 1);
}

/* The notification query names the labelers the user subscribes to, so the server
 * applies their labels (atproto-accept-labelers). */
static void
test_accept_labelers_header_names_the_subscribed_labelers (Fixture *f, gconstpointer data)
{
  static const gchar *const LABELER = "did:plc:ar7c4by46qjdydhdevvrndac";
  gboolean seen = FALSE;
  guint i;

  (void) data;
  f->pds.prefs = g_strdup_printf ("{\"preferences\":[{\"$type\":\"app.bsky.actor.defs#labelersPref\","
                                  "\"labelers\":[{\"did\":\"%s\"}]}]}", LABELER);
  g_assert_cmpint (poll_notes (f, g_strdup (""), FALSE, FALSE, NULL, NULL), ==, 0);
  for (i = 0; i < am_fake_server_count (f->server); i++)
    {
      const AmFakeRequest *req = am_fake_server_request (f->server, i);

      if (g_str_has_prefix (req->target, "/xrpc/" NOTIF_NSID))
        {
          g_assert_cmpstr (g_hash_table_lookup (req->headers, "atproto-accept-labelers"), ==, LABELER);
          seen = TRUE;
        }
    }
  g_assert_true (seen);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add ("/notify/accounts/sign-in-loads-and-reset-unloads", Fixture, NULL, fixture_setup,
              test_sign_in_loads_and_reset_unloads, fixture_teardown);
  g_test_add ("/notify/poll/first-run-sets-cursor", Fixture, NULL, fixture_setup,
              test_first_run_sets_cursor_without_showing, fixture_teardown);
  g_test_add ("/notify/poll/first-run-empty-shows-next", Fixture, NULL, fixture_setup,
              test_first_run_with_no_notifications_still_shows_the_first_ones, fixture_teardown);
  g_test_add ("/notify/poll/only-new-shown-once", Fixture, NULL, fixture_setup,
              test_only_new_shown_once, fixture_teardown);
  g_test_add ("/notify/poll/is-read-ignored", Fixture, NULL, fixture_setup,
              test_is_read_is_ignored, fixture_teardown);
  g_test_add ("/notify/poll/like-links-to-liked-post", Fixture, NULL, fixture_setup,
              test_like_links_to_liked_post_without_body, fixture_teardown);
  g_test_add ("/notify/poll/burst-summarised", Fixture, NULL, fixture_setup,
              test_burst_is_summarised, fixture_teardown);
  g_test_add ("/notify/poll/junk-ignored", Fixture, NULL, fixture_setup,
              test_junk_ignored, fixture_teardown);
  g_test_add ("/notify/poll/failure-part-way-does-not-repeat", Fixture, NULL, fixture_setup,
              test_failure_part_way_does_not_repeat_shown_ones, fixture_teardown);
  g_test_add ("/notify/poll/offline-keeps-cursor", Fixture, NULL, fixture_setup,
              test_offline_keeps_cursor, fixture_teardown);
  g_test_add ("/notify/poll/muted-type-skipped", Fixture, NULL, fixture_setup,
              test_muted_type_is_skipped_but_cursor_advances, fixture_teardown);
  g_test_add ("/notify/poll/plugin-drop-not-shown", Fixture, NULL, fixture_setup,
              test_plugin_drop_is_not_shown_but_cursor_advances, fixture_teardown);
  g_test_add_func ("/notify/muted/only-json-false-mutes", test_only_a_json_false_mutes);
  g_test_add ("/notify/hold/one-quiet-summary", Fixture, NULL, fixture_setup,
              test_held_notifications_come_out_as_one_quiet_summary, fixture_teardown);
  g_test_add ("/notify/hold/one-comes-out-as-itself", Fixture, NULL, fixture_setup,
              test_one_held_notification_comes_out_as_itself, fixture_teardown);
  g_test_add ("/notify/hold/long-hold-keeps-latest", Fixture, NULL, fixture_setup,
              test_long_hold_counts_everything_but_keeps_only_the_latest, fixture_teardown);
  g_test_add ("/notify/hold/failed-summary-keeps-held", Fixture, NULL, fixture_setup,
              test_failed_summary_keeps_what_was_held, fixture_teardown);
  g_test_add ("/notify/hold/drop-discards", Fixture, NULL, fixture_setup,
              test_drop_discards_instead_of_holding, fixture_teardown);
  g_test_add ("/notify/hold/arrivals-belong-to-hold", Fixture, NULL, fixture_setup,
              test_arrivals_after_the_last_hold_check_belong_to_the_hold, fixture_teardown);
  g_test_add ("/notify/hold/drop-covers-arrivals", Fixture, NULL, fixture_setup,
              test_drop_covers_arrivals_after_the_last_hold_check, fixture_teardown);
  g_test_add ("/notify/hold/old-hold-does-not-drop", Fixture, NULL, fixture_setup,
              test_an_old_hold_does_not_drop_later_arrivals, fixture_teardown);
  g_test_add ("/notify/hold/recorded-when-check-fails", Fixture, NULL, fixture_setup,
              test_hold_is_recorded_even_when_the_check_fails, fixture_teardown);
  g_test_add ("/notify/hold/muted-after-held-left-out", Fixture, NULL, fixture_setup,
              test_type_muted_after_being_held_is_left_out, fixture_teardown);
  g_test_add ("/notify/hold/count-without-items-ignored", Fixture, NULL, fixture_setup,
              test_held_count_without_items_is_ignored, fixture_teardown);
  g_test_add ("/notify/poll/reads-only", Fixture, NULL, fixture_setup,
              test_reads_only, fixture_teardown);
  g_test_add ("/notify/state/lock-free-during-fetch", Fixture, NULL, fixture_setup,
              test_the_lock_is_free_while_fetching, fixture_teardown);
  g_test_add ("/notify/state/reset-in-flight-discarded", Fixture, NULL, fixture_setup,
              test_a_fetch_in_flight_when_state_is_reset_is_discarded, fixture_teardown);
  g_test_add ("/notify/state/other-account-starts-afresh", Fixture, NULL, fixture_setup,
              test_a_different_account_starts_afresh, fixture_teardown);
  g_test_add ("/notify/state/pre-account-state-adopted", Fixture, NULL, fixture_setup,
              test_state_from_before_accounts_were_recorded_is_adopted, fixture_teardown);
  g_test_add ("/notify/state/python-keys", Fixture, NULL, fixture_setup,
              test_state_file_keeps_the_python_keys, fixture_teardown);
  g_test_add_func ("/notify/accounts/muted-or-blocked-dropped-per-reason", test_muted_and_blocked_are_dropped_for_every_reason);
  g_test_add ("/notify/accounts/mute-list-paged", Fixture, NULL, fixture_setup,
              test_mute_list_is_read_page_by_page, fixture_teardown);
  g_test_add ("/notify/accounts/refresh-follows-the-clock", Fixture, NULL, fixture_setup,
              test_refresh_follows_the_clock, fixture_teardown);
  g_test_add ("/notify/accounts/failed-refresh-keeps-lists", Fixture, NULL, fixture_setup,
              test_failed_refresh_keeps_the_last_good_lists, fixture_teardown);
  g_test_add ("/notify/accounts/unloaded-lists-fail-closed", Fixture, NULL, fixture_setup,
              test_unloaded_lists_fail_closed, fixture_teardown);
  g_test_add_func ("/notify/muted-words/drop-matching", test_muted_words_drop_matching_notifications);
  g_test_add ("/notify/muted-words/no-text-not-hidden", Fixture, NULL, fixture_setup,
              test_muted_word_ignores_a_notification_without_text, fixture_teardown);
  g_test_add ("/notify/muted-words/unreadable-fails-closed", Fixture, NULL, fixture_setup,
              test_unreadable_preferences_fail_closed, fixture_teardown);
  g_test_add ("/notify/labels/warned-author-hidden", Fixture, NULL, fixture_setup,
              test_warned_author_is_hidden_plain_author_shown, fixture_teardown);
  g_test_add ("/notify/labels/accept-labelers-header", Fixture, NULL, fixture_setup,
              test_accept_labelers_header_names_the_subscribed_labelers, fixture_teardown);
  g_test_add_func ("/notify/quiet-hours/window", test_quiet_hours);
  g_test_add_func ("/notify/quiet-hours/unusable-is-off", test_unusable_quiet_hours_are_off);
  g_test_add_func ("/notify/dnd/detection", test_desktop_dnd_detection);
  g_test_add_func ("/notify/urgency", test_urgency);
  g_test_add_func ("/notify/dbus/dnd-inhibited-property", test_dnd_from_inhibited_property);
  g_test_add_func ("/notify/dbus/dnd-server-information", test_dnd_from_the_server_information);
  g_test_add_func ("/notify/dbus/urgency-hint", test_urgency_hint_is_sent);
  g_test_add_func ("/notify/dbus/body-escaped-with-markup", test_body_is_escaped_only_with_markup);
  g_test_add_func ("/notify/dbus/click-opens-link", test_click_opens_the_link);
  g_test_add_func ("/notify/dbus/closed-forgets-link", test_closed_notification_forgets_its_link);
  return g_test_run ();
}
