#include "media.h"

#include <string.h>

#include <gdk-pixbuf/gdk-pixbuf.h>

#define JPEG_SIG "\xff\xd8\xff"
#define PNG_SIG "\x89PNG\r\n\x1a\n"
#define PNG_SIG_LEN 8
#define POST_IMAGE_BYTES 1000000
#define QUALITY_STEPS 4

static const char *const PNG_DROP[] = { "tEXt", "zTXt", "iTXt", "eXIf", "tIME" };

static guint32
read_be32 (const guint8 *p)
{
  return ((guint32) p[0] << 24) | ((guint32) p[1] << 16) | ((guint32) p[2] << 8) | p[3];
}

static guint16
read_be16 (const guint8 *p)
{
  return (guint16) ((p[0] << 8) | p[1]);
}

static guint16
read_u16 (const guint8 *p, gboolean big)
{
  return big ? read_be16 (p) : (guint16) (p[0] | (p[1] << 8));
}

static guint32
read_u32 (const guint8 *p, gboolean big)
{
  return big ? read_be32 (p)
             : ((guint32) p[0] | ((guint32) p[1] << 8) | ((guint32) p[2] << 16) | ((guint32) p[3] << 24));
}

/* CRC-32 as zlib computes it, for PNG chunks. */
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

static gboolean
is_png_drop (const guint8 *type)
{
  gsize i;

  for (i = 0; i < G_N_ELEMENTS (PNG_DROP); i++)
    if (memcmp (type, PNG_DROP[i], 4) == 0)
      return TRUE;
  return FALSE;
}

static GBytes *
truncated_or_corrupt (GError **error, const gchar *what, const gchar *problem)
{
  g_set_error (error, AM_ERROR, AM_ERROR_MEDIA, "%s is %s", what, problem);
  return NULL;
}

GBytes *
am_media_strip_jpeg (const guint8 *data, gsize len, GError **error)
{
  GByteArray *out;
  gsize i = 2;

  if (data == NULL || len < 2 || data[0] != 0xFF || data[1] != 0xD8)
    {
      g_set_error_literal (error, AM_ERROR, AM_ERROR_MEDIA, "not a JPEG");
      return NULL;
    }
  out = g_byte_array_new ();
  g_byte_array_append (out, data, 2);

  while (i < len)
    {
      guint8 marker;
      guint16 seg_len;
      gboolean keep_icc;

      if (data[i] != 0xFF)
        {
          g_byte_array_free (out, TRUE);
          return truncated_or_corrupt (error, "JPEG", "corrupt");
        }
      while (i < len && data[i] == 0xFF)
        i++;
      if (i >= len)
        {
          g_byte_array_free (out, TRUE);
          return truncated_or_corrupt (error, "JPEG", "truncated");
        }
      marker = data[i];
      i++;
      if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7))
        {
          const guint8 bare[2] = { 0xFF, marker };

          g_byte_array_append (out, bare, 2);
          continue;
        }
      if (marker == 0xD9)
        {
          const guint8 eoi[2] = { 0xFF, 0xD9 };

          g_byte_array_append (out, eoi, 2);
          break;
        }
      if (i + 2 > len)
        {
          g_byte_array_free (out, TRUE);
          return truncated_or_corrupt (error, "JPEG", "truncated");
        }
      seg_len = read_be16 (data + i);
      if (i + seg_len > len)
        {
          g_byte_array_free (out, TRUE);
          return truncated_or_corrupt (error, "JPEG", "truncated");
        }
      /* The segment is FF, marker, length and payload; i is at the length. */
      keep_icc = marker == 0xE2 && i - 2 + 16 <= len && memcmp (data + i + 2, "ICC_PROFILE\0", 12) == 0;
      i += seg_len;
      /* APP0 (JFIF/JFXX) and the ICC colour profile carry no personal data. */
      if ((marker >= 0xE1 && marker <= 0xEF && !keep_icc) || marker == 0xFE)
        continue;
      g_byte_array_append (out, data + (i - seg_len) - 2, seg_len + 2);
      if (marker == 0xDA)
        {
          /* Start of scan: the rest is image data up to EOI. */
          g_byte_array_append (out, data + i, len - i);
          break;
        }
    }
  return g_byte_array_free_to_bytes (out);
}

