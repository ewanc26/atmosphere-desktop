/* Ports the Python desktop tests's Media cases: metadata stripping, dimensions, EXIF orientation and
 * the post image preparation. Every image is built here, so nothing is read from disk or the
 * network. The re-encode cases use GdkPixbuf to decode and encode. */
#include <string.h>
#include <gdk-pixbuf/gdk-pixbuf.h>

#include "media.h"
#include "am-test-util.h"

static guint32
crc32_of (const guint8 *data, gsize len)
{
  guint32 crc = 0xFFFFFFFFu;
  gsize i;

  for (i = 0; i < len; i++)
    {
      gint bit;

      crc ^= data[i];
      for (bit = 0; bit < 8; bit++)
        crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
    }
  return crc ^ 0xFFFFFFFFu;
}

static void
put_be32 (GByteArray *a, guint32 v)
{
  guint8 b[4] = { (guint8) (v >> 24), (guint8) (v >> 16), (guint8) (v >> 8), (guint8) v };

  g_byte_array_append (a, b, 4);
}

/* A PNG chunk: length, then type, data and CRC, where the CRC covers the type and the data. */
static void
add_chunk (GByteArray *a, const gchar *type, const guint8 *data, guint32 len)
{
  GByteArray *body = g_byte_array_new ();

  put_be32 (a, len);
  g_byte_array_append (body, (const guint8 *) type, 4);
  if (len > 0)
    g_byte_array_append (body, data, len);
  g_byte_array_append (a, body->data, body->len);
  put_be32 (a, crc32_of (body->data, body->len));
  g_byte_array_free (body, TRUE);
}

