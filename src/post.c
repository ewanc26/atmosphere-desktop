#include "post.h"

#include <locale.h>
#include <string.h>

#include <wolfram/richtext.h>

#include "media.h"

#define NSID_UPLOAD_BLOB "com.atproto.repo.uploadBlob"
#define NSID_CREATE_RECORD "com.atproto.repo.createRecord"
#define POST_COLLECTION "app.bsky.feed.post"
#define MAX_LANGS 3

/* Python's TRAILING: punctuation a URL, mention or tag does not end with. */
static const gchar TRAILING[] = ".,;:!?\"')]}";

/* Python's URL_RE, MENTION_RE and TAG_RE, with (*UCP) for Python's Unicode \\w and \\s. Byte offsets come
 * back from GRegex, so spans need no conversion. The tag class excludes U+200B-U+200D and U+FEFF as Python's does. */
#define URL_PATTERN "(*UCP)(?<![\\w/])https?://[^\\s<>\"']+"
#define MENTION_PATTERN "(*UCP)(?<![\\w@])@(([a-zA-Z0-9]([a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?\\.)+[a-zA-Z]{2,})"
#define TAG_PATTERN "(*UCP)(?<![\\w#&])[#\\x{FF03}]([^\\s#\\x{FF03}\\x{200B}-\\x{200D}\\x{FEFF}]+)"

typedef struct
{
  gsize start;   /* byte offsets */
  gsize end;
  GVariant *facet;
} Candidate;

static void
candidate_free (gpointer data)
{
  Candidate *c = data;

  if (c->facet != NULL)
    g_variant_unref (c->facet);
  g_free (c);
}

static gint
candidate_compare (gconstpointer a, gconstpointer b)
{
  const Candidate *x = *(Candidate *const *) a;
  const Candidate *y = *(Candidate *const *) b;

  return (x->start > y->start) - (x->start < y->start);
}

/* Python's str.strip(): trims Unicode whitespace from both ends. */
/* TRUE for the errors Python's ProfileError covers: its subclasses TemporaryError, NetworkError,
 * AccountInactive, XrpcError, OAuthError, AuthError and PostError included. */
static gboolean
is_profile_error (const GError *error)
{
  if (error->domain != AM_ERROR)
    return FALSE;
  switch (error->code)
    {
    case AM_ERROR_PROFILE:
    case AM_ERROR_TEMPORARY:
    case AM_ERROR_NETWORK:
    case AM_ERROR_ACCOUNT_INACTIVE:
    case AM_ERROR_XRPC:
    case AM_ERROR_OAUTH:
    case AM_ERROR_AUTH:
    case AM_ERROR_POST:
      return TRUE;
    default:
      return FALSE;
    }
}

static gchar *
strip_text (const gchar *text)
{
  const gchar *start = text, *end = text + strlen (text), *prev;

  while (*start != '\0' && g_unichar_isspace (g_utf8_get_char (start)))
    start = g_utf8_next_char (start);
  prev = end;
  while (prev > start)
    {
      const gchar *p = g_utf8_find_prev_char (start, prev);

      if (p == NULL || !g_unichar_isspace (g_utf8_get_char (p)))
        break;
      prev = p;
    }
  return g_strndup (start, (gsize) (prev - start));
}

/* Python's isdigit on the tag: every character is a digit. */
static gboolean
all_digits (const gchar *text)
{
  const gchar *p;

  for (p = text; *p != '\0'; p = g_utf8_next_char (p))
    if (!g_unichar_isdigit (g_utf8_get_char (p)))
      return FALSE;
  return TRUE;
}

static GVariant *
span_index (gsize start, gsize end)
{
  GVariantBuilder b;

  g_variant_builder_init (&b, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&b, "{sv}", "byteStart", g_variant_new_uint64 (start));
  g_variant_builder_add (&b, "{sv}", "byteEnd", g_variant_new_uint64 (end));
  return g_variant_builder_end (&b);
}

/* One facet: an index and a single feature, given as a{sv} entries. */
static GVariant *
make_facet (gsize start, gsize end, const gchar *type_name, const gchar *key, const gchar *value)
{
  GVariantBuilder feature, facet;
  GVariant *features[1];
  gchar *type_uri = g_strconcat ("app.bsky.richtext.facet#", type_name, NULL);

  g_variant_builder_init (&feature, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&feature, "{sv}", "$type", g_variant_new_string (type_uri));
  g_variant_builder_add (&feature, "{sv}", key, g_variant_new_string (value));
  features[0] = g_variant_builder_end (&feature);

  g_variant_builder_init (&facet, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&facet, "{sv}", "index", span_index (start, end));
  g_variant_builder_add (&facet, "{sv}", "features",
                         g_variant_new_array (G_VARIANT_TYPE ("a{sv}"), features, 1));
  g_free (type_uri);
  return g_variant_ref_sink (g_variant_builder_end (&facet));
}

