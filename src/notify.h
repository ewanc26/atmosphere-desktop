/* Replaces the Python notify module: new AT Protocol notifications shown as
 * freedesktop notifications, the poll cursor and the held state, quiet hours
 * and Do Not Disturb. Reads only: nothing is marked read on the account. The
 * notification server is org.freedesktop.Notifications on the session bus. */
#pragma once

#include <glib.h>
#include <gio/gio.h>
#include "am-error.h"
#include "plugin.h"
#include "session.h"

G_BEGIN_DECLS

#define AM_NOTIFY_MAX_INDIVIDUAL 4
#define AM_NOTIFY_EPOCH "1970-01-01T00:00:00.000Z"
#define AM_NOTIFY_HOLD_FRESH_SECONDS 3600
#define AM_NOTIFY_STATE_FILE "notifications.json"  /* in the state directory (the Python cli module) */
#define AM_NOTIFY_BODY_MAX 300                    /* code points, as Python's body[:300] */
#define AM_NOTIFY_APP_NAME "AT Protocol"
#define AM_NOTIFY_DESKTOP_ENTRY "uk.ewancroft.AtmosphereDesktop"

/* One notification to show (Item). Every string is owned; NULL where Python has None. */
typedef struct {
  gchar *summary;
  gchar *body;
  gchar *url;          /* NULL if there is no link */
  gchar *indexed_at;
  gchar *reason;
  gchar *icon_url;     /* NULL if there is no icon */
} AmNotifyItem;

void am_notify_item_clear (AmNotifyItem *item);

/* The poll cursor: the state file under the state directory, with its lock file
 * (Cursor). The file belongs to one account. */
typedef struct _AmNotifyCursor AmNotifyCursor;

AmNotifyCursor *am_notify_cursor_new (const gchar *state_dir, GError **error);
void am_notify_cursor_free (AmNotifyCursor *cursor);

/* The plugins that may drop notifications polled through this cursor (plugin.h). Not
 * owned: the caller keeps plugins alive while the cursor polls. NULL: none. */
void am_notify_cursor_set_plugins (AmNotifyCursor *cursor, AmPlugins *plugins);

/* Last seen indexedAt, or NULL (Cursor.load). New string. */
gchar *am_notify_cursor_load (AmNotifyCursor *cursor, GError **error);

/* Save the cursor; end_hold clears the hold in the same write (Cursor.save). */
gboolean am_notify_cursor_save (AmNotifyCursor *cursor, const gchar *value, gboolean end_hold, GError **error);

/* The DID the state belongs to, or NULL (Cursor.account). New string. */
gchar *am_notify_cursor_account (AmNotifyCursor *cursor, GError **error);

/* Bind the state to an account DID; NULL or "" does nothing (Cursor.bind). */
gboolean am_notify_cursor_bind (AmNotifyCursor *cursor, const gchar *did, GError **error);

/* What is held (Cursor.load_held). counts maps reason to count (GHashTable,
 * string keys, GUINT_TO_POINTER values). items is a GPtrArray of AmNotifyItem *.
 * since is the time the hold was last seen, or -1 outside a hold. The caller frees
 * counts and items; both are set to empty values when nothing is held. */
gboolean am_notify_cursor_load_held (AmNotifyCursor *cursor, GHashTable **counts, GPtrArray **items,
                                     gdouble *since, GError **error);

/* Forget the cursor, the hold and the account, under the lock (Cursor.reset). */
gboolean am_notify_cursor_reset (AmNotifyCursor *cursor, GError **error);

/* Describe one API notification (a{sv}). FALSE, with no error, for one that is
 * not shown (describe returning None). */
gboolean am_notify_describe (GVariant *notification, const gchar *web_client, AmNotifyItem *item, GError **error);

/* Summary item for several notifications (summary_item). count < 0 means the
 * number of items; reason may be NULL. Items must not be empty. */
gboolean am_notify_summary_item (const GPtrArray *items, const gchar *web_client, gint count,
                                 const gchar *reason, AmNotifyItem *item, GError **error);

/* freedesktop urgency for a reason: 1 normal for mention, reply and quote, else 0 low (urgency_for). */
guint8 am_notify_urgency_for (const gchar *reason);

/* Reasons whose notification type is switched off in the config, NULL-terminated,
 * free with g_strfreev. Only a JSON false mutes a type (muted_reasons). */
GStrv am_notify_muted_reasons (GVariant *config);

