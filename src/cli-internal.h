/* Internal to cli.c and its tests: the daemon's notification poller, exposed so the C
 * tests can drive one poll with a fake PDS. Not installed; nothing outside cli.c and
 * tests/c/test_cli.c may include it. */
#pragma once

#include <glib.h>
#include "am-error.h"
#include "keyring.h"
#include "notify.h"
#include "plugin.h"
#include "session.h"

G_BEGIN_DECLS

/* Global options, NULL when not given on the command line. */
typedef struct
{
  gchar *plc_url;
  gchar *resolver_url;
  gchar *ca_file;
} CliGlobal;

/* Whether Do Not Disturb is on for the notifier (am_notifier_do_not_disturb). The
 * daemon calls it through the poller; NULL in the poller means the real query. Tests
 * set it to stand in for the desktop. */
typedef gboolean (*PollerDndFunc) (AmNotifier *notifier, gpointer user_data);

/* What the daemon's notification poll keeps between polls (the Python cli module's
 * notification_poller). The config is read again on every poll, and the last good one
 * is kept if the file is half-written. The keyring is opened on the first poll unless
 * store is already set. */
typedef struct
{
  CliGlobal g;               /* copies of the command-line URLs */
  gchar *state_dir;
  AmNotifyCursor *cursor;
  AmNotifier *notifier;
  AmNotifyAccounts *accounts;
  AmPlugins *plugins;        /* loaded once per process; the cursor does not own them */
  AmKeyring *store;
  AmSession *session;
  gchar *session_did;
  GVariant *cfg;
  PollerDndFunc dnd;         /* NULL: am_notifier_do_not_disturb */
  gpointer dnd_data;
} Poller;

/* Drop the session and the DID it belongs to. */
void poller_drop_session (Poller *p);

/* Opens the credential store for the check path (cmd_notifications_check), the only
 * place the check reaches the keyring. Defaults to am_keyring_new, the Secret Service
 * (libsecret). A test sets cli_check_keyring_open to an in-memory store; it must not
 * print, log or write what the store returns. */
typedef AmKeyring *(*CheckKeyringOpenFunc) (GError **error);
extern CheckKeyringOpenFunc cli_check_keyring_open;

/* One check of the linked account (notifications check): returns 0, or the exit code
 * with the error reported on stderr. Exposed so the tests can drive it. */
gint cmd_notifications_check (const CliGlobal *g, GVariant *cfg);

/* One notification poll (the daemon's poll callback): returns how many were shown, or
 * -1 with error set. Temporary errors are marked as such by the caller's retry rules. */
gint daemon_poll (gpointer user_data, GError **error);

G_END_DECLS
