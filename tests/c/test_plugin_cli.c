/* The plugin subcommands (src/cli.c, docs/plugins.md): plugin list, enable and disable.
 * They only read the plugins directory and edit the "plugins" list in the config, so the
 * tests check that list never runs a plugin (a marker file the plugin would write must not
 * appear), that a name with a path is refused, that an unknown name leaves the config
 * alone, that disable removes a name, and that the config is replaced by a rename. */
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <glib.h>
#include <glib/gstdio.h>
#include "cli.h"
#include "cli-internal.h"
#include "plugin.h"

#define MANIFEST_JSON "{\"name\":\"%s\",\"protocol\":1,\"hooks\":[\"notification\"]}"

static gchar *data_root;         /* XDG_DATA_HOME for the whole process (set before any use) */
static gchar *plugins_dir;       /* data_root/atmosphere-desktop/plugins, where the CLI looks */

/* Every test gets its own HOME and XDG_CONFIG_HOME, and an empty plugins directory. */
static gchar *
fresh (void)
{
  gchar *root = g_dir_make_tmp ("am-plugin-cli-XXXXXX", NULL);
  gchar *config = g_build_filename (root, "config", NULL);
  g_autoptr (GDir) dir = NULL;
  const gchar *file;

  g_setenv ("HOME", root, TRUE);
  g_setenv ("XDG_CONFIG_HOME", config, TRUE);
  g_free (config);

  g_mkdir_with_parents (plugins_dir, 0755);
  dir = g_dir_open (plugins_dir, 0, NULL);
  while (dir != NULL && (file = g_dir_read_name (dir)) != NULL)
    {
      gchar *path = g_build_filename (plugins_dir, file, NULL);

      g_unlink (path);
      g_free (path);
    }
  return root;
}

/* Run the CLI with the given arguments (NULL-terminated, after the program name). */
static gint
cli (const gchar *first, ...)
{
  g_autoptr (GPtrArray) args = g_ptr_array_new_with_free_func (g_free);
  g_autofree gchar **argv = NULL;
  const gchar *arg;
  va_list ap;
  gint rc;
  guint i;

  g_ptr_array_add (args, g_strdup ("atmosphere-desktop"));
  va_start (ap, first);
  for (arg = first; arg != NULL; arg = va_arg (ap, const gchar *))
    g_ptr_array_add (args, g_strdup (arg));
  va_end (ap);

  argv = g_new (gchar *, args->len + 1);
  for (i = 0; i < args->len; i++)
    argv[i] = g_ptr_array_index (args, i);
  argv[args->len] = NULL;
  rc = am_cli_main ((gint) args->len, argv);
  return rc;
}

/* A plugin: an executable NAME (script, mode 0755) and its manifest NAME.json. */
static void
write_plugin (const gchar *name, const gchar *script)
{
  g_autofree gchar *path = g_build_filename (plugins_dir, name, NULL);
  g_autofree gchar *manifest = g_strconcat (path, ".json", NULL);
  g_autofree gchar *json = g_strdup_printf (MANIFEST_JSON, name);

  g_assert_true (g_file_set_contents (path, script, -1, NULL));
  g_assert_cmpint (g_chmod (path, 0755), ==, 0);
  g_assert_true (g_file_set_contents (manifest, json, -1, NULL));
}

/* The enabled list as the loader reads it from the config file (am_plugins_enabled), so a
 * config written by enable and read back from JSON is what the daemon would see. */
static GStrv
enabled_in_config (void)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) cfg = am_cli_load_config (&error);

  g_assert_no_error (error);
  return am_plugins_enabled (cfg);
}

/* list must not run a plugin: the plugin would write a marker file, and the marker must
 * stay absent, for a plugin that is enabled and for one that is not. */
static void
test_list_does_not_run_plugins (void)
{
  g_autofree gchar *root = fresh ();
  g_autofree gchar *marker = g_build_filename (root, "marker", NULL);
  g_autofree gchar *script = g_strdup_printf ("#!/bin/sh\n: > '%s'\nexit 1\n", marker);

  write_plugin ("marker-plugin", script);
  write_plugin ("other-plugin", script);
  g_assert_cmpint (cli ("plugin", "enable", "marker-plugin", NULL), ==, 0);
  g_assert_cmpint (cli ("plugin", "list", NULL), ==, 0);
  g_assert_false (g_file_test (marker, G_FILE_TEST_EXISTS));

  /* enable and disable do not run it either */
  g_assert_cmpint (cli ("plugin", "disable", "marker-plugin", NULL), ==, 0);
  g_assert_false (g_file_test (marker, G_FILE_TEST_EXISTS));

  /* Control: run directly, the same script does write the marker, so the absence above
   * shows that list did not run it and not that the script could not write. */
  {
    g_autofree gchar *plugin = g_build_filename (plugins_dir, "marker-plugin", NULL);
    gchar *argv[] = { plugin, NULL };
    g_autoptr (GError) error = NULL;

    g_assert_true (g_spawn_sync (NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, NULL, NULL, &error));
    g_assert_no_error (error);
    g_assert_true (g_file_test (marker, G_FILE_TEST_EXISTS));
  }
}

/* list is safe with no plugins directory and with a refused plugin in it. */
static void
test_list_empty_and_refused (void)
{
  g_autofree gchar *root = fresh ();
  g_autofree gchar *bad = g_build_filename (plugins_dir, "bad.json", NULL);

  g_assert_cmpint (cli ("plugin", "list", NULL), ==, 0);
  g_assert_true (g_file_set_contents (bad, "{\"name\":\"bad\",\"protocol\":2}", -1, NULL));
  g_assert_cmpint (cli ("plugin", "list", NULL), ==, 0);
}

