#include "composer.h"

#include <string.h>

#include <glib/gi18n.h>
#include <glib/gstdio.h>

#ifdef AM_HAVE_GTK4
#include <gtk/gtk.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#endif

/* Python's TEXT_FILE_LIMIT and THUMBNAIL size, and the suffixes Python's IMAGE_SUFFIXES lists. */
#define TEXT_FILE_MAX_BYTES 16384
#define FILE_SCHEME "file://"
#define TEXT_SEPARATOR "\n\n"

static const gchar *const IMAGE_SUFFIXES[] = {
  ".png", ".jpg", ".jpeg", ".webp", ".gif", ".bmp", ".avif", ".heic", NULL
};

/* Python's str.strip(): Unicode whitespace is removed from both ends. */
static gchar *
strip_text (const gchar *text)
{
  const gchar *start = text;
  const gchar *end = text + strlen (text);

  while (*start != '\0' && g_unichar_isspace (g_utf8_get_char (start)))
    start = g_utf8_next_char (start);
  while (end > start)
    {
      const gchar *prev = g_utf8_find_prev_char (start, end);

      if (!g_unichar_isspace (g_utf8_get_char (prev)))
        break;
      end = prev;
    }
  return g_strndup (start, end - start);
}

/* Python's Path.suffix.lower() in IMAGE_SUFFIXES. A leading dot alone is not a suffix. */
static gboolean
is_image_path (const gchar *path)
{
  gchar *base = g_path_get_basename (path);
  const gchar *dot = strrchr (base, '.');
  gboolean image = FALSE;

  if (dot != NULL && dot != base && dot[1] != '\0')
    {
      gchar *suffix = g_ascii_strdown (dot, -1);
      guint i;

      for (i = 0; IMAGE_SUFFIXES[i] != NULL; i++)
        if (g_strcmp0 (suffix, IMAGE_SUFFIXES[i]) == 0)
          image = TRUE;
      g_free (suffix);
    }
  g_free (base);
  return image;
}

/* Python's read_text(errors="replace").strip(): universal newlines, invalid UTF-8 replaced. */
static gboolean
read_text_file (const gchar *path, gchar **text, GError **error)
{
  gchar *raw = NULL;
  gsize len = 0;
  gchar *valid;
  GString *lines;
  const gchar *p;

  if (!g_file_get_contents (path, &raw, &len, error))
    return FALSE;
  valid = g_utf8_make_valid (raw, (gssize) len);
  g_free (raw);

  lines = g_string_new (NULL);
  for (p = valid; *p != '\0'; p++)
    {
      if (*p == '\r')
        {
          g_string_append_c (lines, '\n');
          if (p[1] == '\n')
            p++;
        }
      else
        g_string_append_c (lines, *p);
    }
  g_free (valid);

  *text = strip_text (lines->str);
  g_string_free (lines, TRUE);
  return TRUE;
}

gboolean
am_composer_split_files (const gchar * const *paths, gchar **text, GPtrArray **files, GError **error)
{
  GPtrArray *texts = g_ptr_array_new_with_free_func (g_free);
  GPtrArray *images = g_ptr_array_new_with_free_func (g_free);
  GString *joined = g_string_new (NULL);
  gsize i;

  for (i = 0; paths != NULL && paths[i] != NULL; i++)
    {
      const gchar *path = g_str_has_prefix (paths[i], FILE_SCHEME) ? paths[i] + strlen (FILE_SCHEME) : paths[i];
      GStatBuf st;

      if (is_image_path (path))
        {
          g_ptr_array_add (images, g_strdup (path));
          continue;
        }
      if (g_file_test (path, G_FILE_TEST_IS_REGULAR) && g_stat (path, &st) == 0
          && st.st_size <= TEXT_FILE_MAX_BYTES)
        {
          gchar *content = NULL;

          if (!read_text_file (path, &content, error))
            {
              g_string_free (joined, TRUE);
              g_ptr_array_unref (texts);
              g_ptr_array_unref (images);
              return FALSE;
            }
          g_ptr_array_add (texts, content);
        }
    }

  for (i = 0; i < texts->len; i++)
    {
      const gchar *content = texts->pdata[i];

      if (content[0] == '\0')
        continue;
      if (joined->len > 0)
        g_string_append (joined, TEXT_SEPARATOR);
      g_string_append (joined, content);
    }

  if (text != NULL)
    *text = g_string_free (joined, FALSE);
  else
    g_string_free (joined, TRUE);
  if (files != NULL)
    *files = images;
  else
    g_ptr_array_unref (images);
  g_ptr_array_unref (texts);
  return TRUE;
}

