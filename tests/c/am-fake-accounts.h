/* A fake org.freedesktop.Accounts for the C tests, served on the private bus that
 * tests/c/private-bus.sh sets up (the system bus address points there). It serves the
 * current uid only and records every Set* call. Used by test_accounts and test_sync:
 * never the host's AccountsService and never a real account. */
#pragma once

#include <glib.h>

G_BEGIN_DECLS

typedef struct _AmFakeAccounts AmFakeAccounts;

struct _AmFakeAccounts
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
  GPtrArray *writes;      /* "Method:value" for each Set* call, in order */
  GPtrArray *deny;        /* method names to refuse with an error */
};

/* TRUE when the private bus is in use (AM_TEST_PRIVATE_BUS); asserts that the system bus
 * address is the private session bus, never the host's. */
gboolean am_fake_accounts_private_bus_ready (void);

/* Start the fake with the given state and wait until it owns the bus name. */
AmFakeAccounts *am_fake_accounts_start (const gchar *real_name, const gchar *icon_file);
void am_fake_accounts_stop (AmFakeAccounts *fake);

G_END_DECLS