/* A 3x2 greyscale-free RGB PNG, with a tEXt location and an eXIf block unless text is FALSE. */
static GBytes *
tiny_png (gboolean with_text)
{
  static const guint8 ihdr[13] = { 0, 0, 0, 3, 0, 0, 0, 2, 8, 2, 0, 0, 0 };
  /* Opaque image data: the stripper never decodes IDAT, so any bytes will do. */
  static const guint8 idat[] = { 0x78, 0x01, 0x01, 0x16, 0x00, 0xE9, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00,
                                 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
  GByteArray *a = g_byte_array_new ();

  g_byte_array_append (a, (const guint8 *) "\x89PNG\r\n\x1a\n", 8);
  add_chunk (a, "IHDR", ihdr, 13);
  if (with_text)
    {
      static const gchar text[] = "Location\x0051.5,-0.12";
      static const gchar exif[] = "MM\0*secret";

      add_chunk (a, "tEXt", (const guint8 *) text, sizeof text - 1);
      add_chunk (a, "eXIf", (const guint8 *) exif, sizeof exif - 1);
    }
  add_chunk (a, "IDAT", idat, sizeof idat);
  add_chunk (a, "IEND", NULL, 0);
  return g_byte_array_free_to_bytes (a);
}

static void
add_seg (GByteArray *a, guint8 marker, const guint8 *payload, gsize len)
{
  guint8 head[4] = { 0xFF, marker, (guint8) ((len + 2) >> 8), (guint8) (len + 2) };

  g_byte_array_append (a, head, 4);
  g_byte_array_append (a, payload, len);
}

/* A 40x20 JPEG with JFIF, an EXIF block (orientation or a GPS tag), a comment and a fake scan. */
static GBytes *
tiny_jpeg (gint orientation)
{
  static const guint8 jfif[] = { 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 };
  static const guint8 sof[] = { 8, 0, 20, 0, 40, 1, 1, 0x11, 0 };
  static const guint8 sos[] = { 1, 1, 0, 0, 0x3f, 0 };
  static const guint8 scan[] = { 0x12, 0x34, 0xFF, 0xD9 };
  static const guint8 comment[] = "taken at home";
  GByteArray *a = g_byte_array_new ();
  GByteArray *exif = g_byte_array_new ();
  guint8 hdr[] = { 'E', 'x', 'i', 'f', 0, 0, 'M', 'M', 0, '*', 0, 0, 0, 8, 0, 1 };
  guint8 entry[12];

  g_byte_array_append (exif, hdr, sizeof hdr);
  if (orientation > 0)
    {
      /* tag 0x0112 (orientation), SHORT, count 1, value. */
      guint8 e[] = { 0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, (guint8) orientation, 0, 0 };
      memcpy (entry, e, 12);
    }
  else
    {
      /* tag 0x8825 (GPS IFD pointer), LONG, count 1, value "GPS!". */
      guint8 e[] = { 0x88, 0x25, 0, 4, 0, 0, 0, 1, 'G', 'P', 'S', '!' };
      memcpy (entry, e, 12);
    }
  g_byte_array_append (exif, entry, 12);
  g_byte_array_append (exif, (const guint8 *) "\0\0\0\0", 4);

  g_byte_array_append (a, (const guint8 *) "\xff\xd8", 2);
  add_seg (a, 0xE0, jfif, sizeof jfif);
  add_seg (a, 0xE1, exif->data, exif->len);
  add_seg (a, 0xFE, comment, sizeof comment - 1);
  add_seg (a, 0xC0, sof, sizeof sof);
  add_seg (a, 0xDA, sos, sizeof sos);
  g_byte_array_append (a, scan, sizeof scan);
  g_byte_array_free (exif, TRUE);
  return g_byte_array_free_to_bytes (a);
}

static gboolean
contains (GBytes *bytes, const gchar *needle)
{
  gsize len, n = strlen (needle), i;
  const guint8 *data = g_bytes_get_data (bytes, &len);

  for (i = 0; i + n <= len; i++)
    if (memcmp (data + i, needle, n) == 0)
      return TRUE;
  return FALSE;
}

static void
test_png_text_and_exif_removed (void)
{
  GError *error = NULL;
  GBytes *plain = tiny_png (FALSE);
  GBytes *with = tiny_png (TRUE);
  GBytes *out = am_media_strip_png (g_bytes_get_data (with, NULL), g_bytes_get_size (with), &error);
  gint w = 0, h = 0;

  g_assert_nonnull (out);
  g_assert_no_error (error);
  g_assert_false (contains (out, "Location"));
  g_assert_false (contains (out, "secret"));
  g_assert_cmpmem (g_bytes_get_data (out, NULL), g_bytes_get_size (out), g_bytes_get_data (plain, NULL),
                   g_bytes_get_size (plain));
  g_assert_true (am_media_dimensions (g_bytes_get_data (out, NULL), g_bytes_get_size (out), &w, &h));
  g_assert_cmpint (w, ==, 3);
  g_assert_cmpint (h, ==, 2);
  g_bytes_unref (out);
  g_bytes_unref (with);
  g_bytes_unref (plain);
}

static void
test_jpeg_exif_and_comment_removed (void)
{
  GError *error = NULL;
  GBytes *src = tiny_jpeg (0);
  GBytes *out = am_media_strip_jpeg (g_bytes_get_data (src, NULL), g_bytes_get_size (src), &error);
  const guint8 *data;
  gsize len;
  gint w = 0, h = 0;

  g_assert_nonnull (out);
  g_assert_no_error (error);
  g_assert_false (contains (out, "Exif"));
  g_assert_false (contains (out, "taken at home"));
  g_assert_true (contains (out, "JFIF"));
  data = g_bytes_get_data (out, &len);
  g_assert_cmpmem (data + len - 4, 4, "\x12\x34\xff\xd9", 4);
  g_assert_true (am_media_dimensions (data, len, &w, &h));
  g_assert_cmpint (w, ==, 40);
  g_assert_cmpint (h, ==, 20);
  g_bytes_unref (out);
  g_bytes_unref (src);
}

static void
test_orientation (void)
{
  GBytes *rotated = tiny_jpeg (6);
  GBytes *plain = tiny_jpeg (0);

  g_assert_cmpint (am_media_exif_orientation (g_bytes_get_data (rotated, NULL), g_bytes_get_size (rotated)), ==, 6);
  g_assert_cmpint (am_media_exif_orientation (g_bytes_get_data (plain, NULL), g_bytes_get_size (plain)), ==, 1);
  g_bytes_unref (rotated);
  g_bytes_unref (plain);
}

static void
test_prepare_upright_jpeg_needs_no_pixbuf (void)
{
  GError *error = NULL;
  GBytes *src = tiny_jpeg (0);
  gchar *mime = NULL;
  gint w = 0, h = 0;
  GBytes *out = am_media_prepare_post_image (g_bytes_get_data (src, NULL), g_bytes_get_size (src), &mime, &w, &h,
                                             &error);

  g_assert_nonnull (out);
  g_assert_no_error (error);
  g_assert_cmpstr (mime, ==, "image/jpeg");
  g_assert_cmpint (w, ==, 40);
  g_assert_cmpint (h, ==, 20);
  g_assert_false (contains (out, "GPS!"));
  g_free (mime);
  g_bytes_unref (out);
  g_bytes_unref (src);
}

static void
test_truncated_is_refused (void)
{
  GError *error = NULL;
  GBytes *png = tiny_png (TRUE);
  GBytes *jpeg = tiny_jpeg (0);
  GBytes *out;

  out = am_media_strip_png (g_bytes_get_data (png, NULL), g_bytes_get_size (png) - 10, &error);
  g_assert_null (out);
  g_assert_error (error, AM_ERROR, AM_ERROR_MEDIA);
  g_clear_error (&error);

  out = am_media_strip_jpeg (g_bytes_get_data (jpeg, NULL), 30, &error);
  g_assert_null (out);
  g_assert_error (error, AM_ERROR, AM_ERROR_MEDIA);
  g_clear_error (&error);

  g_bytes_unref (png);
  g_bytes_unref (jpeg);
}

/* A solid RGB image of the given size, encoded with GdkPixbuf in format. */
static GBytes *
encoded_image (gint width, gint height, const gchar *format)
{
  GdkPixbuf *pix = gdk_pixbuf_new (GDK_COLORSPACE_RGB, FALSE, 8, width, height);
  gchar *buf = NULL;
  gsize len = 0;
  GBytes *out;

  gdk_pixbuf_fill (pix, 0x3366CCFF);
  g_assert_true (gdk_pixbuf_save_to_buffer (pix, &buf, &len, format, NULL, NULL));
  out = g_bytes_new_take (buf, len);
  g_object_unref (pix);
  return out;
}

static void
test_wide_png_is_reencoded_and_shrunk (void)
{
  GError *error = NULL;
  GBytes *src = encoded_image (4100, 10, "png");
  gchar *mime = NULL;
  gint w = 0, h = 0;
  GBytes *out = am_media_prepare_post_image (g_bytes_get_data (src, NULL), g_bytes_get_size (src), &mime, &w, &h,
                                             &error);

  g_assert_nonnull (out);
  g_assert_no_error (error);
  g_assert_cmpstr (mime, ==, "image/jpeg");
  g_assert_cmpint (w, ==, 2000);
  g_assert_cmpint (h, ==, 5);
  g_assert_cmpuint (g_bytes_get_size (out), <=, AM_MEDIA_MAX_POST_IMAGE_BYTES);
  g_free (mime);
  g_bytes_unref (out);
  g_bytes_unref (src);
}

/* A real 40x20 JPEG from GdkPixbuf, with an EXIF orientation of 6 spliced in after SOI, must come
 * back rotated: GdkPixbuf applies the tag to the pixels, so the result is 20x40. */
static void
test_rotated_jpeg_is_reencoded (void)
{
  GError *error = NULL;
  GBytes *plain = encoded_image (40, 20, "jpeg");
  gsize len = g_bytes_get_size (plain);
  const guint8 *old = g_bytes_get_data (plain, NULL);
  GByteArray *a = g_byte_array_new ();
  guint8 *exif = NULL;
  GBytes *src, *out;
  gchar *mime = NULL;
  gint w = 0, h = 0;
  static const guint8 exif_head[] = { 'E', 'x', 'i', 'f', 0, 0, 'M', 'M', 0, '*', 0, 0, 0, 8, 0, 1,
                                      0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, 6, 0, 0, 0, 0, 0, 0 };

  g_assert_cmpmem (old, 2, "\xff\xd8", 2);
  exif = g_malloc (sizeof exif_head);
  memcpy (exif, exif_head, sizeof exif_head);
  g_byte_array_append (a, old, 2);
  {
    guint8 head[4] = { 0xFF, 0xE1, 0, (guint8) (sizeof exif_head + 2) };

    g_byte_array_append (a, head, 4);
  }
  g_byte_array_append (a, exif, sizeof exif_head);
  g_byte_array_append (a, old + 2, len - 2);
  src = g_byte_array_free_to_bytes (a);
  g_free (exif);
  g_bytes_unref (plain);

  out = am_media_prepare_post_image (g_bytes_get_data (src, NULL), g_bytes_get_size (src), &mime, &w, &h, &error);
  g_assert_nonnull (out);
  g_assert_no_error (error);
  g_assert_cmpstr (mime, ==, "image/jpeg");
  g_assert_cmpint (w, ==, 20);
  g_assert_cmpint (h, ==, 40);
  g_free (mime);
  g_bytes_unref (out);
  g_bytes_unref (src);
}

static void
test_garbage_is_refused (void)
{
  GError *error = NULL;
  static const guint8 junk[] = "not an image at all";
  gchar *mime = NULL;
  gint w = 0, h = 0;
  GBytes *out = am_media_prepare_post_image (junk, sizeof junk - 1, &mime, &w, &h, &error);

  g_assert_null (out);
  g_assert_error (error, AM_ERROR, AM_ERROR_MEDIA);
  g_clear_error (&error);
  g_assert_null (mime);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/media/png/text-and-exif-removed", test_png_text_and_exif_removed);
  g_test_add_func ("/media/jpeg/exif-and-comment-removed", test_jpeg_exif_and_comment_removed);
  g_test_add_func ("/media/orientation", test_orientation);
  g_test_add_func ("/media/prepare/upright-jpeg-needs-no-pixbuf", test_prepare_upright_jpeg_needs_no_pixbuf);
  g_test_add_func ("/media/truncated-is-refused", test_truncated_is_refused);
  g_test_add_func ("/media/prepare/wide-png-is-reencoded", test_wide_png_is_reencoded_and_shrunk);
  g_test_add_func ("/media/prepare/rotated-jpeg", test_rotated_jpeg_is_reencoded);
  g_test_add_func ("/media/prepare/garbage-is-refused", test_garbage_is_refused);
  return g_test_run ();
}
