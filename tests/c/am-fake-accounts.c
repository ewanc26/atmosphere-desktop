/* The fake org.freedesktop.Accounts (am-fake-accounts.h). */
#include <string.h>
#include <unistd.h>
#include <glib.h>
#include <gio/gio.h>
#include "accounts.h"
#include "am-fake-accounts.h"

/* The introspection data for the two interfaces the module uses. */
static const gchar fake_xml[] =
  "<node>"
  "  <interface name='" AM_ACCOUNTS_BUS_NAME "'>"
  "    <method name='FindUserById'>"
  "      <arg type='x' name='id' direction='in'/>"
  "      <arg type='o' name='path' direction='out'/>"
  "    </method>"
  "  </interface>"
  "  <interface name='" AM_ACCOUNTS_USER_IFACE "'>"
  "    <property name='RealName' type='s' access='read'/>"
  "    <property name='IconFile' type='s' access='read'/>"
  "    <method name='SetRealName'>"
  "      <arg type='s' name='name' direction='in'/>"
  "    </method>"
  "    <method name='SetIconFile'>"
  "      <arg type='s' name='path' direction='in'/>"
  "    </method>"
  "  </interface>"
  "</node>";

typedef AmFakeAccounts Fake;

gboolean
am_fake_accounts_private_bus_ready (void)
{
  const gchar *session = g_getenv ("DBUS_SESSION_BUS_ADDRESS");

  if (g_getenv ("AM_TEST_PRIVATE_BUS") == NULL)
    return FALSE;
  /* Refuse to run unless the system bus is the private one, never the host's. */
  g_assert_nonnull (session);
  g_assert_cmpstr (g_getenv ("DBUS_SYSTEM_BUS_ADDRESS"), ==, session);
  return TRUE;
}

static void
handle_method (GDBusConnection *connection, const gchar *sender, const gchar *object_path,
               const gchar *iface, const gchar *method, GVariant *params,
               GDBusMethodInvocation *invocation, gpointer data)
{
  Fake *fake = data;

  if (g_strcmp0 (method, "FindUserById") == 0)
    {
      gint64 id;

      g_variant_get (params, "(x)", &id);
      if (id == (gint64) getuid ())
        g_dbus_method_invocation_return_value (invocation,
                                               g_variant_new ("(o)", fake->user_path));
      else
        g_dbus_method_invocation_return_dbus_error (invocation,
                                                    "org.freedesktop.Accounts.Error.UserDoesNotExist",
                                                    "no such user");
      return;
    }

  if (g_strcmp0 (method, "SetRealName") == 0 || g_strcmp0 (method, "SetIconFile") == 0)
    {
      const gchar *value;
      gboolean is_name = g_strcmp0 (method, "SetRealName") == 0;
      guint i;

      g_variant_get (params, "(&s)", &value);
      for (i = 0; i < fake->deny->len; i++)
        if (g_strcmp0 (g_ptr_array_index (fake->deny, i), method) == 0)
          {
            g_dbus_method_invocation_return_dbus_error (invocation,
                                                        "org.freedesktop.Accounts.Error.Failed",
                                                        "refused by the fake");
            return;
          }
      /* AccountsService refuses names with ':' (the fake does the same). */
      if (is_name && strchr (value, ':') != NULL)
        {
          g_dbus_method_invocation_return_dbus_error (invocation,
                                                      "org.freedesktop.Accounts.Error.Failed",
                                                      "invalid characters");
          return;
        }

      g_mutex_lock (&fake->lock);
      g_ptr_array_add (fake->writes, g_strdup_printf ("%s:%s", method, value));
      if (is_name)
        {
          g_free (fake->real_name);
          fake->real_name = g_strdup (value);
        }
      else
        {
          g_free (fake->icon_file);
          fake->icon_file = g_strdup (value);
        }
      g_mutex_unlock (&fake->lock);
      g_dbus_method_invocation_return_value (invocation, NULL);
      return;
    }

  g_dbus_method_invocation_return_error (invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
                                         "no method %s", method);
  (void) connection; (void) sender; (void) object_path; (void) iface;
}