GBytes *
am_media_strip_png (const guint8 *data, gsize len, GError **error)
{
  GByteArray *out;
  gsize i = PNG_SIG_LEN;

  if (data == NULL || len < PNG_SIG_LEN || memcmp (data, PNG_SIG, PNG_SIG_LEN) != 0)
    {
      g_set_error_literal (error, AM_ERROR, AM_ERROR_MEDIA, "not a PNG");
      return NULL;
    }
  out = g_byte_array_new ();
  g_byte_array_append (out, data, PNG_SIG_LEN);

  while (i + 8 <= len)
    {
      guint32 chunk_len = read_be32 (data + i);
      const guint8 *type = data + i + 4;
      gsize total = 12 + (gsize) chunk_len;
      const guint8 *chunk = data + i;

      if (total > len - i)
        {
          g_byte_array_free (out, TRUE);
          return truncated_or_corrupt (error, "PNG", "truncated");
        }
      if (crc32_of (chunk + 4, 4 + (gsize) chunk_len) != read_be32 (chunk + total - 4))
        {
          g_byte_array_free (out, TRUE);
          return truncated_or_corrupt (error, "PNG", "corrupt");
        }
      i += total;
      if (!is_png_drop (type))
        g_byte_array_append (out, chunk, total);
      if (memcmp (type, "IEND", 4) == 0)
        return g_byte_array_free_to_bytes (out);
    }
  g_byte_array_free (out, TRUE);
  return truncated_or_corrupt (error, "PNG", "truncated");
}

gboolean
am_media_dimensions (const guint8 *data, gsize len, gint *width, gint *height)
{
  if (data == NULL)
    return FALSE;
  if (len >= PNG_SIG_LEN + 16 && memcmp (data, PNG_SIG, PNG_SIG_LEN) == 0)
    {
      *width = (gint) read_be32 (data + 16);
      *height = (gint) read_be32 (data + 20);
      return TRUE;
    }
  if (len >= 2 && data[0] == 0xFF && data[1] == 0xD8)
    {
      gsize i = 2;

      while (i + 9 < len)
        {
          guint8 marker;
          guint16 seg_len;

          if (data[i] != 0xFF)
            return FALSE;
          marker = data[i + 1];
          if (marker == 0xFF)
            {
              i++;
              continue;
            }
          seg_len = read_be16 (data + i + 2);
          if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC)
            {
              *height = (gint) read_be16 (data + i + 5);
              *width = (gint) read_be16 (data + i + 7);
              return TRUE;
            }
          i += 2 + (gsize) seg_len;
        }
    }
  return FALSE;
}

/* The EXIF orientation tag of a JPEG, or 1 (upright) if there is none. */
gint
am_media_exif_orientation (const guint8 *data, gsize len)
{
  gsize i = 2;

  if (data == NULL)
    return 1;
  while (i + 4 <= len && data[i] == 0xFF)
    {
      guint8 marker = data[i + 1];
      guint16 seg_len;
      gsize seg_end;

      if (marker == 0xDA)
        break;
      seg_len = read_be16 (data + i + 2);
      seg_end = MIN (len, i + 2 + (gsize) seg_len);
      if (marker == 0xE1 && seg_end >= i + 10 && memcmp (data + i + 4, "Exif\0\0", 6) == 0)
        {
          const guint8 *tiff = data + i + 10;
          gsize tiff_len = seg_end - (i + 10);
          gboolean big;
          gsize ifd;
          guint16 count;
          guint n;

          if (tiff_len < 2)
            return 1;
          if (memcmp (tiff, "II", 2) == 0)
            big = FALSE;
          else if (memcmp (tiff, "MM", 2) == 0)
            big = TRUE;
          else
            return 1;
          if (tiff_len < 8)
            return 1;
          ifd = read_u32 (tiff + 4, big);
          if (ifd + 2 > tiff_len)
            return 1;
          count = read_u16 (tiff + ifd, big);
          for (n = 0; n < count; n++)
            {
              gsize e = ifd + 2 + 12 * (gsize) n;
              guint16 tag, type;

              if (e + 12 > tiff_len)
                break;
              tag = read_u16 (tiff + e, big);
              type = read_u16 (tiff + e + 2, big);
              if (tag == 0x0112 && type == 3)
                {
                  guint16 value = read_u16 (tiff + e + 8, big);

                  return value >= 1 && value <= 8 ? value : 1;
                }
            }
          return 1;
        }
      i += 2 + (gsize) seg_len;
    }
  return 1;
}

/* Decode any format GdkPixbuf reads, rotate it upright, shrink it to MAX dimension and
 * re-encode it as JPEG, lowering the quality or size until it fits the post limit. */
