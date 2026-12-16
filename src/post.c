#include "post.h"

gsize
am_post_grapheme_count (const gchar *text)
{
  (void) text;
  return 0;
}

GPtrArray *
am_post_facets (const gchar *text, gpointer resolve_handle, gpointer user_data, GError **error)
{
  (void) text; (void) resolve_handle; (void) user_data;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gchar **
am_post_default_langs (void)
{
  return NULL;
}

gchar *
am_post_now (void)
{
  return NULL;
}

gboolean
am_post_validate (const gchar *text, GPtrArray *images, GError **error)
{
  (void) text; (void) images;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gchar *
am_post_publish (gpointer session, const gchar *text, GPtrArray *images, gchar **langs,
                 GVariant *reply_to, GError **error)
{
  (void) session; (void) text; (void) images; (void) langs; (void) reply_to;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}
