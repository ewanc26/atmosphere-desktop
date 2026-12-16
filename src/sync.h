/* Replaces atmosphere_desktop/sync.py: one-way account sync of the display name
 * and profile picture into AccountsService and ~/.face. Never writes to the
 * profile record. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_SYNC_MAX_DIMENSION 512
#define AM_SYNC_MISSING "missing"

/* State and face paths (Paths). */
typedef struct {
  gchar *state_dir;
  gchar *home;
} AmSyncPaths;

/* Default paths from XDG_STATE_HOME and $HOME (Paths.default). */
AmSyncPaths *am_sync_paths_default (GError **error);
void am_sync_paths_free (AmSyncPaths *paths);

/* Each returns a new string (state_file, avatar_file, lock_file, face, face_icon). */
gchar *am_sync_paths_state_file (const AmSyncPaths *paths);
gchar *am_sync_paths_avatar_file (const AmSyncPaths *paths);
gchar *am_sync_paths_lock_file (const AmSyncPaths *paths);
gchar *am_sync_paths_face (const AmSyncPaths *paths);
gchar *am_sync_paths_face_icon (const AmSyncPaths *paths);

/* Outcome of one sync (Result). */
typedef struct {
  GPtrArray *changes;   /* gchar * */
  GPtrArray *errors;    /* GError * */
  GPtrArray *warnings;  /* gchar * */
  gchar *handle;        /* NULL if none */
} AmSyncResult;

void am_sync_result_clear (AmSyncResult *result);

/* Lower-case hex SHA-256 of data (sha256). Returns a new string. */
gchar *am_sync_sha256 (const guint8 *data, gsize len);

/* SHA-256 of the file at path, or AM_SYNC_MISSING if it does not exist (file_sha256). */
gchar *am_sync_file_sha256 (const gchar *path, GError **error);

/* Write data to path through a temporary file and rename (atomic_write). */
gboolean am_sync_atomic_write (const gchar *path, const guint8 *data, gsize len, guint mode, GError **error);

/* Load and save the sync state as a{sv} (load_state, save_state). */
GVariant *am_sync_load_state (const AmSyncPaths *paths, GError **error);
gboolean am_sync_save_state (const AmSyncPaths *paths, GVariant *state, GError **error);

/* Trim and remove bidi control characters from a display name, or NULL (normalise_name). */
gchar *am_sync_normalise_name (const gchar *name);

/* Resize and re-encode an image for the face, checking it is complete (prepare_image). */
GBytes *am_sync_prepare_image (const guint8 *data, gsize len, GError **error);

/* Sync one account DID (sync). Signature inferred from use; confirm in the port. */
gboolean am_sync_run (const gchar *did, gpointer client, gpointer accounts, const AmSyncPaths *paths,
                      gboolean dry_run, gboolean force, AmSyncResult *result, GError **error);

G_END_DECLS
