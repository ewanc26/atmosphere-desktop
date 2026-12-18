/* The program entry point: the atmosphere-desktop binary (src/main.c is am_main, which
 * the tests call). */
#include <locale.h>
#include <stdlib.h>

#include <glib/gi18n.h>

#include "main.h"

int
main (int argc, char **argv)
{
  /* Messages only: numbers and sorting keep the C locale. ATMOSPHERE_DESKTOP_LOCALEDIR lets a
   * source checkout use the .mo files from its build directory. */
  const gchar *localedir = getenv ("ATMOSPHERE_DESKTOP_LOCALEDIR");

  setlocale (LC_MESSAGES, "");
  bindtextdomain (GETTEXT_PACKAGE, localedir != NULL ? localedir : AM_LOCALEDIR);
  bind_textdomain_codeset (GETTEXT_PACKAGE, "UTF-8");
  textdomain (GETTEXT_PACKAGE);
  return am_main (argc, argv);
}
