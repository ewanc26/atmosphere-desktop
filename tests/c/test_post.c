/* Ports the Python desktop tests's Graphemes, Facets and Publishing cases. Publishing runs real
 * libwolfram-free session calls against a local fake PDS (am-fake-server): never a real PDS or
 * account. Mention resolution is a callback here, since handle lookups go to DNS. */
#include <string.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "post.h"
#include "atproto.h"
#include "keyring.h"
#include "session.h"
#include "am-fake-server.h"
#include "am-test-util.h"

#define DID "did:plc:abcdefghijklmnopqrstuvwx"
#define OTHER_DID "did:plc:otherotherotherother2222"
#define PASSWORD "app-pass"
#define PLC_URL "https://plc.directory"

typedef struct
{
  guint tokens;
} FakePds;

static gchar *
b64url (const gchar *text)
{
  gchar *b64 = g_base64_encode ((const guchar *) text, strlen (text));
  gchar *out = g_strdup (b64);
  gchar *p;

  g_free (b64);
  for (p = out; *p != '\0'; p++)
    {
      if (*p == '+') *p = '-';
      if (*p == '/') *p = '_';
    }
  g_strdelimit (out, "=", '\0');
  return out;
}

/* A JWT with an exp claim an hour out: the claims are real, the signature is a fake. */
static gchar *
make_jwt (guint n)
{
  gint64 exp = g_get_real_time () / G_USEC_PER_SEC + 3600;
  gchar *claims = g_strdup_printf ("{\"exp\":%" G_GINT64_FORMAT "}", exp);
  gchar *payload = b64url (claims);
  gchar *jwt = g_strdup_printf ("eyJhbGciOiJIUzI1NiJ9.%s.sig%u", payload, n);

  g_free (claims);
  g_free (payload);
  return jwt;
}

static void
reply_json (AmFakeReply *reply, const gchar *body)
{
  reply->status = 200;
  reply->body = g_strdup (body);
}

static void
handle_pds (const AmFakeRequest *request, AmFakeReply *reply, gpointer user_data)
{
  FakePds *fake = user_data;

  if (g_str_has_prefix (request->target, "/xrpc/com.atproto.server.createSession"))
    {
      gchar *access = make_jwt (++fake->tokens);
      gchar *refresh = g_strdup_printf ("refresh%u", fake->tokens);
      gchar *body = g_strdup_printf ("{\"did\":\"%s\",\"handle\":\"alice.test\",\"accessJwt\":\"%s\","
                                     "\"refreshJwt\":\"%s\"}", DID, access, refresh);

      reply_json (reply, body);
      g_free (body);
      g_free (access);
      g_free (refresh);
    }
  else if (g_str_has_prefix (request->target, "/xrpc/com.atproto.repo.uploadBlob"))
    {
      gchar *body = g_strdup_printf ("{\"blob\":{\"$type\":\"blob\",\"ref\":{\"$link\":\"bafkblob\"},"
                                     "\"mimeType\":\"image/jpeg\",\"size\":%" G_GSIZE_FORMAT "}}", request->body_len);

      reply_json (reply, body);
      g_free (body);
    }
  else if (g_str_has_prefix (request->target, "/xrpc/com.atproto.repo.createRecord"))
    reply_json (reply, "{\"uri\":\"at://" DID "/app.bsky.feed.post/3kpost\",\"cid\":\"bafy\"}");
  else
    {
      reply->status = 400;
      reply->body = g_strdup ("{\"error\":\"MethodNotImplemented\"}");
    }
}

/* The fake PDS, a session signed in to it, and an AT client that never goes out (no mentions). */
typedef struct
{
  FakePds pds;
  AmFakeServer *server;
  AmKeyring *store;
  AmAtprotoClient *client;
  AmSession *session;
} Fixture;