static GVariant *
handle_get_property (GDBusConnection *connection, const gchar *sender, const gchar *object_path,
                     const gchar *iface, const gchar *property, GError **error, gpointer data)
{
  Fake *fake = data;
  GVariant *value = NULL;

  g_mutex_lock (&fake->lock);
  if (g_strcmp0 (property, "RealName") == 0)
    value = g_variant_new_string (fake->real_name);
  else if (g_strcmp0 (property, "IconFile") == 0)
    value = g_variant_new_string (fake->icon_file);
  g_mutex_unlock (&fake->lock);
  (void) connection; (void) sender; (void) object_path; (void) iface; (void) error;
  return value;
}

static const GDBusInterfaceVTable fake_vtable = {
  .method_call = handle_method,
  .get_property = handle_get_property,
};

static void
register_objects (Fake *fake)
{
  g_dbus_connection_register_object (fake->connection, AM_ACCOUNTS_ROOT_PATH,
                                     g_dbus_node_info_lookup_interface (fake->info, AM_ACCOUNTS_BUS_NAME),
                                     &fake_vtable, fake, NULL, NULL);
  g_dbus_connection_register_object (fake->connection, fake->user_path,
                                     g_dbus_node_info_lookup_interface (fake->info, AM_ACCOUNTS_USER_IFACE),
                                     &fake_vtable, fake, NULL, NULL);
}

static void
on_name_acquired (GDBusConnection *connection, const gchar *name, gpointer data)
{
  g_atomic_int_set (&((Fake *) data)->acquired, 1);
  (void) connection; (void) name;
}

/* The fake runs on its own thread and context, so the module's blocking calls
 * from the test thread do not stop it from answering. It uses a connection of
 * its own: g_bus_get_sync would return a cached one that another thread may
 * already be dispatching. */
static gpointer
fake_thread (gpointer data)
{
  Fake *fake = data;
  GError *error = NULL;

  g_main_context_push_thread_default (fake->context);
  fake->connection = g_dbus_connection_new_for_address_sync (
    g_getenv ("DBUS_SESSION_BUS_ADDRESS"),
    G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
    NULL, NULL, &error);
  g_assert_no_error (error);
  register_objects (fake);
  fake->owner = g_bus_own_name_on_connection (fake->connection, AM_ACCOUNTS_BUS_NAME,
                                              G_BUS_NAME_OWNER_FLAGS_NONE,
                                              on_name_acquired, NULL, fake, NULL);
  g_main_loop_run (fake->loop);
  g_bus_unown_name (fake->owner);
  g_dbus_connection_close_sync (fake->connection, NULL, NULL);
  g_object_unref (fake->connection);
  g_main_context_pop_thread_default (fake->context);
  return NULL;
}

AmFakeAccounts *
am_fake_accounts_start (const gchar *real_name, const gchar *icon_file)
{
  Fake *fake = g_new0 (Fake, 1);
  GError *error = NULL;
  gint64 waited;

  fake->info = g_dbus_node_info_new_for_xml (fake_xml, &error);
  g_assert_no_error (error);
  fake->user_path = g_strdup_printf ("%s/User%u", AM_ACCOUNTS_ROOT_PATH, (guint) getuid ());
  fake->real_name = g_strdup (real_name);
  fake->icon_file = g_strdup (icon_file);
  fake->writes = g_ptr_array_new_with_free_func (g_free);
  fake->deny = g_ptr_array_new_with_free_func (g_free);
  g_mutex_init (&fake->lock);
  fake->context = g_main_context_new ();
  fake->loop = g_main_loop_new (fake->context, FALSE);
  fake->thread = g_thread_new ("fake-accounts", fake_thread, fake);

  /* Wait for the name to be owned before the module is asked anything. */
  for (waited = 0; !g_atomic_int_get (&fake->acquired) && waited < 10 * G_USEC_PER_SEC;
       waited += 10000)
    g_usleep (10000);
  g_assert_cmpint (g_atomic_int_get (&fake->acquired), ==, 1);
  return fake;
}

static gboolean
quit_loop (gpointer data)
{
  g_main_loop_quit (data);
  return G_SOURCE_REMOVE;
}

void
am_fake_accounts_stop (AmFakeAccounts *fake)
{
  g_main_context_invoke (fake->context, quit_loop, fake->loop);
  g_thread_join (fake->thread);
  g_main_loop_unref (fake->loop);
  g_main_context_unref (fake->context);
  g_dbus_node_info_unref (fake->info);
  g_mutex_clear (&fake->lock);
  g_free (fake->user_path);
  g_free (fake->real_name);
  g_free (fake->icon_file);
  g_ptr_array_unref (fake->writes);
  g_ptr_array_unref (fake->deny);
  g_free (fake);
}

