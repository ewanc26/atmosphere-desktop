/* Replaces the Python post module: post text, facets, the 300-grapheme check
 * and publishing an app.bsky.feed.post. Grapheme counting comes from libwolfram. */
#pragma once

#include <glib.h>
#include "am-error.h"
#include "atproto.h"
#include "session.h"

G_BEGIN_DECLS

#define AM_POST_MAX_GRAPHEMES 300
#define AM_POST_MAX_BYTES 3000
#define AM_POST_MAX_IMAGES 4
#define AM_POST_MAX_ALT 2000

/* An image to post: its bytes (as read from disk; prepared by media.h at publish) and alt text. */
typedef struct
{
  GBytes *data;
  gchar *alt;
} AmPostImage;

void am_post_image_free (AmPostImage *image);

/* Resolves a handle to a DID. Returns a new string, or NULL with error set. Any error of the
 * ProfileError family leaves the mention as plain text, as Python does. */
typedef gchar *(*AmPostResolveFunc) (const gchar *handle, gpointer user_data, GError **error);

/* Number of extended grapheme clusters in text (libwolfram's wf_richtext_grapheme_clusters). */
gsize am_post_grapheme_count (const gchar *text);

/* Rich-text facets for links, mentions and tags: a GPtrArray of a{sv} GVariants (sorted by
 * byte start). A mention whose handle does not resolve is left as plain text. Errors outside
 * the ProfileError family from resolve propagate. */
GPtrArray *am_post_facets (const gchar *text, AmPostResolveFunc resolve, gpointer user_data, GError **error);

/* Default language codes from the locale: a NULL-terminated new array, possibly empty. */
gchar **am_post_default_langs (void);

/* Current time as an RFC 3339 UTC string with milliseconds and a Z suffix. Returns a new string. */
gchar *am_post_now (void);

/* Fail with AM_ERROR_POST if text or images break a limit (validate). images is a GPtrArray of
 * AmPostImage * (may be NULL). */
gboolean am_post_validate (const gchar *text, GPtrArray *images, GError **error);

/* Post text with optional images and return the at:// URI (publish). client resolves
 * mentions; langs NULL means the locale's; reply_to is a{sv} (strongRefs) or NULL.
 * Images are prepared before any is uploaded, so one bad file uploads nothing. */
gchar *am_post_publish (AmSession *session, AmAtprotoClient *client, const gchar *text, GPtrArray *images,
                        gchar **langs, GVariant *reply_to, GError **error);

/* Text-only post under a fixed record key (rkey), as the offline queue sends it (queue.h): the same
 * facets, langs and limits as am_post_publish. A second create with the same rkey is refused by the
 * server, so a retry cannot post twice. */
gchar *am_post_publish_keyed (AmSession *session, AmAtprotoClient *client, const gchar *text, gchar **langs,
                              const gchar *rkey, GError **error);

G_END_DECLS