/* The quiet hours as seconds from midnight. FALSE when off or unusable (quiet_hours). */
gboolean am_notify_quiet_hours (GVariant *config, gint *start, gint *end);

/* TRUE if now (NULL for the local time) is inside the quiet hours (in_quiet_hours). */
gboolean am_notify_in_quiet_hours (GVariant *config, GDateTime *now);

/* TRUE if Do Not Disturb is on (desktop_dnd). inhibited is the server's Inhibited
 * property: 1 on, 0 off, -1 not given. */
gboolean am_notify_desktop_dnd (gint inhibited, const gchar *server_name, const gchar *server_vendor);

/* Show one item. Returns FALSE with error set if the server refuses (the show
 * callback of am_notify_poll). */
typedef gboolean (*AmNotifyShowFunc) (const AmNotifyItem *item, gpointer user_data, GError **error);

/* The accounts the user mutes or blocks, whose notifications are never shown. The
 * lists come from app.bsky.graph.getMutes and getBlocks, fetched at sign-in and
 * refreshed on a timer (am_notify_accounts_refresh_if_due). */
#define AM_NOTIFY_ACCOUNTS_REFRESH_SECONDS 900

typedef struct _AmNotifyAccounts AmNotifyAccounts;

AmNotifyAccounts *am_notify_accounts_new (void);
void am_notify_accounts_free (AmNotifyAccounts *accounts);

/* TRUE once a complete fetch has succeeded (the lists are in use). */
gboolean am_notify_accounts_loaded (const AmNotifyAccounts *accounts);

/* Fetch both lists if they are missing or older than AM_NOTIFY_ACCOUNTS_REFRESH_SECONDS
 * at now_us (a monotonic time in microseconds). Each list is read page by page; a
 * list that fails keeps the last good one, and the lists change only when both
 * fetches succeed. FALSE with error set when a fetch fails. */
gboolean am_notify_accounts_refresh_if_due (AmNotifyAccounts *accounts, AmSession *session, gint64 now_us,
                                            GError **error);

/* Fetch both lists now, whatever their age (sign-in, and the daemon's timer). Same
 * rules as am_notify_accounts_refresh_if_due: a failure keeps the last good lists. */
gboolean am_notify_accounts_refresh (AmNotifyAccounts *accounts, AmSession *session, gint64 now_us,
                                     GError **error);

/* Forget the lists (another account is signed in): they are unloaded until the next
 * fetch, so one account's lists never filter another's notifications. */
void am_notify_accounts_reset (AmNotifyAccounts *accounts);

/* Fetch, show what is new through show, and advance the cursor (poll). muted is a
 * NULL-terminated list of reasons never shown, or NULL. accounts, or NULL, drops the
 * notifications of muted and blocked accounts, and those matching the user's muted
 * words, before they are shown or held; the
 * cursor still moves past them. The lists are refreshed first when due: if they have
 * never loaded and cannot, the poll fails and nothing is shown. With hold, nothing is
 * shown: new items wait in the state (or are discarded, with drop). did is the
 * account polled; a fetch that lands after the state moved to another account is
 * discarded. Returns how many were shown (or, holding, newly held), or -1 with
 * error set. The lock is never held across the fetch. */
gint am_notify_poll (AmSession *session, AmNotifyCursor *cursor, const gchar *web_client,
                     AmNotifyShowFunc show, gpointer show_data, const gchar * const *muted,
                     AmNotifyAccounts *accounts, gboolean hold, gboolean drop, const gchar *did,
                     GError **error);

/* org.freedesktop.Notifications client (DesktopNotifier). Clicking a notification
 * (ActionInvoked with "default") opens its link, which needs a running GLib main
 * loop (the daemon). Without one the notification still shows. */
typedef struct _AmNotifier AmNotifier;

/* open_url is called with the link of a clicked notification. */
typedef gboolean (*AmNotifyOpenFunc) (const gchar *url, gpointer user_data, GError **error);

AmNotifier *am_notifier_new (AmNotifyOpenFunc open_url, gpointer open_data, const gchar *app_name, GError **error);
void am_notifier_free (AmNotifier *notifier);

/* TRUE if the desktop has Do Not Disturb on (DesktopNotifier.do_not_disturb). */
gboolean am_notifier_do_not_disturb (AmNotifier *notifier);

/* Send one item (DesktopNotifier.__call__). The body is escaped when the server
 * supports markup; the summary is sent as plain text. */
gboolean am_notifier_show (AmNotifier *notifier, const AmNotifyItem *item, GError **error);

G_END_DECLS
