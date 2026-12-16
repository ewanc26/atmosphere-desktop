#include "composer.h"

gboolean
am_composer_split_files (const gchar * const *paths, gchar **text, GPtrArray **files, GError **error)
{
  (void) paths; (void) text; (void) files;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gint
am_composer_run (AmComposerPublishFunc publish, gpointer user_data, const gchar * const *paths,
                 const gchar *text, const gchar *web_url, GError **error)
{
  (void) publish; (void) user_data; (void) paths; (void) text; (void) web_url;
  am_error_not_implemented (error, G_STRFUNC);
  return 1;
}