static GBytes *
reencode (const guint8 *data, gsize len, GError **error)
{
  GdkPixbufLoader *loader = gdk_pixbuf_loader_new ();
  GdkPixbuf *pix = NULL, *rotated;
  GBytes *result = NULL;
  GError *local = NULL;
  gint w, h;
  gdouble scale;
  gint step;

  if (!gdk_pixbuf_loader_write (loader, data, len, &local) || !gdk_pixbuf_loader_close (loader, &local))
    {
      const gchar *hint = "";

      if (local != NULL && g_error_matches (local, GDK_PIXBUF_ERROR, GDK_PIXBUF_ERROR_UNKNOWN_TYPE))
        hint = " (GdkPixbuf has no loader for this format; for WebP install webp-pixbuf-loader, "
               "for HEIC/AVIF libheif's gdk-pixbuf loader, or convert it to JPEG or PNG)";
      g_set_error (error, AM_ERROR, AM_ERROR_MEDIA, "image could not be decoded: %s%s",
                   local != NULL ? local->message : "unknown error", hint);
      g_clear_error (&local);
      g_object_unref (loader);
      return NULL;
    }
  pix = gdk_pixbuf_loader_get_pixbuf (loader);
  if (pix == NULL)
    {
      g_set_error_literal (error, AM_ERROR, AM_ERROR_MEDIA, "image could not be decoded");
      g_object_unref (loader);
      return NULL;
    }
  g_object_ref (pix);
  g_object_unref (loader);

  rotated = gdk_pixbuf_apply_embedded_orientation (pix);
  if (rotated != NULL)
    {
      g_object_unref (pix);
      pix = rotated;
    }
  w = gdk_pixbuf_get_width (pix);
  h = gdk_pixbuf_get_height (pix);
  scale = MIN (1.0, (gdouble) AM_MEDIA_MAX_POST_DIMENSION / MAX (w, h));

  for (step = 0; step < QUALITY_STEPS && result == NULL; step++)
    {
      static const gchar *quality_keys[] = { "quality", NULL };
      gchar *quality_value = NULL;
      GdkPixbuf *p;
      gchar *buf = NULL;
      gsize buf_len = 0;
      GError *save_error = NULL;
      gboolean ok;
      gint quality = 90 - 10 * step;

      p = scale == 1.0 ? g_object_ref (pix)
                       : gdk_pixbuf_scale_simple (pix, MAX (1, (gint) (w * scale + 0.5)),
                                                  MAX (1, (gint) (h * scale + 0.5)), GDK_INTERP_BILINEAR);
      if (p == NULL)
        break;
      if (gdk_pixbuf_get_has_alpha (p))
        {
          GdkPixbuf *flat = gdk_pixbuf_composite_color_simple (p, gdk_pixbuf_get_width (p),
                                                               gdk_pixbuf_get_height (p), GDK_INTERP_NEAREST, 255, 1,
                                                               0xFFFFFF, 0xFFFFFF);
          g_object_unref (p);
          p = flat;
        }
      quality_value = g_strdup_printf ("%d", quality);
      {
        const gchar *quality_values[] = { quality_value, NULL };

        ok = gdk_pixbuf_save_to_bufferv (p, &buf, &buf_len, "jpeg", (gchar **) quality_keys,
                                         (gchar **) quality_values, &save_error);
      }
      g_free (quality_value);
      g_clear_error (&save_error);
      g_object_unref (p);
      if (ok && buf_len <= POST_IMAGE_BYTES)
        {
          result = g_bytes_new_take (buf, buf_len);
          break;
        }
      g_free (buf);
      scale *= 0.8;
    }
  g_object_unref (pix);
  if (result == NULL && *error == NULL)
    g_set_error_literal (error, AM_ERROR, AM_ERROR_MEDIA, "could not make the image small enough to post");
  return result;
}

GBytes *
am_media_prepare_post_image (const guint8 *data, gsize len, gchar **mime, gint *width, gint *height, GError **error)
{
  GBytes *out = NULL;
  gint w = 0, h = 0;
  gboolean has_dims;

  if (len >= 3 && memcmp (data, JPEG_SIG, 3) == 0 && am_media_exif_orientation (data, len) != 1)
    {
      /* Stripping EXIF would drop the rotation, so rotate the pixels instead. */
      out = reencode (data, len, error);
      *mime = g_strdup ("image/jpeg");
    }
  else if (len >= 3 && memcmp (data, JPEG_SIG, 3) == 0)
    {
      out = am_media_strip_jpeg (data, len, error);
      *mime = g_strdup ("image/jpeg");
    }
  else if (len >= PNG_SIG_LEN && memcmp (data, PNG_SIG, PNG_SIG_LEN) == 0)
    {
      out = am_media_strip_png (data, len, error);
      *mime = g_strdup ("image/png");
    }
  else
    {
      out = reencode (data, len, error);
      *mime = g_strdup ("image/jpeg");
    }
  if (out == NULL)
    {
      g_free (*mime);
      *mime = NULL;
      return NULL;
    }

  /* Too big in bytes or pixels: re-encode the result. */
  {
    gsize out_len;
    const guint8 *out_data = g_bytes_get_data (out, &out_len);

    has_dims = am_media_dimensions (out_data, out_len, &w, &h);
    if (out_len > POST_IMAGE_BYTES || (has_dims && MAX (w, h) > 2 * AM_MEDIA_MAX_POST_DIMENSION))
      {
        GBytes *again = reencode (out_data, out_len, error);

        g_bytes_unref (out);
        g_free (*mime);
        *mime = g_strdup ("image/jpeg");
        if (again == NULL)
          {
            g_free (*mime);
            *mime = NULL;
            return NULL;
          }
        out = again;
        out_data = g_bytes_get_data (out, &out_len);
        has_dims = am_media_dimensions (out_data, out_len, &w, &h);
      }
  }
  if (width != NULL)
    *width = has_dims ? w : 0;
  if (height != NULL)
    *height = has_dims ? h : 0;
  return out;
}
