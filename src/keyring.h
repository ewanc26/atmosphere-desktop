/* Replaces atmosphere_desktop/keyring.py: the app password and OAuth material,
 * kept in the Secret Service only. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_KEYRING_SCHEMA_NAME "uk.ewancroft.AtmosphereDesktop"
#define AM_KEYRING_LEGACY_SCHEMA_NAME "uk.ewancroft.AtprotoUserSync"

typedef struct _AmKeyring AmKeyring;

/* Open the Secret Service store (SecretServiceStore). Fails with AM_ERROR_UNAVAILABLE. */
AmKeyring *am_keyring_new (GError **error);

/* In-memory store for tests (MemoryStore). */
AmKeyring *am_keyring_new_memory (void);

void am_keyring_free (AmKeyring *keyring);

/* Load the secret stored for did as a{sv}, or NULL if there is none (load). */
GVariant *am_keyring_load (AmKeyring *keyring, const gchar *did, GError **error);

/* Store the a{sv} secret for did (save). */
gboolean am_keyring_save (AmKeyring *keyring, const gchar *did, GVariant *data, GError **error);

/* Remove the secret for did (clear). */
gboolean am_keyring_clear (AmKeyring *keyring, const gchar *did, GError **error);

G_END_DECLS