static void
fixture_setup (Fixture *f, gconstpointer unused)
{
  (void) unused;
  GError *error = NULL;
  gchar *url;
  AmAtprotoIdentity ident;

  f->server = am_fake_server_new (handle_pds, &f->pds);
  url = am_fake_server_url (f->server);
  f->store = am_keyring_new_memory ();
  f->client = am_atproto_client_new (PLC_URL, NULL, NULL);
  ident.did = g_strdup (DID);
  ident.handle = g_strdup ("alice.test");
  ident.pds = url;
  f->session = am_session_login (&ident, f->store, PASSWORD, NULL, NULL, &error);
  g_assert_nonnull (f->session);
  g_assert_no_error (error);
  g_free (ident.did);
  g_free (ident.handle);
  g_free (url);
}

static void
fixture_teardown (Fixture *f, gconstpointer unused)
{
  (void) unused;
  am_session_free (f->session);
  am_atproto_client_free (f->client);
  am_keyring_free (f->store);
  am_fake_server_free (f->server);
}

/* The n-th recorded request whose target starts with prefix, or NULL. */
static const AmFakeRequest *
request_at (Fixture *f, const gchar *prefix, guint nth)
{
  guint i, seen = 0;

  for (i = 0; i < am_fake_server_count (f->server); i++)
    {
      const AmFakeRequest *request = am_fake_server_request (f->server, i);

      if (g_str_has_prefix (request->target, prefix) && seen++ == nth)
        return request;
    }
  return NULL;
}

static gboolean
contains_bytes (const guint8 *haystack, gsize len, const gchar *needle)
{
  gsize n = strlen (needle), i;

  for (i = 0; i + n <= len; i++)
    if (memcmp (haystack + i, needle, n) == 0)
      return TRUE;
  return FALSE;
}

/* The JSON body of the n-th recorded request whose target starts with prefix, or NULL. */
static JsonObject *
recorded_body (Fixture *f, const gchar *prefix, guint nth, JsonParser **keep)
{
  guint i, seen = 0;

  for (i = 0; i < am_fake_server_count (f->server); i++)
    {
      const AmFakeRequest *request = am_fake_server_request (f->server, i);

      if (!g_str_has_prefix (request->target, prefix))
        continue;
      if (seen++ != nth)
        continue;
      *keep = json_parser_new ();
      g_assert_true (json_parser_load_from_data (*keep, request->body, (gssize) request->body_len, NULL));
      return json_node_get_object (json_parser_get_root (*keep));
    }
  return NULL;
}

static guint
count_requests (Fixture *f, const gchar *prefix)
{
  guint i, n = 0;

  for (i = 0; i < am_fake_server_count (f->server); i++)
    if (g_str_has_prefix (am_fake_server_request (f->server, i)->target, prefix))
      n++;
  return n;
}

/* ---- Graphemes ---- */

static void
test_graphemes (void)
{
  g_assert_cmpuint (am_post_grapheme_count ("hello"), ==, 5);
  g_assert_cmpuint (am_post_grapheme_count ("\xC3\xA9"), ==, 1);
  g_assert_cmpuint (am_post_grapheme_count ("e\xCC\x81"), ==, 1);            /* e + combining acute */
  g_assert_cmpuint (am_post_grapheme_count ("\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD"), ==, 1); /* skin tone */
  g_assert_cmpuint (am_post_grapheme_count ("\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D"
                                            "\xF0\x9F\x91\xA7"), ==, 1);     /* ZWJ family */
  g_assert_cmpuint (am_post_grapheme_count ("\xF0\x9F\x87\xAC\xF0\x9F\x87\xA7"), ==, 1); /* flag */
  g_assert_cmpuint (am_post_grapheme_count ("\xE2\x9D\xA4\xEF\xB8\x8F"), ==, 1);       /* variation selector */
}

/* ---- Facets ---- */

static gchar *
resolve_bob (const gchar *handle, gpointer user_data, GError **error)
{
  (void) user_data;
  if (strcmp (handle, "bob.test") == 0)
    return g_strdup (OTHER_DID);
  g_set_error_literal (error, AM_ERROR, AM_ERROR_PROFILE, "no such handle");
  return NULL;
}

static gsize
facet_bound (GVariant *facet, const gchar *key)
{
  GVariant *index = g_variant_lookup_value (facet, "index", G_VARIANT_TYPE_VARDICT);
  guint64 value = 0;

  g_assert_nonnull (index);
  g_assert_true (g_variant_lookup (index, key, "t", &value));
  g_variant_unref (index);
  return (gsize) value;
}

