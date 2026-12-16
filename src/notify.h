/* Replaces atmosphere_desktop/notify.py: freedesktop notifications, the poll
 * cursor and quiet hours. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_NOTIFY_MAX_INDIVIDUAL 4
#define AM_NOTIFY_EPOCH "1970-01-01T00:00:00.000Z"
#define AM_NOTIFY_HOLD_FRESH_SECONDS 3600

/* One notification to show (Item). */
typedef struct {
  gchar *summary;
  gchar *body;
  gchar *url;          /* NULL if there is no link */
  gchar *indexed_at;
  gchar *reason;
  gchar *icon_url;     /* NULL if there is no icon */
} AmNotifyItem;

void am_notify_item_clear (AmNotifyItem *item);

typedef struct _AmNotifyCursor AmNotifyCursor;

/* The poll cursor and held items, kept in the state directory (Cursor).
 * Signature inferred from use; confirm in the port. */
AmNotifyCursor *am_notify_cursor_new (const gchar *state_dir, GError **error);
void am_notify_cursor_free (AmNotifyCursor *cursor);

/* Last seen indexedAt, or NULL (Cursor.load). */
gchar *am_notify_cursor_load (AmNotifyCursor *cursor, GError **error);

/* Save the cursor; end_hold clears the hold (Cursor.save). */
gboolean am_notify_cursor_save (AmNotifyCursor *cursor, const gchar *value, gboolean end_hold, GError **error);

/* Bind the cursor to an account DID, or clear it with NULL (Cursor.bind). */
gboolean am_notify_cursor_bind (AmNotifyCursor *cursor, const gchar *did, GError **error);

/* Reset the cursor and any held items (Cursor.reset). */
gboolean am_notify_cursor_reset (AmNotifyCursor *cursor, GError **error);

/* Describe one API notification, or FALSE for one that is not shown (describe). */
gboolean am_notify_describe (GVariant *notification, const gchar *web_client, AmNotifyItem *item, GError **error);

/* Summary item for several notifications (summary_item). */
gboolean am_notify_summary_item (GPtrArray *items, const gchar *web_client, AmNotifyItem *item, GError **error);

/* Notification urgency for a reason, as the freedesktop urgency byte (urgency_for). */
guint8 am_notify_urgency_for (const gchar *reason);

/* TRUE if the reason is in the configured mutes (muted_reasons). */
gboolean am_notify_is_muted (GVariant *config, const gchar *reason);

/* TRUE if the current time is inside quiet hours from config (in_quiet_hours). */
gboolean am_notify_in_quiet_hours (GVariant *config, GDateTime *now, GError **error);

/* TRUE if the desktop has do-not-disturb on (desktop_dnd). */
gboolean am_notify_desktop_dnd (gboolean inhibited, const gchar *server_name, const gchar *server_vendor);

/* Poll once and show new items; returns how many were shown (poll). */
gint am_notify_poll (gpointer session, AmNotifyCursor *cursor, const gchar *web_client, gboolean drop, GError **error);

G_END_DECLS