static void
add_candidate (GPtrArray *out, gsize start, gsize end, GVariant *facet)
{
  Candidate *c = g_new0 (Candidate, 1);

  c->start = start;
  c->end = end;
  c->facet = facet;
  g_ptr_array_add (out, c);
}

/* Python's loop over URL_RE: trailing punctuation goes, but a ')' is kept while the URL has at
 * least as many '(' as ')'. Only URLs longer than "https://" count. */
static void
collect_links (const gchar *text, GPtrArray *out)
{
  GRegex *re = g_regex_new (URL_PATTERN, G_REGEX_CASELESS, 0, NULL);
  GMatchInfo *info = NULL;

  g_regex_match (re, text, 0, &info);
  while (g_match_info_matches (info))
    {
      gint start, end;

      g_match_info_fetch_pos (info, 0, &start, &end);
      while (end > start && strchr (TRAILING, text[end - 1]) != NULL)
        {
          gint opens = 0, closes = 0, i;

          if (text[end - 1] == ')')
            {
              for (i = start; i < end; i++)
                {
                  opens += text[i] == '(';
                  closes += text[i] == ')';
                }
              if (opens >= closes)
                break;
            }
          end--;
        }
      if (end - start > (gint) strlen ("https://"))
        {
          gchar *uri = g_strndup (text + start, (gsize) (end - start));

          add_candidate (out, (gsize) start, (gsize) end,
                         make_facet ((gsize) start, (gsize) end, "link", "uri", uri));
          g_free (uri);
        }
      g_match_info_next (info, NULL);
    }
  g_match_info_free (info);
  g_regex_unref (re);
}

static gboolean
collect_mentions (const gchar *text, AmPostResolveFunc resolve, gpointer user_data, GPtrArray *out,
                  GError **error)
{
  GRegex *re = g_regex_new (MENTION_PATTERN, G_REGEX_CASELESS, 0, NULL);
  GMatchInfo *info = NULL;
  gboolean ok = TRUE;

  g_regex_match (re, text, 0, &info);
  while (ok && g_match_info_matches (info))
    {
      gint start, end;
      gchar *handle = g_match_info_fetch (info, 1);
      GError *local = NULL;
      gchar *did = resolve (handle, user_data, &local);

      g_match_info_fetch_pos (info, 0, &start, &end);
      if (did != NULL)
        add_candidate (out, (gsize) start, (gsize) end,
                       make_facet ((gsize) start, (gsize) end, "mention", "did", did));
      else if (local != NULL && !is_profile_error (local))
        {
          /* g_propagate_error moves the error out of local, so local is cleared to NULL. */
          g_propagate_error (error, local);
          local = NULL;
          ok = FALSE;
        }
      g_clear_error (&local);
      g_free (did);
      g_free (handle);
      if (ok)
        g_match_info_next (info, NULL);
    }
  g_match_info_free (info);
  g_regex_unref (re);
  return ok;
}

static void
collect_tags (const gchar *text, GPtrArray *out)
{
  GRegex *re = g_regex_new (TAG_PATTERN, 0, 0, NULL);
  GMatchInfo *info = NULL;

  g_regex_match (re, text, 0, &info);
  while (g_match_info_matches (info))
    {
      gint start, group_start;
      gchar *tag, *trimmed;
      gsize len;

      g_match_info_fetch_pos (info, 0, &start, NULL);
      g_match_info_fetch_pos (info, 1, &group_start, NULL);
      tag = g_match_info_fetch (info, 1);
      len = strlen (tag);
      while (len > 0 && strchr (TRAILING, tag[len - 1]) != NULL)
        len--;
      trimmed = g_strndup (tag, len);
      if (len > 0 && !all_digits (trimmed) && g_utf8_strlen (trimmed, -1) <= 64)
        {
          gsize end = (gsize) group_start + len;

          add_candidate (out, (gsize) start, end, make_facet ((gsize) start, end, "tag", "tag", trimmed));
        }
      g_free (trimmed);
      g_free (tag);
      g_match_info_next (info, NULL);
    }
  g_match_info_free (info);
  g_regex_unref (re);
}