/* The "$type" fragment of a facet's first feature, e.g. "mention", and its value under key. */
static const gchar *
facet_feature (GVariant *facet, const gchar *key, const gchar **type_out)
{
  GVariant *features = g_variant_lookup_value (facet, "features", G_VARIANT_TYPE ("aa{sv}"));
  GVariant *first = g_variant_get_child_value (features, 0);
  const gchar *type = NULL, *value = NULL;

  g_assert_true (g_variant_lookup (first, "$type", "&s", &type));
  g_assert_true (g_variant_lookup (first, key, "&s", &value));
  *type_out = strchr (type, '#') + 1;
  g_variant_unref (first);
  g_variant_unref (features);
  return value;
}

static void
test_facets_link_mention_tag (void)
{
  const gchar *text = "h\xC3\xA9llo @bob.test see https://example.com/a. #atproto!";
  GError *error = NULL;
  GPtrArray *f = am_post_facets (text, resolve_bob, NULL, &error);
  const gchar *type, *value;
  const guint8 *raw = (const guint8 *) text;

  g_assert_nonnull (f);
  g_assert_no_error (error);
  g_assert_cmpuint (f->len, ==, 3);

  value = facet_feature (g_ptr_array_index (f, 0), "did", &type);
  g_assert_cmpstr (type, ==, "mention");
  g_assert_cmpstr (value, ==, OTHER_DID);
  g_assert_cmpmem (raw + facet_bound (g_ptr_array_index (f, 0), "byteStart"),
                   facet_bound (g_ptr_array_index (f, 0), "byteEnd") - facet_bound (g_ptr_array_index (f, 0), "byteStart"),
                   "@bob.test", 9);

  value = facet_feature (g_ptr_array_index (f, 1), "uri", &type);
  g_assert_cmpstr (type, ==, "link");
  g_assert_cmpstr (value, ==, "https://example.com/a");

  value = facet_feature (g_ptr_array_index (f, 2), "tag", &type);
  g_assert_cmpstr (type, ==, "tag");
  g_assert_cmpstr (value, ==, "atproto");
  g_assert_cmpmem (raw + facet_bound (g_ptr_array_index (f, 2), "byteStart"),
                   facet_bound (g_ptr_array_index (f, 2), "byteEnd") - facet_bound (g_ptr_array_index (f, 2), "byteStart"),
                   "#atproto", 8);
  g_ptr_array_unref (f);
}

static void
test_facets_unresolvable_mention_stays_plain (void)
{
  GError *error = NULL;
  GPtrArray *f = am_post_facets ("hi @nobody.test", resolve_bob, NULL, &error);

  g_assert_nonnull (f);
  g_assert_no_error (error);
  g_assert_cmpuint (f->len, ==, 0);
  g_ptr_array_unref (f);
}

/* A resolver that fails with the error code in user_data. */
static gchar *
resolve_with_error (const gchar *handle, gpointer user_data, GError **error)
{
  (void) handle;
  g_set_error_literal (error, AM_ERROR, GPOINTER_TO_INT (user_data), "offline");
  return NULL;
}

/* Python's ProfileError covers NetworkError, so an offline lookup leaves the mention plain. */
static void
test_facets_network_error_leaves_mention_plain (void)
{
  GError *error = NULL;
  GPtrArray *f = am_post_facets ("hi @bob.test", resolve_with_error, GINT_TO_POINTER (AM_ERROR_NETWORK), &error);

  g_assert_nonnull (f);
  g_assert_no_error (error);
  g_assert_cmpuint (f->len, ==, 0);
  g_ptr_array_unref (f);
}

/* An error outside the ProfileError family is not a lookup failure, so it propagates. */
static void
test_facets_other_errors_propagate (void)
{
  GError *error = NULL;
  GPtrArray *f = am_post_facets ("hi @bob.test", resolve_with_error, GINT_TO_POINTER (AM_ERROR_FAILED), &error);

  g_assert_null (f);
  g_assert_error (error, AM_ERROR, AM_ERROR_FAILED);
  g_clear_error (&error);
}

