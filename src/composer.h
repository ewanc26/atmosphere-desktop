/* Replaces atmosphere_desktop/composer.py: the post window. This header has no
 * GTK include; the GTK 4 types stay in composer.c so that the module can be
 * built on systems without GTK. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

/* Publish callback for run: post text with the image files (the publish argument of run). */
typedef gboolean (*AmComposerPublishFunc) (const gchar *text, GPtrArray *files, gpointer user_data, GError **error);

/* Split paths into the text and the image files (split_files). */
gboolean am_composer_split_files (const gchar * const *paths, gchar **text, GPtrArray **files, GError **error);

/* Run the post window (run). Returns the exit code. */
gint am_composer_run (AmComposerPublishFunc publish, gpointer user_data, const gchar * const *paths,
                      const gchar *text, const gchar *web_url, GError **error);

G_END_DECLS