GPtrArray *
am_post_facets (const gchar *text, AmPostResolveFunc resolve, gpointer user_data, GError **error)
{
  GPtrArray *found = g_ptr_array_new_with_free_func (candidate_free);
  GPtrArray *kept = g_ptr_array_new ();
  GPtrArray *out;
  guint i, j;

  /* Links are collected first, so they win over a mention or tag inside them. */
  collect_links (text, found);
  if (!collect_mentions (text, resolve, user_data, found, error))
    {
      g_ptr_array_unref (kept);
      g_ptr_array_unref (found);
      return NULL;
    }
  collect_tags (text, found);

  for (i = 0; i < found->len; i++)
    {
      Candidate *c = g_ptr_array_index (found, i);
      gboolean clash = FALSE;

      for (j = 0; j < kept->len && !clash; j++)
        {
          Candidate *k = g_ptr_array_index (kept, j);

          clash = !(c->end <= k->start || c->start >= k->end);
        }
      if (!clash)
        g_ptr_array_add (kept, c);
    }
  g_ptr_array_sort (kept, candidate_compare);

  out = g_ptr_array_new_with_free_func ((GDestroyNotify) g_variant_unref);
  for (i = 0; i < kept->len; i++)
    {
      Candidate *c = g_ptr_array_index (kept, i);

      g_ptr_array_add (out, g_variant_ref (c->facet));
    }
  g_ptr_array_unref (kept);
  g_ptr_array_unref (found);
  return out;
}

gsize
am_post_grapheme_count (const gchar *text)
{
  return wf_richtext_grapheme_clusters (text, strlen (text));
}

/* Python's default_langs: the first set variable that is not C or POSIX, reduced to a language tag,
 * else the LC_CTYPE locale. */
static gchar *
lang_from_locale (const gchar *value)
{
  gchar *tag;
  gchar *cut;

  if (value == NULL || value[0] == '\0' || strcmp (value, "C") == 0 || strcmp (value, "POSIX") == 0 ||
      g_str_has_prefix (value, "C."))
    return NULL;
  tag = g_strdup (value);
  cut = strchr (tag, '.');
  if (cut != NULL)
    *cut = '\0';
  cut = strchr (tag, '@');
  if (cut != NULL)
    *cut = '\0';
  g_strdelimit (tag, "_", '-');
  return tag;
}

gchar **
am_post_default_langs (void)
{
  static const gchar *vars[] = { "LC_ALL", "LC_MESSAGES", "LANG" };
  GPtrArray *langs = g_ptr_array_new ();
  gchar *tag = NULL;
  gsize i;

  for (i = 0; tag == NULL && i < G_N_ELEMENTS (vars); i++)
    tag = lang_from_locale (g_getenv (vars[i]));
  if (tag == NULL)
    tag = lang_from_locale (setlocale (LC_CTYPE, NULL));
  if (tag != NULL)
    g_ptr_array_add (langs, tag);
  g_ptr_array_add (langs, NULL);
  return (gchar **) g_ptr_array_free (langs, FALSE);
}

gchar *
am_post_now (void)
{
  GDateTime *now = g_date_time_new_now_utc ();
  gchar *base = g_date_time_format (now, "%Y-%m-%dT%H:%M:%S");
  gchar *out = g_strdup_printf ("%s.%03dZ", base, g_date_time_get_microsecond (now) / 1000);

  g_free (base);
  g_date_time_unref (now);
  return out;
}

gboolean
am_post_validate (const gchar *text, GPtrArray *images, GError **error)
{
  gchar *stripped = strip_text (text);
  gsize graphemes = am_post_grapheme_count (text);
  guint i;

  if (stripped[0] == '\0' && (images == NULL || images->len == 0))
    {
      g_free (stripped);
      g_set_error_literal (error, AM_ERROR, AM_ERROR_POST, "nothing to post");
      return FALSE;
    }
  g_free (stripped);
  if (graphemes > AM_POST_MAX_GRAPHEMES || strlen (text) > AM_POST_MAX_BYTES)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_POST, "post is too long (%" G_GSIZE_FORMAT " of %d characters)",
                   graphemes, AM_POST_MAX_GRAPHEMES);
      return FALSE;
    }
  if (images != NULL && images->len > AM_POST_MAX_IMAGES)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_POST, "at most %d images per post", AM_POST_MAX_IMAGES);
      return FALSE;
    }
  for (i = 0; images != NULL && i < images->len; i++)
    {
      AmPostImage *image = g_ptr_array_index (images, i);

      if (g_utf8_strlen (image->alt, -1) > AM_POST_MAX_ALT)
        {
          g_set_error (error, AM_ERROR, AM_ERROR_POST, "alt text is limited to %d characters", AM_POST_MAX_ALT);
          return FALSE;
        }
    }
  return TRUE;
}