gchar *
am_composer_join_text (const gchar *typed, const gchar *file_text)
{
  GString *s = g_string_new (NULL);

  if (typed != NULL && typed[0] != '\0')
    g_string_append (s, typed);
  if (file_text != NULL && file_text[0] != '\0')
    {
      if (s->len > 0)
        g_string_append (s, TEXT_SEPARATOR);
      g_string_append (s, file_text);
    }
  return g_string_free (s, FALSE);
}

gint
am_composer_remaining (const gchar *text)
{
  gsize n = text != NULL ? am_post_grapheme_count (text) : 0;

  return (gint) AM_POST_MAX_GRAPHEMES - (gint) n;
}

gboolean
am_composer_can_post (const gchar *text, guint n_images)
{
  gsize n = text != NULL ? am_post_grapheme_count (text) : 0;

  return (n > 0 && n <= AM_POST_MAX_GRAPHEMES) || (n == 0 && n_images > 0);
}

guint
am_composer_visible_images (guint n_images)
{
  return MIN (n_images, AM_POST_MAX_IMAGES);
}

#ifdef AM_HAVE_GTK4

#define COMPOSER_APP_ID "uk.ewancroft.AtmosphereDesktop.Composer"
#define THUMBNAIL_PX 256
#define THUMBNAIL_BOX_PX 64
#define CLOSE_DELAY_SECONDS 2

typedef struct
{
  AmComposerPublishFunc publish;
  gpointer publish_data;
  AmComposerWebUrlFunc web_url;
  gpointer web_url_data;
  gchar *text;
  GPtrArray *images;        /* gchar *: the image paths, all of them */
  GPtrArray *alt_entries;   /* GtkEntry *: one per visible image, in the order of images */
  gboolean posting;
  gint result;
  GtkWidget *window;
  GtkWidget *view;
  GtkWidget *status;
  GtkWidget *count;
  GtkWidget *send;
} ComposerState;

/* What the worker thread gets: copies of everything it needs from the window. */
typedef struct
{
  ComposerState *state;
  AmComposerPublishFunc publish;
  gpointer publish_data;
  gchar *text;
  GPtrArray *paths;         /* gchar * */
  GPtrArray *alts;          /* gchar * */
} PostJob;

/* What the main loop gets back from the worker. */
typedef struct
{
  ComposerState *state;
  gchar *uri;
  gchar *message;
} PostResult;

static void
post_job_free (PostJob *job)
{
  g_free (job->text);
  g_ptr_array_unref (job->paths);
  g_ptr_array_unref (job->alts);
  g_free (job);
}

static gchar *
body_text (ComposerState *state)
{
  GtkTextBuffer *buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (state->view));
  GtkTextIter start, end;

  gtk_text_buffer_get_bounds (buffer, &start, &end);
  return gtk_text_buffer_get_text (buffer, &start, &end, FALSE);
}

/* Python's update(): the count and whether Post is enabled. Post stays off while a post is in flight. */
static void
update_window (ComposerState *state)
{
  gchar *text = body_text (state);
  gchar *count = g_strdup_printf ("%d", am_composer_remaining (text));

  gtk_label_set_text (GTK_LABEL (state->count), count);
  gtk_widget_set_sensitive (state->send,
                            !state->posting && am_composer_can_post (text, state->alt_entries->len));
  g_free (count);
  g_free (text);
}

