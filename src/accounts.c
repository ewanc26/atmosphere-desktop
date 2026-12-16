#include <string.h>
#include <unistd.h>
#include <gio/gio.h>
#include "accounts.h"

struct _AmAccounts
{
  GDBusConnection *bus;
  gchar *path;   /* this user's AccountsService object */
};

/* Errors that mean AccountsService is not installed or not running, as in the
 * Python version (_ABSENT). */
static const gchar *const absent_errors[] = {
  "org.freedesktop.DBus.Error.ServiceUnknown",
  "org.freedesktop.DBus.Error.NameHasNoOwner",
  "org.freedesktop.DBus.Error.SpawnFailed",
  "org.freedesktop.systemd1.NoSuchUnit",
  "org.freedesktop.systemd1.UnitMasked",
  NULL
};

static void
set_bus_error (GError **error, GError *cause)
{
  gchar *remote = g_dbus_error_get_remote_error (cause);
  gboolean absent = FALSE;
  gsize i;

  for (i = 0; remote != NULL && absent_errors[i] != NULL; i++)
    absent = absent || g_strcmp0 (remote, absent_errors[i]) == 0;
  absent = absent || strstr (cause->message, "masked") != NULL
           || strstr (cause->message, "not provided by any") != NULL;

  if (absent)
    g_set_error (error, AM_ERROR, AM_ERROR_UNAVAILABLE,
                 "AccountsService is not available: %s", cause->message);
  else
    g_set_error (error, AM_ERROR, AM_ERROR_ACCOUNTS, "AccountsService: %s", cause->message);

  g_free (remote);
  g_error_free (cause);
}

static GVariant *
call (AmAccounts *accounts, const gchar *object_path, const gchar *iface,
      const gchar *method, GVariant *args, const GVariantType *reply_type, GError **error)
{
  return g_dbus_connection_call_sync (accounts->bus, AM_ACCOUNTS_BUS_NAME, object_path,
                                      iface, method, args, reply_type,
                                      G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION,
                                      -1, NULL, error);
}

AmAccounts *
am_accounts_new (GError **error)
{
  AmAccounts *accounts;
  GError *err = NULL;
  GVariant *reply;

  accounts = g_new0 (AmAccounts, 1);
  accounts->bus = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &err);
  if (accounts->bus == NULL)
    {
      set_bus_error (error, err);
      g_free (accounts);
      return NULL;
    }

  reply = call (accounts, AM_ACCOUNTS_ROOT_PATH, AM_ACCOUNTS_BUS_NAME, "FindUserById",
                g_variant_new ("(x)", (gint64) getuid ()), G_VARIANT_TYPE ("(o)"), &err);
  if (reply == NULL)
    {
      set_bus_error (error, err);
      am_accounts_free (accounts);
      return NULL;
    }
  g_variant_get (reply, "(o)", &accounts->path);
  g_variant_unref (reply);
  return accounts;
}

void
am_accounts_free (AmAccounts *accounts)
{
  if (accounts == NULL)
    return;
  g_free (accounts->path);
  if (accounts->bus != NULL)
    g_object_unref (accounts->bus);
  g_free (accounts);
}

/* Read one string property of the user interface. */
static gchar *
get_string (AmAccounts *accounts, const gchar *property, GError **error)
{
  GError *err = NULL;
  GVariant *reply, *value;
  gchar *result = NULL;

  reply = call (accounts, accounts->path, "org.freedesktop.DBus.Properties", "Get",
                g_variant_new ("(ss)", AM_ACCOUNTS_USER_IFACE, property),
                G_VARIANT_TYPE ("(v)"), &err);
  if (reply == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_ACCOUNTS, "reading %s: %s", property, err->message);
      g_error_free (err);
      return NULL;
    }

  g_variant_get (reply, "(v)", &value);
  if (g_variant_is_of_type (value, G_VARIANT_TYPE_STRING))
    result = g_strdup (g_variant_get_string (value, NULL));
  else
    g_set_error (error, AM_ERROR, AM_ERROR_ACCOUNTS,
                 "reading %s: not a string", property);

  g_variant_unref (value);
  g_variant_unref (reply);
  return result;
}

/* Call one method of the user interface that takes a single string. */
static gboolean
set_string (AmAccounts *accounts, const gchar *method, const gchar *value, GError **error)
{
  GError *err = NULL;
  GVariant *reply;

  reply = call (accounts, accounts->path, AM_ACCOUNTS_USER_IFACE, method,
                g_variant_new ("(s)", value), NULL, &err);
  if (reply == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_ACCOUNTS, "%s: %s", method, err->message);
      g_error_free (err);
      return FALSE;
    }

  g_variant_unref (reply);
  return TRUE;
}

gchar *
am_accounts_get_real_name (AmAccounts *accounts, GError **error)
{
  g_return_val_if_fail (accounts != NULL, NULL);
  return get_string (accounts, "RealName", error);
}

gchar *
am_accounts_get_icon_file (AmAccounts *accounts, GError **error)
{
  g_return_val_if_fail (accounts != NULL, NULL);
  return get_string (accounts, "IconFile", error);
}

gboolean
am_accounts_set_real_name (AmAccounts *accounts, const gchar *name, GError **error)
{
  g_return_val_if_fail (accounts != NULL && name != NULL, FALSE);
  return set_string (accounts, "SetRealName", name, error);
}

gboolean
am_accounts_set_icon_file (AmAccounts *accounts, const gchar *path, GError **error)
{
  g_return_val_if_fail (accounts != NULL && path != NULL, FALSE);
  /* AccountsService copies the file; "" clears the picture. */
  return set_string (accounts, "SetIconFile", path, error);
}
