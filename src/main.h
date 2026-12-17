/* Replaces the Python __main__ module (the module entry point). The package
 * version in the Python __init__ module is already provided by version.h. */
#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* Entry point: runs am_cli_main and returns its exit code (__main__). */
gint am_main (gint argc, gchar **argv);

G_END_DECLS
