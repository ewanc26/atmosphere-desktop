/* Replaces atmosphere_desktop/cli.py: the subcommands set, unlink, login, logout, open and
 * notifications, and the config they keep. The subcommands sync, status, post, compose and
 * daemon still run in Python: am_cli_main hands them to the Python launcher with the
 * original arguments (see cli.c). */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

/* Process exit code for an error (exit_code). */
gint am_cli_exit_code (const GError *error);

/* Path to the config file, XDG_CONFIG_HOME first (config_path). Returns a new string. */
gchar *am_cli_config_path (void);

/* Load the config as a{sv}, or an empty dict if none (load_config). */
GVariant *am_cli_load_config (GError **error);

/* Save the config a{sv} (save_config). */
gboolean am_cli_save_config (GVariant *config, GError **error);

/* Run the CLI with argv (main). Returns the exit code. */
gint am_cli_main (gint argc, gchar **argv);

G_END_DECLS
