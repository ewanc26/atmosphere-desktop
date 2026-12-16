#include "media.h"

GBytes *
am_media_strip_jpeg (const guint8 *data, gsize len, GError **error)
{
  (void) data; (void) len;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

GBytes *
am_media_strip_png (const guint8 *data, gsize len, GError **error)
{
  (void) data; (void) len;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_media_dimensions (const guint8 *data, gsize len, gint *width, gint *height)
{
  (void) data; (void) len; (void) width; (void) height;
  return FALSE;
}

gint
am_media_exif_orientation (const guint8 *data, gsize len)
{
  (void) data; (void) len;
  return 0;
}

GBytes *
am_media_prepare_post_image (const guint8 *data, gsize len, gchar **mime, gint *width, gint *height,
                             GError **error)
{
  (void) data; (void) len; (void) mime; (void) width; (void) height;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}
