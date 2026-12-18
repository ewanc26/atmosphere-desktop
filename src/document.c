/* Publishing a standard.site document. See document.h. */
#include "document.h"

#include <string.h>

#include "post.h"

#define NSID_CREATE_RECORD "com.atproto.repo.createRecord"

static gboolean
is_blank (const gchar *text)
{
  return text == NULL || *text == '\0' || strspn (text, " \t\r\n") == strlen (text);
}

GVariant *
am_document_record_new (const gchar *title, const gchar *site, const gchar *path, const gchar *published_at,
                        GError **error)
{
  GVariantBuilder b;
  g_autofree gchar *now = NULL;

  if (is_blank (title))
    {
      g_set_error_literal (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "a document needs a title");
      return NULL;
    }
  if (is_blank (site) || (!g_str_has_prefix (site, "https://") && !g_str_has_prefix (site, "at://")))
    {
      g_set_error_literal (error, AM_ERROR, AM_ERROR_INVALID_INPUT,
                           "the site must be an https:// address or an at:// publication");
      return NULL;
    }
  if (published_at == NULL)
    now = am_post_now ();

  g_variant_builder_init (&b, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&b, "{sv}", "$type", g_variant_new_string (AM_DOCUMENT_COLLECTION));
  g_variant_builder_add (&b, "{sv}", "title", g_variant_new_string (title));
  g_variant_builder_add (&b, "{sv}", "site", g_variant_new_string (site));
  g_variant_builder_add (&b, "{sv}", "publishedAt",
                         g_variant_new_string (published_at != NULL ? published_at : now));
  if (!is_blank (path))
    {
      g_autofree gchar *rooted = path[0] == '/' ? g_strdup (path) : g_strconcat ("/", path, NULL);

      g_variant_builder_add (&b, "{sv}", "path", g_variant_new_string (rooted));
    }
  return g_variant_ref_sink (g_variant_builder_end (&b));
}

gchar *
am_document_publish (AmSession *session, const gchar *title, const gchar *site, const gchar *path, GError **error)
{
  g_autoptr (GVariant) record = NULL;
  GVariantBuilder body;
  GVariant *out_value;
  GVariant *result;
  const gchar *uri = NULL;
  gchar *copy = NULL;

  record = am_document_record_new (title, site, path, NULL, error);
  if (record == NULL)
    return NULL;

  g_variant_builder_init (&body, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&body, "{sv}", "repo", g_variant_new_string (am_session_did (session)));
  g_variant_builder_add (&body, "{sv}", "collection", g_variant_new_string (AM_DOCUMENT_COLLECTION));
  g_variant_builder_add (&body, "{sv}", "record", g_variant_ref (record));
  out_value = g_variant_ref_sink (g_variant_builder_end (&body));

  result = am_session_call (session, NSID_CREATE_RECORD, NULL, out_value, NULL, error);
  g_variant_unref (out_value);
  if (result == NULL)
    return NULL;
  if (!g_variant_lookup (result, "uri", "&s", &uri))
    {
      g_set_error_literal (error, AM_ERROR, AM_ERROR_POST, "createRecord returned no URI");
      g_variant_unref (result);
      return NULL;
    }
  copy = g_strdup (uri);
  g_variant_unref (result);
  return copy;
}

/* The heading text of a line, or NULL when it is not an ATX heading (# to ######). */
static gchar *
heading_text (const gchar *line)
{
  const gchar *p = line;
  gint indent = 0;
  gint hashes = 0;
  gchar *text;
  gsize len;

  while (*p == ' ' && indent < 3)
    {
      p++;
      indent++;
    }
  while (p[hashes] == '#')
    hashes++;
  if (hashes < 1 || hashes > 6)
    return NULL;
  if (p[hashes] != '\0' && p[hashes] != ' ' && p[hashes] != '\t' && p[hashes] != '\r')
    return NULL;

  text = g_strstrip (g_strdup (p + hashes));
  /* A closing run of hashes, as in "# Title #", is not part of the title. */
  len = strlen (text);
  while (len > 0 && text[len - 1] == '#')
    len--;
  if (len < strlen (text) && (len == 0 || text[len - 1] == ' ' || text[len - 1] == '\t'))
    text[len] = '\0';
  g_strstrip (text);
  if (*text == '\0')
    {
      g_free (text);
      return NULL;
    }
  return text;
}

static gboolean
is_fence (const gchar *line)
{
  const gchar *p = line;

  while (*p == ' ')
    p++;
  return g_str_has_prefix (p, "```") || g_str_has_prefix (p, "~~~");
}

static gchar *
title_from_file_name (const gchar *file_name)
{
  g_autofree gchar *base = NULL;
  gchar *dot;
  gchar *title;

  if (file_name == NULL)
    return NULL;
  base = g_path_get_basename (file_name);
  dot = strrchr (base, '.');
  if (dot != NULL && dot != base)
    *dot = '\0';
  title = g_strstrip (g_strdup (base));
  if (*title == '\0')
    {
      g_free (title);
      return NULL;
    }
  return title;
}

gchar *
am_document_title_for_file (const gchar *text, const gchar *file_name, GError **error)
{
  g_auto (GStrv) lines = NULL;
  gchar *title = NULL;
  gboolean in_fence = FALSE;

  if (text != NULL && g_utf8_validate (text, -1, NULL))
    {
      lines = g_strsplit (text, "\n", -1);
      for (gchar **line = lines; *line != NULL && title == NULL; line++)
        {
          if (is_fence (*line))
            {
              in_fence = !in_fence;
              continue;
            }
          if (!in_fence)
            title = heading_text (*line);
        }
    }
  if (title == NULL)
    title = title_from_file_name (file_name);
  if (title == NULL)
    g_set_error_literal (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "a document needs a title: the file has no heading and no name");
  return title;
}
