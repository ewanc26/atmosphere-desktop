#include <glib.h>
#include "media.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;
  gchar *mime = NULL;
  gint width = 0, height = 0;

  g_assert_null (am_media_strip_jpeg (NULL, 0, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_media_strip_png (NULL, 0, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_media_dimensions (NULL, 0, &width, &height));
  g_assert_cmpint (am_media_exif_orientation (NULL, 0), ==, 0);
  g_assert_null (am_media_prepare_post_image (NULL, 0, &mime, &width, &height, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/media/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
