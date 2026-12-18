/* Replaces the Python composer module: the post window. This header has no
 * GTK include; the GTK 4 types stay in composer.c so that the module can be
 * built on systems without GTK (am_composer_run then reports that the window
 * is unavailable). */
#pragma once

#include <glib.h>
#include "am-error.h"
#include "post.h"
#include "queue.h"

G_BEGIN_DECLS

/* Publish callback for the window: post text with its images and return the new at:// URI, or NULL with
 * error set. images is a GPtrArray of AmPostImage * that the callback borrows and must not free. */
typedef gchar *(*AmComposerPublishFunc) (const gchar *text, GPtrArray *images, gpointer user_data, GError **error);

/* Turns an at:// URI into the web address shown after posting. Returns a new string. */
typedef gchar *(*AmComposerWebUrlFunc) (const gchar *uri, gpointer user_data);

/* Split paths into the text of the text files and the image paths (split_files). Image paths keep their
 * file:// prefix removed; files is a GPtrArray of gchar * (free with g_ptr_array_unref). Text is new. */
gboolean am_composer_split_files (const gchar * const *paths, gchar **text, GPtrArray **files, GError **error);

/* The typed text and the text from files, joined by a blank line; empty parts are left out. Returns a new string. */
gchar *am_composer_join_text (const gchar *typed, const gchar *file_text);

/* Graphemes left before the limit, shown in the window. Negative once the text is too long. */
gint am_composer_remaining (const gchar *text);

/* Whether Post is enabled: text of 1 to 300 graphemes, or no text with at least one image. */
gboolean am_composer_can_post (const gchar *text, guint n_images);

/* Images shown in the window: the first four (AM_POST_MAX_IMAGES). */
guint am_composer_visible_images (guint n_images);

/* Sends the offline queue now (the same flush as queue flush). Called only when the user clicks the button. */
typedef gboolean (*AmComposerFlushFunc) (gpointer user_data, AmQueueFlushResult *result, GError **error);

/* What the window needs beyond posting. With state_dir NULL, or options NULL, there is no autosave, no
 * restore and no queue controls. */
typedef struct
{
  const gchar *state_dir;      /* the state directory holding drafts/ and queue/ */
  AmComposerFlushFunc flush;   /* NULL hides the flush button */
  gpointer flush_data;
} AmComposerOptions;

/* Run the post window (run). Returns the exit code: 0 once posted, 1 otherwise. Without GTK 4 in the build
 * it returns 1 with AM_ERROR_UNAVAILABLE. */
gint am_composer_run (AmComposerPublishFunc publish, gpointer publish_data, const gchar * const *paths,
                      const gchar *text, AmComposerWebUrlFunc web_url, gpointer web_url_data,
                      const AmComposerOptions *options, GError **error);

G_END_DECLS