/* A name with a slash, a dot-dot or a dot is refused, and the config is not touched. */
static void
test_enable_rejects_paths (void)
{
  static const gchar *const bad[] = { "../marker-plugin", "sub/marker-plugin", "..", ".", ".hidden", "", "a..b", NULL };
  g_autofree gchar *root = fresh ();
  guint i;

  write_plugin ("marker-plugin", "#!/bin/sh\nexit 0\n");
  for (i = 0; bad[i] != NULL; i++)
    g_assert_cmpint (cli ("plugin", "enable", bad[i], NULL), ==, 2);
  g_assert_cmpint (cli ("plugin", "disable", "../marker-plugin", NULL), ==, 2);
  {
    g_autofree gchar *path = am_cli_config_path ();

    g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
  }
}

/* An unknown name fails and the config is not written. */
static void
test_enable_unknown_leaves_config (void)
{
  g_autofree gchar *root = fresh ();
  GStrv names;

  write_plugin ("marker-plugin", "#!/bin/sh\nexit 0\n");
  g_assert_cmpint (cli ("plugin", "enable", "marker-plugin", NULL), ==, 0);
  names = enabled_in_config ();
  g_assert_cmpstr (names[0], ==, "marker-plugin");
  g_assert_null (names[1]);
  g_strfreev (names);

  g_assert_cmpint (cli ("plugin", "enable", "no-such-plugin", NULL), ==, 1);
  names = enabled_in_config ();
  g_assert_cmpstr (names[0], ==, "marker-plugin");
  g_assert_null (names[1]);
  g_strfreev (names);
}

/* disable removes the name, and only that name; disabling an unlisted name is a no-op. */
static void
test_disable_removes_name (void)
{
  g_autofree gchar *root = fresh ();
  GStrv names;

  write_plugin ("alpha", "#!/bin/sh\nexit 0\n");
  write_plugin ("beta", "#!/bin/sh\nexit 0\n");
  g_assert_cmpint (cli ("plugin", "enable", "alpha", NULL), ==, 0);
  g_assert_cmpint (cli ("plugin", "enable", "beta", NULL), ==, 0);
  g_assert_cmpint (cli ("plugin", "enable", "beta", NULL), ==, 0);
  names = enabled_in_config ();
  g_assert_cmpuint (g_strv_length (names), ==, 2);
  g_strfreev (names);

  g_assert_cmpint (cli ("plugin", "disable", "alpha", NULL), ==, 0);
  names = enabled_in_config ();
  g_assert_cmpstr (names[0], ==, "beta");
  g_assert_null (names[1]);
  g_strfreev (names);

  g_assert_cmpint (cli ("plugin", "disable", "beta", NULL), ==, 0);
  names = enabled_in_config ();
  g_assert_cmpuint (g_strv_length (names), ==, 0);
  g_strfreev (names);
  g_assert_cmpint (cli ("plugin", "disable", "not-listed", NULL), ==, 0);
}

/* The config is replaced by a rename of a temporary file: the inode changes, and the
 * directory holds only config.json afterwards. */
static void
test_config_write_is_atomic (void)
{
  g_autofree gchar *root = fresh ();
  g_autofree gchar *path = NULL;
  g_autofree gchar *dir = NULL;
  g_autoptr (GDir) listing = NULL;
  struct stat before, after;
  const gchar *file;
  guint count = 0;

  write_plugin ("alpha", "#!/bin/sh\nexit 0\n");
  write_plugin ("beta", "#!/bin/sh\nexit 0\n");
  g_assert_cmpint (cli ("plugin", "enable", "alpha", NULL), ==, 0);
  path = am_cli_config_path ();
  dir = g_path_get_dirname (path);
  g_assert_cmpint (stat (path, &before), ==, 0);

  g_assert_cmpint (cli ("plugin", "enable", "beta", NULL), ==, 0);
  g_assert_cmpint (stat (path, &after), ==, 0);
  g_assert_cmpuint ((guint64) after.st_ino, !=, (guint64) before.st_ino);

  listing = g_dir_open (dir, 0, NULL);
  g_assert_nonnull (listing);
  while ((file = g_dir_read_name (listing)) != NULL)
    {
      g_assert_cmpstr (file, ==, "config.json");
      count++;
    }
  g_assert_cmpuint (count, ==, 1);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  /* Set before anything asks GLib for the user data directory, which it caches. */
  data_root = g_dir_make_tmp ("am-plugin-cli-data-XXXXXX", NULL);
  g_setenv ("XDG_DATA_HOME", data_root, TRUE);
  plugins_dir = g_build_filename (data_root, "atmosphere-desktop", "plugins", NULL);
  {
    g_autofree gchar *default_dir = am_plugins_default_dir ();

    g_assert_cmpstr (default_dir, ==, plugins_dir);
  }

  g_test_add_func ("/plugin-cli/list/does-not-run-plugins", test_list_does_not_run_plugins);
  g_test_add_func ("/plugin-cli/list/empty-and-refused", test_list_empty_and_refused);
  g_test_add_func ("/plugin-cli/enable/rejects-paths", test_enable_rejects_paths);
  g_test_add_func ("/plugin-cli/enable/unknown-leaves-config", test_enable_unknown_leaves_config);
  g_test_add_func ("/plugin-cli/disable/removes-name", test_disable_removes_name);
  g_test_add_func ("/plugin-cli/config/write-is-atomic", test_config_write_is_atomic);
  {
    gint rc = g_test_run ();

    g_free (plugins_dir);
    g_free (data_root);
    return rc;
  }
}