static void
on_text_changed (GtkTextBuffer *buffer, gpointer data)
{
  (void) buffer;
  update_window (data);
}

static gboolean
close_window (gpointer window)
{
  gtk_window_close (GTK_WINDOW (window));
  g_object_unref (window);
  return G_SOURCE_REMOVE;
}

static gboolean
post_done (gpointer data)
{
  PostResult *result = data;
  ComposerState *state = result->state;

  state->posting = FALSE;
  if (result->message != NULL)
    {
      gchar *shown = g_strdup_printf (_("Not posted: %s"), result->message);

      gtk_label_set_text (GTK_LABEL (state->status), shown);
      gtk_widget_set_sensitive (state->send, TRUE);
      g_free (shown);
    }
  else
    {
      gchar *shown = state->web_url != NULL ? state->web_url (result->uri, state->web_url_data) : NULL;
      gchar *line;

      if (shown == NULL)
        shown = g_strdup (result->uri);
      line = g_strdup_printf (_("Posted: %s"), shown);
      gtk_label_set_text (GTK_LABEL (state->status), line);
      state->result = 0;
      g_timeout_add_seconds (CLOSE_DELAY_SECONDS, close_window, g_object_ref (state->window));
      g_free (line);
      g_free (shown);
    }
  g_free (result->uri);
  g_free (result->message);
  g_free (result);
  return G_SOURCE_REMOVE;
}

/* Reads the images, calls publish and reports the result to the main loop. Nothing is posted
 * unless the user clicked Post. */
static gpointer
post_worker (gpointer data)
{
  PostJob *job = data;
  PostResult *result = g_new0 (PostResult, 1);
  GPtrArray *images = g_ptr_array_new_with_free_func ((GDestroyNotify) am_post_image_free);
  GError *error = NULL;
  guint i;

  result->state = job->state;
  for (i = 0; i < job->paths->len && error == NULL; i++)
    {
      gchar *contents = NULL;
      gsize len = 0;

      if (g_file_get_contents (job->paths->pdata[i], &contents, &len, &error))
        {
          AmPostImage *image = g_new0 (AmPostImage, 1);

          image->data = g_bytes_new_take (contents, len);
          image->alt = g_strdup (job->alts->pdata[i]);
          g_ptr_array_add (images, image);
        }
    }
  if (error == NULL)
    {
      result->uri = job->publish (job->text, images, job->publish_data, &error);
      if (result->uri == NULL && error == NULL)
        g_set_error_literal (&error, AM_ERROR, AM_ERROR_FAILED, "no at:// URI was returned");
    }
  if (error != NULL)
    {
      result->message = g_strdup (error->message);
      g_clear_error (&error);
    }
  g_ptr_array_unref (images);
  post_job_free (job);
  g_idle_add (post_done, result);
  return NULL;
}

static void
on_post_clicked (GtkButton *button, gpointer data)
{
  ComposerState *state = data;
  PostJob *job = g_new0 (PostJob, 1);
  GThread *thread;
  guint i;

  (void) button;
  state->posting = TRUE;
  gtk_widget_set_sensitive (state->send, FALSE);
  gtk_label_set_text (GTK_LABEL (state->status), _("Posting\xe2\x80\xa6"));

  job->state = state;
  job->publish = state->publish;
  job->publish_data = state->publish_data;
  job->text = body_text (state);
  job->paths = g_ptr_array_new_with_free_func (g_free);
  job->alts = g_ptr_array_new_with_free_func (g_free);
  for (i = 0; i < state->alt_entries->len; i++)
    {
      g_ptr_array_add (job->paths, g_strdup (state->images->pdata[i]));
      g_ptr_array_add (job->alts,
                       g_strdup (gtk_editable_get_text (GTK_EDITABLE (state->alt_entries->pdata[i]))));
    }

  thread = g_thread_new ("composer-post", post_worker, job);
  g_thread_unref (thread);
}

