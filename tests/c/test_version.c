/*
 * Checks that the version compiled into the program (src/version.h.in, filled in
 * by Meson) is the project version set in meson.build. Meson passes that version
 * as the argument, so a failed substitution is caught.
 *
 * Usage: test_version VERSION
 */
#include <glib.h>
#include <string.h>

#include "version.h"

int
main(int argc, char **argv)
{
	int ok;

	if (argc != 2) {
		g_printerr("usage: %s VERSION\n", argv[0]);
		return 2;
	}
	ok = strcmp(argv[1], am_version()) == 0;
	if (!ok)
		g_printerr("C version %s, meson.build version %s\n", am_version(), argv[1]);
	return ok ? 0 : 1;
}
