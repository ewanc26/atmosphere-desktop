#include "notify.h"

void
am_notify_item_clear (AmNotifyItem *item)
{
  (void) item;
}

AmNotifyCursor *
am_notify_cursor_new (const gchar *state_dir, GError **error)
{
  (void) state_dir;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

void
am_notify_cursor_free (AmNotifyCursor *cursor)
{
  (void) cursor;
}

gchar *
am_notify_cursor_load (AmNotifyCursor *cursor, GError **error)
{
  (void) cursor;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_notify_cursor_save (AmNotifyCursor *cursor, const gchar *value, gboolean end_hold, GError **error)
{
  (void) cursor; (void) value; (void) end_hold;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gboolean
am_notify_cursor_bind (AmNotifyCursor *cursor, const gchar *did, GError **error)
{
  (void) cursor; (void) did;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gboolean
am_notify_cursor_reset (AmNotifyCursor *cursor, GError **error)
{
  (void) cursor;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gboolean
am_notify_describe (GVariant *notification, const gchar *web_client, AmNotifyItem *item, GError **error)
{
  (void) notification; (void) web_client; (void) item;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gboolean
am_notify_summary_item (GPtrArray *items, const gchar *web_client, AmNotifyItem *item, GError **error)
{
  (void) items; (void) web_client; (void) item;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

guint8
am_notify_urgency_for (const gchar *reason)
{
  (void) reason;
  return 0;
}

gboolean
am_notify_is_muted (GVariant *config, const gchar *reason)
{
  (void) config; (void) reason;
  return FALSE;
}

gboolean
am_notify_in_quiet_hours (GVariant *config, GDateTime *now, GError **error)
{
  (void) config; (void) now;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gboolean
am_notify_desktop_dnd (gboolean inhibited, const gchar *server_name, const gchar *server_vendor)
{
  (void) inhibited; (void) server_name; (void) server_vendor;
  return FALSE;
}

gint
am_notify_poll (gpointer session, AmNotifyCursor *cursor, const gchar *web_client, gboolean drop, GError **error)
{
  (void) session; (void) cursor; (void) web_client; (void) drop;
  am_error_not_implemented (error, G_STRFUNC);
  return 0;
}