/* A preview that honours the EXIF rotation, as the upload does. */
static GtkWidget *
thumbnail (const gchar *path)
{
  GError *error = NULL;
  GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file_at_scale (path, THUMBNAIL_PX, THUMBNAIL_PX, TRUE, &error);
  GdkPixbuf *oriented;
  GdkTexture *texture;
  GtkWidget *picture;

  if (pixbuf == NULL)
    {
      g_clear_error (&error);
      return gtk_picture_new_for_filename (path);
    }
  oriented = gdk_pixbuf_apply_embedded_orientation (pixbuf);
  if (oriented != NULL)
    {
      g_object_unref (pixbuf);
      pixbuf = oriented;
    }
  /* gdk_texture_new_for_pixbuf is deprecated since GTK 4.20: copy the pixels into a memory texture. */
  {
    GdkMemoryFormat format = gdk_pixbuf_get_has_alpha (pixbuf) ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8;
    gsize stride = (gsize) gdk_pixbuf_get_rowstride (pixbuf);
    GBytes *bytes = g_bytes_new (gdk_pixbuf_get_pixels (pixbuf), stride * (gsize) gdk_pixbuf_get_height (pixbuf));

    texture = gdk_memory_texture_new (gdk_pixbuf_get_width (pixbuf), gdk_pixbuf_get_height (pixbuf), format,
                                      bytes, stride);
    g_bytes_unref (bytes);
  }
  picture = gtk_picture_new_for_paintable (GDK_PAINTABLE (texture));
  g_object_unref (texture);
  g_object_unref (pixbuf);
  return picture;
}

static void
on_activate (GtkApplication *app, gpointer data)
{
  ComposerState *state = data;
  GtkWidget *window = gtk_application_window_new (app);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  GtkWidget *frame = gtk_scrolled_window_new ();
  GtkWidget *bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GtkWidget *count = gtk_label_new (NULL);
  GtkWidget *cancel = gtk_button_new_with_label (_("Cancel"));
  GtkWidget *send = gtk_button_new_with_label (_("Post"));
  GtkWidget *status = gtk_label_new (NULL);
  GtkTextBuffer *buffer;
  guint i, visible;

  gtk_window_set_title (GTK_WINDOW (window), _("New post"));
  gtk_window_set_default_size (GTK_WINDOW (window), 480, 360);
  gtk_widget_set_margin_top (box, 12);
  gtk_widget_set_margin_bottom (box, 12);
  gtk_widget_set_margin_start (box, 12);
  gtk_widget_set_margin_end (box, 12);
  gtk_window_set_child (GTK_WINDOW (window), box);

  state->window = window;
  state->view = gtk_text_view_new ();
  gtk_text_view_set_wrap_mode (GTK_TEXT_VIEW (state->view), GTK_WRAP_WORD_CHAR);
  gtk_widget_set_vexpand (state->view, TRUE);
  gtk_text_view_set_accepts_tab (GTK_TEXT_VIEW (state->view), FALSE);
  buffer = gtk_text_view_get_buffer (GTK_TEXT_VIEW (state->view));
  gtk_text_buffer_set_text (buffer, state->text, -1);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (frame), state->view);
  gtk_scrolled_window_set_min_content_height (GTK_SCROLLED_WINDOW (frame), 120);
  gtk_box_append (GTK_BOX (box), frame);

  visible = am_composer_visible_images (state->images->len);
  state->alt_entries = g_ptr_array_new ();
  for (i = 0; i < visible; i++)
    {
      const gchar *path = state->images->pdata[i];
      gchar *base = g_path_get_basename (path);
      gchar *placeholder = g_strdup_printf (_("Describe %s (alt text)"), base);
      GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
      GtkWidget *picture = thumbnail (path);
      GtkWidget *entry = gtk_entry_new ();

      gtk_widget_set_size_request (picture, THUMBNAIL_BOX_PX, THUMBNAIL_BOX_PX);
#if GTK_CHECK_VERSION (4, 8, 0)
      gtk_picture_set_content_fit (GTK_PICTURE (picture), GTK_CONTENT_FIT_COVER);
#endif
      gtk_entry_set_placeholder_text (GTK_ENTRY (entry), placeholder);
      gtk_widget_set_hexpand (entry, TRUE);
      gtk_widget_set_valign (entry, GTK_ALIGN_CENTER);
      gtk_box_append (GTK_BOX (row), picture);
      gtk_box_append (GTK_BOX (row), entry);
      gtk_box_append (GTK_BOX (box), row);
      g_ptr_array_add (state->alt_entries, entry);
      g_free (placeholder);
      g_free (base);
    }
  if (state->images->len > visible)
    {
      gchar *note = g_strdup_printf (ngettext ("Only the first %u image can be posted.",
                                               "Only the first %u images can be posted.", visible),
                                     visible);
      GtkWidget *label = gtk_label_new (note);

      gtk_label_set_xalign (GTK_LABEL (label), 0.0);
      gtk_box_append (GTK_BOX (box), label);
      g_free (note);
    }

  state->status = status;
  state->count = count;
  state->send = send;
  gtk_label_set_xalign (GTK_LABEL (status), 0.0);
  gtk_label_set_wrap (GTK_LABEL (status), TRUE);
  gtk_widget_set_hexpand (count, TRUE);
  gtk_label_set_xalign (GTK_LABEL (count), 0.0);
  gtk_widget_add_css_class (send, "suggested-action");
  gtk_box_append (GTK_BOX (bar), count);
  gtk_box_append (GTK_BOX (bar), cancel);
  gtk_box_append (GTK_BOX (bar), send);
  gtk_box_append (GTK_BOX (box), status);
  gtk_box_append (GTK_BOX (box), bar);

  g_signal_connect (buffer, "changed", G_CALLBACK (on_text_changed), state);
  g_signal_connect_swapped (cancel, "clicked", G_CALLBACK (gtk_window_close), window);
  g_signal_connect (send, "clicked", G_CALLBACK (on_post_clicked), state);
  update_window (state);
  gtk_window_present (GTK_WINDOW (window));
}

