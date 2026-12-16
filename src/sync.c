#include "sync.h"

AmSyncPaths *
am_sync_paths_default (GError **error)
{
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

void
am_sync_paths_free (AmSyncPaths *paths)
{
  (void) paths;
}

gchar *
am_sync_paths_state_file (const AmSyncPaths *paths)
{
  (void) paths;
  return NULL;
}

gchar *
am_sync_paths_avatar_file (const AmSyncPaths *paths)
{
  (void) paths;
  return NULL;
}

gchar *
am_sync_paths_lock_file (const AmSyncPaths *paths)
{
  (void) paths;
  return NULL;
}

gchar *
am_sync_paths_face (const AmSyncPaths *paths)
{
  (void) paths;
  return NULL;
}

gchar *
am_sync_paths_face_icon (const AmSyncPaths *paths)
{
  (void) paths;
  return NULL;
}

void
am_sync_result_clear (AmSyncResult *result)
{
  (void) result;
}

gchar *
am_sync_sha256 (const guint8 *data, gsize len)
{
  (void) data; (void) len;
  return NULL;
}

gchar *
am_sync_file_sha256 (const gchar *path, GError **error)
{
  (void) path;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_sync_atomic_write (const gchar *path, const guint8 *data, gsize len, guint mode, GError **error)
{
  (void) path; (void) data; (void) len; (void) mode;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

GVariant *
am_sync_load_state (const AmSyncPaths *paths, GError **error)
{
  (void) paths;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_sync_save_state (const AmSyncPaths *paths, GVariant *state, GError **error)
{
  (void) paths; (void) state;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gchar *
am_sync_normalise_name (const gchar *name)
{
  (void) name;
  return NULL;
}

GBytes *
am_sync_prepare_image (const guint8 *data, gsize len, GError **error)
{
  (void) data; (void) len;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_sync_run (const gchar *did, gpointer client, gpointer accounts, const AmSyncPaths *paths,
             gboolean dry_run, gboolean force, AmSyncResult *result, GError **error)
{
  (void) did; (void) client; (void) accounts; (void) paths;
  (void) dry_run; (void) force; (void) result;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}
