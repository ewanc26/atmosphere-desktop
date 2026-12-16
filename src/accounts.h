/* Replaces atmosphere_desktop/accounts.py: the AccountsService user object
 * (real name and icon) over GDBus. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_ACCOUNTS_BUS_NAME "org.freedesktop.Accounts"
#define AM_ACCOUNTS_ROOT_PATH "/org/freedesktop/Accounts"
#define AM_ACCOUNTS_USER_IFACE "org.freedesktop.Accounts.User"
#define AM_ACCOUNTS_MAX_ICON_BYTES (1024 * 1024)

typedef struct _AmAccounts AmAccounts;

/* Connect to the current user's AccountsService object (AccountsService).
 * Fails with AM_ERROR_UNAVAILABLE when the service is absent. */
AmAccounts *am_accounts_new (GError **error);

void am_accounts_free (AmAccounts *accounts);

/* Current real name (real_name). Returns a new string. */
gchar *am_accounts_get_real_name (AmAccounts *accounts, GError **error);

/* Current icon file path (icon_file). Returns a new string. */
gchar *am_accounts_get_icon_file (AmAccounts *accounts, GError **error);

/* Set the real name (set_real_name). */
gboolean am_accounts_set_real_name (AmAccounts *accounts, const gchar *name, GError **error);

/* Set the icon file path (set_icon_file). */
gboolean am_accounts_set_icon_file (AmAccounts *accounts, const gchar *path, GError **error);

G_END_DECLS
