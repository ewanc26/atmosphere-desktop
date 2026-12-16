/* Ports the AccountsService behaviour of atmosphere_desktop/accounts.py. The
 * D-Bus cases need a private bus: tests/c/private-bus.sh sets it up, with the
 * system bus address pointed at the private session bus. A fake
 * org.freedesktop.Accounts serves the current uid there, so no real account
 * is read or changed. Without the private bus the cases are skipped. */
#include <string.h>
#include <unistd.h>
#include <glib.h>
#include <gio/gio.h>
#include "accounts.h"
#include "am-test-util.h"

#define FAKE_REAL_NAME "Alice"
#define FAKE_ICON "/var/lib/AccountsService/icons/alice"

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

typedef struct
{
  GThread *thread;
  GMainContext *context;
  GMainLoop *loop;
  GDBusNodeInfo *info;
  GDBusConnection *connection;
  gchar *user_path;
  guint owner;
  gint acquired;          /* set once the fake owns the bus name */
  GMutex lock;            /* guards the state below, read by the test thread */
  gchar *real_name;
  gchar *icon_file;
} Fake;

static gboolean
private_bus_ready (void)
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

      g_variant_get (params, "(&s)", &value);
      /* AccountsService refuses names with ':' (the fake does the same). */
      if (is_name && strchr (value, ':') != NULL)
        {
          g_dbus_method_invocation_return_dbus_error (invocation,
                                                      "org.freedesktop.Accounts.Error.Failed",
                                                      "invalid characters");
          return;
        }

      g_mutex_lock (&fake->lock);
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

static Fake *
fake_start (void)
{
  Fake *fake = g_new0 (Fake, 1);
  GError *error = NULL;
  gint64 waited;

  fake->info = g_dbus_node_info_new_for_xml (fake_xml, &error);
  g_assert_no_error (error);
  fake->user_path = g_strdup_printf ("%s/User%u", AM_ACCOUNTS_ROOT_PATH, (guint) getuid ());
  fake->real_name = g_strdup (FAKE_REAL_NAME);
  fake->icon_file = g_strdup (FAKE_ICON);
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

static void
fake_stop (Fake *fake)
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
  g_free (fake);
}

static void
test_absent_service_is_unavailable (void)
{
  GError *error = NULL;

  if (!private_bus_ready ())
    g_test_skip ("needs a private bus (tests/c/private-bus.sh)");

  /* No fake is running, so the name has no owner on the private bus. */
  g_assert_null (am_accounts_new (&error));
  g_assert_error (error, AM_ERROR, AM_ERROR_UNAVAILABLE);
  g_clear_error (&error);
}

static void
test_reads_real_name_and_icon (void)
{
  GError *error = NULL;
  AmAccounts *accounts;
  Fake *fake;
  gchar *name, *icon;

  if (!private_bus_ready ())
    g_test_skip ("needs a private bus (tests/c/private-bus.sh)");

  fake = fake_start ();
  accounts = am_accounts_new (&error);
  g_assert_no_error (error);
  g_assert_nonnull (accounts);

  name = am_accounts_get_real_name (accounts, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (name, ==, FAKE_REAL_NAME);
  icon = am_accounts_get_icon_file (accounts, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (icon, ==, FAKE_ICON);

  g_free (name);
  g_free (icon);
  am_accounts_free (accounts);
  fake_stop (fake);
}

static void
test_sets_real_name_and_icon (void)
{
  GError *error = NULL;
  AmAccounts *accounts;
  Fake *fake;
  gchar *name;

  if (!private_bus_ready ())
    g_test_skip ("needs a private bus (tests/c/private-bus.sh)");

  fake = fake_start ();
  accounts = am_accounts_new (&error);
  g_assert_no_error (error);

  g_assert_true (am_accounts_set_real_name (accounts, "Alice Smith", &error));
  g_assert_no_error (error);
  g_assert_true (am_accounts_set_icon_file (accounts, "/tmp/face.png", &error));
  g_assert_no_error (error);

  /* Read back through the module, so the write reached the service. */
  name = am_accounts_get_real_name (accounts, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (name, ==, "Alice Smith");
  g_free (name);

  /* "" clears the picture, as in Python. */
  g_assert_true (am_accounts_set_icon_file (accounts, "", &error));
  g_assert_no_error (error);
  g_mutex_lock (&fake->lock);
  g_assert_cmpstr (fake->icon_file, ==, "");
  g_mutex_unlock (&fake->lock);

  am_accounts_free (accounts);
  fake_stop (fake);
}

static void
test_refused_name_keeps_old_one (void)
{
  GError *error = NULL;
  AmAccounts *accounts;
  Fake *fake;
  gchar *name;

  if (!private_bus_ready ())
    g_test_skip ("needs a private bus (tests/c/private-bus.sh)");

  fake = fake_start ();
  accounts = am_accounts_new (&error);
  g_assert_no_error (error);

  g_assert_false (am_accounts_set_real_name (accounts, "bad:name", &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_ACCOUNTS);
  g_assert_nonnull (strstr (error->message, "SetRealName"));
  g_clear_error (&error);

  name = am_accounts_get_real_name (accounts, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (name, ==, FAKE_REAL_NAME);
  g_free (name);

  am_accounts_free (accounts);
  fake_stop (fake);
}

static void
test_icon_limit (void)
{
  /* accountsservice refuses icons larger than this (MAX_FILE_SIZE in user.c). */
  g_assert_cmpuint (AM_ACCOUNTS_MAX_ICON_BYTES, ==, 1048576);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/accounts/icon-limit", test_icon_limit);
  g_test_add_func ("/accounts/absent-service-is-unavailable", test_absent_service_is_unavailable);
  g_test_add_func ("/accounts/reads-real-name-and-icon", test_reads_real_name_and_icon);
  g_test_add_func ("/accounts/sets-real-name-and-icon", test_sets_real_name_and_icon);
  g_test_add_func ("/accounts/refused-name-keeps-old-one", test_refused_name_keeps_old_one);
  return g_test_run ();
}
