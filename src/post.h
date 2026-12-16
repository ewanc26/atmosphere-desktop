/* Replaces atmosphere_desktop/post.py: post text, facets, the 300-grapheme check
 * and publishing an app.bsky.feed.post. Grapheme counting comes from libwolfram. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_POST_MAX_GRAPHEMES 300
#define AM_POST_MAX_BYTES 3000
#define AM_POST_MAX_IMAGES 4
#define AM_POST_MAX_ALT 2000

/* Number of user-perceived characters in text (grapheme_count). */
gsize am_post_grapheme_count (const gchar *text);

/* Rich-text facets for links, mentions and tags as a GPtrArray of a{sv} (facets).
 * resolve_handle maps a handle to a DID. Signature inferred from use. */
GPtrArray *am_post_facets (const gchar *text, gpointer resolve_handle, gpointer user_data, GError **error);

/* Default language codes from the locale (default_langs). Returns a NULL-terminated new array. */
gchar **am_post_default_langs (void);

/* Current time as an RFC 3339 string (now). Returns a new string. */
gchar *am_post_now (void);

/* Fail with AM_ERROR_POST if text or images break a limit (validate). */
gboolean am_post_validate (const gchar *text, GPtrArray *images, GError **error);

/* Post text with optional (bytes, alt) images and return the at:// URI (publish).
 * Signature inferred from use; confirm in the port. */
gchar *am_post_publish (gpointer session, const gchar *text, GPtrArray *images, gchar **langs,
                        GVariant *reply_to, GError **error);

G_END_DECLS