static void
test_facets_none_inside_links (void)
{
  GError *error = NULL;
  GPtrArray *f = am_post_facets ("https://example.com/@bob.test#frag", resolve_bob, NULL, &error);
  const gchar *type, *value;

  g_assert_nonnull (f);
  g_assert_cmpuint (f->len, ==, 1);
  value = facet_feature (g_ptr_array_index (f, 0), "uri", &type);
  g_assert_cmpstr (type, ==, "link");
  g_assert_cmpstr (value, ==, "https://example.com/@bob.test#frag");
  g_ptr_array_unref (f);
}

static void
test_facets_balanced_brackets_kept (void)
{
  GError *error = NULL;
  GPtrArray *f = am_post_facets ("(see https://en.wikipedia.org/wiki/Foo_(bar))", resolve_bob, NULL, &error);
  const gchar *type, *value;

  g_assert_nonnull (f);
  g_assert_cmpuint (f->len, ==, 1);
  value = facet_feature (g_ptr_array_index (f, 0), "uri", &type);
  g_assert_cmpstr (value, ==, "https://en.wikipedia.org/wiki/Foo_(bar)");
  g_ptr_array_unref (f);
}

static void
test_facets_numeric_and_email_are_not_tags_or_mentions (void)
{
  GError *error = NULL;
  GPtrArray *f = am_post_facets ("issue #123 mail me@bob.test", resolve_bob, NULL, &error);

  g_assert_nonnull (f);
  g_assert_cmpuint (f->len, ==, 0);
  g_ptr_array_unref (f);
}

/* ---- Limits and defaults ---- */

