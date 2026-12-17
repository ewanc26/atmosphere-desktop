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
#include "am-fake-accounts.h"
#include "am-test-util.h"

#define FAKE_REAL_NAME "Alice"
#define FAKE_ICON "/var/lib/AccountsService/icons/alice"

/* Test-local view of the shared fake (am-fake-accounts.h). */
typedef AmFakeAccounts Fake;

static gboolean
private_bus_ready (void)
{
  return am_fake_accounts_private_bus_ready ();
}

static Fake *
fake_start (void)
{
  return am_fake_accounts_start (FAKE_REAL_NAME, FAKE_ICON);
}

static void
fake_stop (Fake *fake)
{
  am_fake_accounts_stop (fake);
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