void
am_post_image_free (AmPostImage *image)
{
  if (image == NULL)
    return;
  if (image->data != NULL)
    g_bytes_unref (image->data);
  g_free (image->alt);
  g_free (image);
}

typedef struct
{
  GBytes *data;
  gchar *mime;
  gint width;
  gint height;
} Prepared;

static void
prepared_free (gpointer data)
{
  Prepared *p = data;

  g_bytes_unref (p->data);
  g_free (p->mime);
  g_free (p);
}

/* The AmAtprotoClient resolver for facets in publish. */
static gchar *
resolve_with_client (const gchar *handle, gpointer user_data, GError **error)
{
  return am_atproto_resolve_handle (user_data, handle, error);
}

static GVariant *
blob_or_null (GVariant *reply)
{
  return reply == NULL ? NULL : g_variant_lookup_value (reply, "blob", G_VARIANT_TYPE_VARDICT);
}

/* Upload one prepared image and return its embed entry (a{sv}). */
static GVariant *
upload_image (AmSession *session, GBytes *data, const gchar *mime, const gchar *alt, gint width, gint height,
              GError **error)
{
  AmCallOptions options = { FALSE, FALSE, mime, data };
  GVariant *reply = am_session_call (session, NSID_UPLOAD_BLOB, NULL, NULL, &options, error);
  GVariant *blob;
  GVariantBuilder b;

  if (reply == NULL)
    return NULL;
  blob = blob_or_null (reply);
  g_variant_unref (reply);
  if (blob == NULL)
    {
      g_set_error_literal (error, AM_ERROR, AM_ERROR_POST, "uploadBlob returned no blob");
      return NULL;
    }
  g_variant_builder_init (&b, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&b, "{sv}", "image", blob);
  g_variant_unref (blob);
  g_variant_builder_add (&b, "{sv}", "alt", g_variant_new_string (alt));
  if (width > 0 && height > 0)
    {
      GVariantBuilder ratio;

      g_variant_builder_init (&ratio, G_VARIANT_TYPE ("a{sv}"));
      g_variant_builder_add (&ratio, "{sv}", "width", g_variant_new_uint64 ((guint64) width));
      g_variant_builder_add (&ratio, "{sv}", "height", g_variant_new_uint64 ((guint64) height));
      g_variant_builder_add (&b, "{sv}", "aspectRatio", g_variant_builder_end (&ratio));
    }
  return g_variant_ref_sink (g_variant_builder_end (&b));
}