static void
test_validate_limits (void)
{
  GError *error = NULL;
  GPtrArray *images = g_ptr_array_new_with_free_func ((GDestroyNotify) am_post_image_free);
  gsize i;
  AmPostImage *big_alt;

  g_assert_false (am_post_validate ("   ", NULL, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_POST);
  g_clear_error (&error);

  {
    gchar *long_text = g_strnfill (301, 'x');

    g_assert_false (am_post_validate (long_text, NULL, &error));
    g_assert_error (error, AM_ERROR, AM_ERROR_POST);
    g_clear_error (&error);
    g_free (long_text);
  }

  for (i = 0; i < 5; i++)
    {
      AmPostImage *image = g_new0 (AmPostImage, 1);

      image->data = g_bytes_new_static ("", 0);
      image->alt = g_strdup ("");
      g_ptr_array_add (images, image);
    }
  g_assert_false (am_post_validate ("ok", images, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_POST);
  g_clear_error (&error);
  g_ptr_array_remove_range (images, 0, images->len);

  big_alt = g_new0 (AmPostImage, 1);
  big_alt->data = g_bytes_new_static ("", 0);
  big_alt->alt = g_strnfill (2001, 'x');
  g_ptr_array_add (images, big_alt);
  g_assert_false (am_post_validate ("ok", images, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_POST);
  g_clear_error (&error);
  g_ptr_array_unref (images);
}

static void
test_300_graphemes_of_emoji_allowed (void)
{
  GError *error = NULL;
  GString *text = g_string_new (NULL);
  gsize i;

  for (i = 0; i < 300; i++)
    g_string_append (text, "\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD");
  g_assert_true (am_post_validate (text->str, NULL, &error));
  g_assert_no_error (error);
  g_string_free (text, TRUE);
}

static void
test_now_format (void)
{
  gchar *now = am_post_now ();
  GRegex *re = g_regex_new ("^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\\.[0-9]{3}Z$", 0, 0, NULL);

  g_assert_true (g_regex_match (re, now, 0, NULL));
  g_regex_unref (re);
  g_free (now);
}

static void
test_default_langs_from_env (void)
{
  gchar **langs;

  g_setenv ("LC_ALL", "en_GB.UTF-8", TRUE);
  langs = am_post_default_langs ();
  g_assert_nonnull (langs);
  g_assert_cmpstr (langs[0], ==, "en-GB");
  g_assert_null (langs[1]);
  g_strfreev (langs);
  g_unsetenv ("LC_ALL");
}

/* ---- Publishing against the fake PDS ---- */

static void
test_text_post (Fixture *f, gconstpointer unused)
{
  (void) unused;
  GError *error = NULL;
  gchar *langs[] = { "en-GB", NULL };
  gchar *uri = am_post_publish (f->session, f->client, "  hello #test https://example.com/x  ", NULL, langs,
                                NULL, &error);
  JsonParser *keep = NULL;
  JsonObject *body, *record;

  g_assert_nonnull (uri);
  g_assert_no_error (error);
  g_assert_cmpstr (uri, ==, "at://" DID "/app.bsky.feed.post/3kpost");

  body = recorded_body (f, "/xrpc/com.atproto.repo.createRecord", 0, &keep);
  g_assert_nonnull (body);
  g_assert_cmpstr (json_object_get_string_member (body, "repo"), ==, DID);
  g_assert_cmpstr (json_object_get_string_member (body, "collection"), ==, "app.bsky.feed.post");
  record = json_object_get_object_member (body, "record");
  g_assert_cmpstr (json_object_get_string_member (record, "text"), ==, "hello #test https://example.com/x");
  g_assert_cmpstr (json_array_get_string_element (json_object_get_array_member (record, "langs"), 0), ==, "en-GB");
  g_assert_cmpuint (json_array_get_length (json_object_get_array_member (record, "facets")), ==, 2);
  g_assert_true (g_str_has_suffix (json_object_get_string_member (record, "createdAt"), "Z"));
  g_object_unref (keep);
  g_free (uri);
}

/* A pixbuf JPEG with a GPS-like APP1 segment after SOI. */
static GBytes *
jpeg_with_metadata (void)
{
  GdkPixbuf *pix = gdk_pixbuf_new (GDK_COLORSPACE_RGB, FALSE, 8, 40, 20);
  gchar *buf = NULL;
  gsize len = 0;
  GByteArray *a = g_byte_array_new ();
  static const guint8 app1[] = { 0xFF, 0xE1, 0, 12, 'E', 'x', 'i', 'f', 0, 0, 'G', 'P', 'S', '!' };

  gdk_pixbuf_fill (pix, 0x3366CCFF);
  g_assert_true (gdk_pixbuf_save_to_buffer (pix, &buf, &len, "jpeg", NULL, NULL));
  g_object_unref (pix);
  g_byte_array_append (a, (const guint8 *) buf, 2);
  g_byte_array_append (a, app1, sizeof app1);
  g_byte_array_append (a, (const guint8 *) buf + 2, len - 2);
  g_free (buf);
  return g_byte_array_free_to_bytes (a);
}

static void
test_image_post_strips_metadata_and_sets_aspect_ratio (Fixture *f, gconstpointer unused)
{
  (void) unused;
  GError *error = NULL;
  GPtrArray *images = g_ptr_array_new_with_free_func ((GDestroyNotify) am_post_image_free);
  AmPostImage *image = g_new0 (AmPostImage, 1);
  gchar *none[] = { NULL };
  const AmFakeRequest *upload;
  JsonParser *keep = NULL;
  JsonObject *body, *record, *embed_image;
  gchar *uri;

  image->data = jpeg_with_metadata ();
  image->alt = g_strdup ("a tiny test");
  g_ptr_array_add (images, image);

  uri = am_post_publish (f->session, f->client, "", images, none, NULL, &error);
  g_assert_nonnull (uri);
  g_assert_no_error (error);
  g_free (uri);

  upload = request_at (f, "/xrpc/com.atproto.repo.uploadBlob", 0);
  g_assert_nonnull (upload);
  g_assert_cmpstr (g_hash_table_lookup (upload->headers, "content-type"), ==, "image/jpeg");
  g_assert_false (contains_bytes ((const guint8 *) upload->body, upload->body_len, "GPS!"));

  body = recorded_body (f, "/xrpc/com.atproto.repo.createRecord", 0, &keep);
  record = json_object_get_object_member (body, "record");
  embed_image = json_array_get_object_element (json_object_get_array_member (json_object_get_object_member (
                                                 record, "embed"), "images"), 0);
  g_assert_cmpstr (json_object_get_string_member (embed_image, "alt"), ==, "a tiny test");
  g_assert_cmpint (json_object_get_int_member (json_object_get_object_member (embed_image, "aspectRatio"),
                                               "width"), ==, 40);
  g_assert_cmpint (json_object_get_int_member (json_object_get_object_member (embed_image, "aspectRatio"),
                                               "height"), ==, 20);
  g_assert_false (json_object_has_member (record, "langs"));
  g_object_unref (keep);
  g_ptr_array_unref (images);
}

static void
test_bad_image_uploads_nothing (Fixture *f, gconstpointer unused)
{
  (void) unused;
  GError *error = NULL;
  GPtrArray *images = g_ptr_array_new_with_free_func ((GDestroyNotify) am_post_image_free);
  AmPostImage *good = g_new0 (AmPostImage, 1), *bad = g_new0 (AmPostImage, 1);
  gchar *none[] = { NULL };
  gchar *uri;

  good->data = jpeg_with_metadata ();
  good->alt = g_strdup ("");
  bad->data = g_bytes_new_static ("junk", 4);
  bad->alt = g_strdup ("");
  g_ptr_array_add (images, good);
  g_ptr_array_add (images, bad);

  uri = am_post_publish (f->session, f->client, "", images, none, NULL, &error);
  g_assert_null (uri);
  g_assert_error (error, AM_ERROR, AM_ERROR_POST);
  g_clear_error (&error);
  g_assert_cmpuint (count_requests (f, "/xrpc/com.atproto.repo.uploadBlob"), ==, 0);
  g_assert_cmpuint (count_requests (f, "/xrpc/com.atproto.repo.createRecord"), ==, 0);
  g_ptr_array_unref (images);
}

static void
test_too_long_post_is_not_sent (Fixture *f, gconstpointer unused)
{
  (void) unused;
  GError *error = NULL;
  gchar *text = g_strnfill (301, 'x');
  gchar *uri = am_post_publish (f->session, f->client, text, NULL, NULL, NULL, &error);

  g_assert_null (uri);
  g_assert_error (error, AM_ERROR, AM_ERROR_POST);
  g_clear_error (&error);
  g_assert_cmpuint (count_requests (f, "/xrpc/com.atproto.repo.createRecord"), ==, 0);
  g_free (text);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/post/graphemes", test_graphemes);
  g_test_add_func ("/post/facets/link-mention-tag", test_facets_link_mention_tag);
  g_test_add_func ("/post/facets/unresolvable-mention-stays-plain", test_facets_unresolvable_mention_stays_plain);
  g_test_add_func ("/post/facets/network-error-leaves-mention-plain", test_facets_network_error_leaves_mention_plain);
  g_test_add_func ("/post/facets/other-errors-propagate", test_facets_other_errors_propagate);
  g_test_add_func ("/post/facets/none-inside-links", test_facets_none_inside_links);
  g_test_add_func ("/post/facets/balanced-brackets", test_facets_balanced_brackets_kept);
  g_test_add_func ("/post/facets/numeric-and-email", test_facets_numeric_and_email_are_not_tags_or_mentions);
  g_test_add_func ("/post/validate/limits", test_validate_limits);
  g_test_add_func ("/post/validate/300-emoji-graphemes", test_300_graphemes_of_emoji_allowed);
  g_test_add_func ("/post/now", test_now_format);
  g_test_add_func ("/post/default-langs/env", test_default_langs_from_env);
  g_test_add ("/post/publish/text", Fixture, NULL, fixture_setup, test_text_post, fixture_teardown);
  g_test_add ("/post/publish/image-strips-metadata", Fixture, NULL, fixture_setup,
              test_image_post_strips_metadata_and_sets_aspect_ratio, fixture_teardown);
  g_test_add ("/post/publish/bad-image-uploads-nothing", Fixture, NULL, fixture_setup,
              test_bad_image_uploads_nothing, fixture_teardown);
  g_test_add ("/post/publish/too-long-is-not-sent", Fixture, NULL, fixture_setup,
              test_too_long_post_is_not_sent, fixture_teardown);
  return g_test_run ();
}
