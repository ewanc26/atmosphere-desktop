#include "cli.h"

gint
am_cli_exit_code (const GError *error)
{
  (void) error;
  return 1;
}

gchar *
am_cli_config_path (void)
{
  return NULL;
}

GVariant *
am_cli_load_config (GError **error)
{
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_cli_save_config (GVariant *config, GError **error)
{
  (void) config;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gint
am_cli_main (gint argc, gchar **argv)
{
  (void) argc; (void) argv;
  return 1;
}
