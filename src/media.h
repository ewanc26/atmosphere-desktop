/* Replaces atmosphere_desktop/media.py: image metadata stripping, dimensions,
 * EXIF orientation and re-encoding for posts. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_MEDIA_MAX_POST_IMAGE_BYTES 1000000   /* app.bsky.embed.images#image maxSize */
#define AM_MEDIA_MAX_POST_DIMENSION 2000

/* Remove metadata from JPEG data (strip_jpeg). Returns new bytes. */
GBytes *am_media_strip_jpeg (const guint8 *data, gsize len, GError **error);

/* Remove text and time chunks from PNG data (strip_png). Returns new bytes. */
GBytes *am_media_strip_png (const guint8 *data, gsize len, GError **error);

/* Width and height of PNG, JPEG, GIF, WebP or BMP data (dimensions). FALSE if unknown. */
gboolean am_media_dimensions (const guint8 *data, gsize len, gint *width, gint *height);

/* EXIF orientation 1 to 8, or 1 if none (exif_orientation). */
gint am_media_exif_orientation (const guint8 *data, gsize len);

/* Prepare an image for a post: bytes, MIME type and dimensions (prepare_post_image).
 * Returns new bytes and a new mime string. */
GBytes *am_media_prepare_post_image (const guint8 *data, gsize len, gchar **mime, gint *width, gint *height,
                                     GError **error);

G_END_DECLS