static gchar *
publish_record (AmSession *session, AmAtprotoClient *client, const gchar *text, GPtrArray *images,
                gchar **langs, GVariant *reply_to, const gchar *rkey, GError **error)
{
  gchar *clean = g_utf8_normalize (text, -1, G_NORMALIZE_NFC);
  gchar *trimmed = strip_text (clean);
  GVariantBuilder record, body;
  gboolean record_open = FALSE; /* the record builder is initialised but not yet ended */
  GPtrArray *facets = NULL, *prepared = NULL;
  GPtrArray *embeds = NULL;
  gchar **use_langs = langs;
  GVariant *result = NULL, *out_value = NULL;
  gchar *uri = NULL;
  guint i;

  g_free (clean);
  if (!am_post_validate (trimmed, images, error))
    goto out;

  g_variant_builder_init (&record, G_VARIANT_TYPE ("a{sv}"));
  record_open = TRUE;
  g_variant_builder_add (&record, "{sv}", "$type", g_variant_new_string (POST_COLLECTION));
  g_variant_builder_add (&record, "{sv}", "text", g_variant_new_string (trimmed));
  {
    gchar *now = am_post_now ();

    g_variant_builder_add (&record, "{sv}", "createdAt", g_variant_new_string (now));
    g_free (now);
  }

  facets = am_post_facets (trimmed, resolve_with_client, client, error);
  if (facets == NULL)
    goto out;
  if (facets->len > 0)
    {
      GVariant **items = g_new0 (GVariant *, facets->len);
      GVariant *array;

      for (i = 0; i < facets->len; i++)
        items[i] = g_ptr_array_index (facets, i);
      array = g_variant_new_array (G_VARIANT_TYPE_VARDICT, items, facets->len);
      g_free (items);
      g_variant_builder_add (&record, "{sv}", "facets", array);
    }

  if (langs == NULL)
    use_langs = am_post_default_langs ();
  if (use_langs != NULL && use_langs[0] != NULL)
    {
      guint n = g_strv_length (use_langs);

      g_variant_builder_add (&record, "{sv}", "langs",
                             g_variant_new_strv ((const gchar * const *) use_langs, (gssize) MIN (n, MAX_LANGS)));
    }

  if (reply_to != NULL)
    g_variant_builder_add (&record, "{sv}", "reply", reply_to);

  if (images != NULL && images->len > 0)
    {
      /* Prepare every image before uploading any, so one bad file uploads nothing. */
      prepared = g_ptr_array_new_with_free_func (prepared_free);
      for (i = 0; i < images->len; i++)
        {
          AmPostImage *image = g_ptr_array_index (images, i);
          Prepared *p = g_new0 (Prepared, 1);
          GError *local = NULL;

          p->data = am_media_prepare_post_image ((const guint8 *) g_bytes_get_data (image->data, NULL),
                                                 g_bytes_get_size (image->data), &p->mime, &p->width,
                                                 &p->height, &local);
          if (p->data == NULL)
            {
              g_set_error (error, AM_ERROR, AM_ERROR_POST, "%s", local->message);
              g_clear_error (&local);
              prepared_free (p);
              goto out;
            }
          g_ptr_array_add (prepared, p);
        }

      embeds = g_ptr_array_new_with_free_func ((GDestroyNotify) g_variant_unref);
      for (i = 0; i < images->len; i++)
        {
          AmPostImage *image = g_ptr_array_index (images, i);
          Prepared *p = g_ptr_array_index (prepared, i);
          GVariant *embed = upload_image (session, p->data, p->mime, image->alt, p->width, p->height, error);

          if (embed == NULL)
            goto out;
          g_ptr_array_add (embeds, embed);
        }
      {
        GVariantBuilder embed_b;
        GVariant *array = g_variant_new_array (G_VARIANT_TYPE_VARDICT, (GVariant **) embeds->pdata, embeds->len);

        g_variant_builder_init (&embed_b, G_VARIANT_TYPE ("a{sv}"));
        g_variant_builder_add (&embed_b, "{sv}", "$type", g_variant_new_string ("app.bsky.embed.images"));
        g_variant_builder_add (&embed_b, "{sv}", "images", array);
        g_variant_builder_add (&record, "{sv}", "embed", g_variant_builder_end (&embed_b));
      }
    }

  g_variant_builder_init (&body, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&body, "{sv}", "repo", g_variant_new_string (am_session_did (session)));
  g_variant_builder_add (&body, "{sv}", "collection", g_variant_new_string (POST_COLLECTION));
  /* A fixed record key makes a retry of the same post fail on the server, not post twice. */
  if (rkey != NULL)
    g_variant_builder_add (&body, "{sv}", "rkey", g_variant_new_string (rkey));
  g_variant_builder_add (&body, "{sv}", "record", g_variant_builder_end (&record));
  record_open = FALSE;
  out_value = g_variant_ref_sink (g_variant_builder_end (&body));

  result = am_session_call (session, NSID_CREATE_RECORD, NULL, out_value, NULL, error);
  if (result == NULL)
    goto out;
  {
    const gchar *value = NULL;

    if (!g_variant_lookup (result, "uri", "&s", &value))
      {
        g_set_error_literal (error, AM_ERROR, AM_ERROR_POST, "createRecord returned no URI");
        goto out;
      }
    uri = g_strdup (value);
  }

out:
  if (record_open)
    g_variant_builder_clear (&record);
  if (result != NULL)
    g_variant_unref (result);
  if (out_value != NULL)
    g_variant_unref (out_value);
  if (embeds != NULL)
    g_ptr_array_unref (embeds);
  if (prepared != NULL)
    g_ptr_array_unref (prepared);
  if (facets != NULL)
    g_ptr_array_unref (facets);
  if (use_langs != langs)
    g_strfreev (use_langs);
  g_free (trimmed);
  return uri;
}

gchar *
am_post_publish (AmSession *session, AmAtprotoClient *client, const gchar *text, GPtrArray *images,
                 gchar **langs, GVariant *reply_to, GError **error)
{
  return publish_record (session, client, text, images, langs, reply_to, NULL, error);
}

gchar *
am_post_publish_keyed (AmSession *session, AmAtprotoClient *client, const gchar *text, gchar **langs,
                       const gchar *rkey, GError **error)
{
  return publish_record (session, client, text, NULL, langs, NULL, rkey, error);
}
