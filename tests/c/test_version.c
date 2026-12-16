/*
 * Checks that the C port reports the same version as the Python package, so
 * the two cannot drift apart while both exist.
 *
 * Usage: test_version PATH/TO/atmosphere_desktop/__init__.py
 */
#include <glib.h>
#include <string.h>

#include "version.h"

int
main(int argc, char **argv)
{
	const char *marker = "__version__ = \"";
	gchar *contents = NULL;
	gsize length = 0;
	GError *error = NULL;
	const char *start, *end;
	gchar *python_version;
	int ok;

	if (argc != 2) {
		g_printerr("usage: %s PATH/TO/__init__.py\n", argv[0]);
		return 2;
	}
	if (!g_file_get_contents(argv[1], &contents, &length, &error)) {
		g_printerr("%s\n", error->message);
		g_error_free(error);
		return 1;
	}
	start = strstr(contents, marker);
	if (start == NULL) {
		g_printerr("no __version__ in %s\n", argv[1]);
		g_free(contents);
		return 1;
	}
	start += strlen(marker);
	end = strchr(start, '"');
	if (end == NULL) {
		g_printerr("unterminated __version__ in %s\n", argv[1]);
		g_free(contents);
		return 1;
	}
	python_version = g_strndup(start, (gsize)(end - start));
	ok = strcmp(python_version, am_version()) == 0;
	if (!ok)
		g_printerr("C version %s, Python version %s\n", am_version(), python_version);
	g_free(python_version);
	g_free(contents);
	return ok ? 0 : 1;
}
