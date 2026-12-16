/* Replaces atmosphere_desktop/__main__.py (the module entry point). The package
 * version in atmosphere_desktop/__init__.py is already provided by version.h. */
#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* Entry point: runs am_cli_main and returns its exit code (__main__). */
gint am_main (gint argc, gchar **argv);

G_END_DECLS