gint
am_composer_run (AmComposerPublishFunc publish, gpointer publish_data, const gchar * const *paths,
                 const gchar *text, AmComposerWebUrlFunc web_url, gpointer web_url_data, GError **error)
{
  ComposerState state = { 0 };
  GPtrArray *files = NULL;
  gchar *file_text = NULL;
  GtkApplication *app;

  if (!am_composer_split_files (paths, &file_text, &files, error))
    return 1;

  state.publish = publish;
  state.publish_data = publish_data;
  state.web_url = web_url;
  state.web_url_data = web_url_data;
  state.text = am_composer_join_text (text, file_text);
  state.images = files;
  state.result = 1;
  g_free (file_text);

  app = gtk_application_new (COMPOSER_APP_ID, G_APPLICATION_DEFAULT_FLAGS);
  g_signal_connect (app, "activate", G_CALLBACK (on_activate), &state);
  g_application_run (G_APPLICATION (app), 0, NULL);
  g_object_unref (app);

  g_free (state.text);
  g_ptr_array_unref (state.images);
  if (state.alt_entries != NULL)
    g_ptr_array_unref (state.alt_entries);
  return state.result;
}

#else /* !AM_HAVE_GTK4 */

gint
am_composer_run (AmComposerPublishFunc publish, gpointer publish_data, const gchar * const *paths,
                 const gchar *text, AmComposerWebUrlFunc web_url, gpointer web_url_data, GError **error)
{
  (void) publish; (void) publish_data; (void) paths; (void) text; (void) web_url; (void) web_url_data;
  g_set_error_literal (error, AM_ERROR, AM_ERROR_UNAVAILABLE,
                       _("the post window needs GTK 4, which this build does not include"));
  return 1;
}

#endif /* AM_HAVE_GTK4 */
