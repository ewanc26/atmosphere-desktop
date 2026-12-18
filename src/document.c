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
