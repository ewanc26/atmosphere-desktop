#include "links.h"

#include <gio/gio.h>
#include <string.h>

#include <wolfram/spaces/uri.h>
#include <wolfram/syntax.h>

#include "am-error.h"

#define SPACE_PREFIX "at:space/"
#define SPACE_PREFIX_LEN (sizeof (SPACE_PREFIX) - 1)
#define RECORD_VIEWER AM_LINKS_DEFAULT_RECORD_VIEWER

/* Copy of s with leading and trailing whitespace removed (Python str.strip). */
static gchar *
strip_copy (const gchar *s)
{
  return g_strstrip (g_strdup (s));
}

/* Decode %XX escapes the way urllib.parse.unquote does: a malformed escape is
 * left as it is, and so is a %00, which Wolfram then refuses. */
static gchar *
percent_decode (const gchar *s)
{
  GString *out = g_string_sized_new (strlen (s));

  for (; *s; s++) {
    gint hi, lo;

    if (s[0] == '%' && s[1] && s[2]
        && (hi = g_ascii_xdigit_value (s[1])) >= 0
        && (lo = g_ascii_xdigit_value (s[2])) >= 0
        && (hi << 4 | lo) != 0) {
      g_string_append_c (out, (gchar) (hi << 4 | lo));
      s += 2;
    } else {
      g_string_append_c (out, *s);
    }
  }
  return g_string_free (out, FALSE);
}

/* Percent-encode s as urllib.parse.quote does, keeping the unreserved
 * characters and the bytes in safe. */
static gchar *
quote_component (const gchar *s, const gchar *safe)
{
  GString *out = g_string_new (NULL);

  for (; *s; s++) {
    guchar c = (guchar) *s;

    if (g_ascii_isalnum (c) || strchr ("_.-~", c) || (c && strchr (safe, c)))
      g_string_append_c (out, (gchar) c);
    else
      g_string_append_printf (out, "%%%02X", c);
  }
  return g_string_free (out, FALSE);
}

/* Copy of s without trailing slashes (Python str.rstrip('/')). */
static gchar *
strip_trailing_slashes (const gchar *s)
{
  gsize n = strlen (s);

  while (n > 0 && s[n - 1] == '/')
    n--;
  return g_strndup (s, n);
}

/* Trimmed copy of uri with the scheme prefix at:space/ in lower case, so that
 * the case-sensitive libwolfram prefix test sees it. NULL if not a space URI. */
static gchar *
space_uri_normalised (const gchar *uri)
{
  gchar *s;

  if (uri == NULL)
    return NULL;
  s = strip_copy (uri);
  if (strlen (s) >= SPACE_PREFIX_LEN)
    for (gsize i = 0; i < SPACE_PREFIX_LEN; i++)
      s[i] = g_ascii_tolower (s[i]);
  if (!wf_space_uri_has_prefix (s)) {
    g_free (s);
    return NULL;
  }
  return s;
}

void
am_space_uri_clear (AmSpaceUri *parts)
{
  g_clear_pointer (&parts->authority, g_free);
  g_clear_pointer (&parts->type, g_free);
  g_clear_pointer (&parts->skey, g_free);
  g_clear_pointer (&parts->author, g_free);
  g_clear_pointer (&parts->collection, g_free);
  g_clear_pointer (&parts->rkey, g_free);
}

gboolean
am_links_parse_at_uri (const gchar *uri, gchar **authority, gchar **collection, gchar **rkey, GError **error)
{
  g_autofree gchar *trimmed = NULL;
  const gchar *s;
  g_autofree gchar *raw_rest = NULL;
  g_autofree gchar *rest = NULL;
  g_autofree gchar *trim = NULL;
  g_autofree gchar *head = NULL;
  g_autofree gchar *candidate = NULL;
  const gchar *slash;
  const gchar *tail;
  const gchar *handle;
  const gchar *p;
  gsize n;
  wf_syntax_aturi parsed = {0};

  if (uri == NULL) {
    g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "not an at:// URI: NULL");
    return FALSE;
  }
  trimmed = strip_copy (uri);
  s = trimmed;
  /* Browsers may hand over web+at:// links; the web+ part is not an at:// URI. */
  if (g_ascii_strncasecmp (s, "web+at://", 9) == 0)
    s += strlen ("web+");
  if (g_ascii_strncasecmp (s, "at://", 5) != 0) {
    g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "not an at:// URI: '%s'", uri);
    return FALSE;
  }

  /* Links from browsers and chat apps may be percent-encoded, carry a query or
   * a fragment, or prefix the handle with "@". None of that is part of an at://
   * URI, so it is cleaned up here; Wolfram checks what is left. */
  raw_rest = g_strndup (s + 5, strcspn (s + 5, "?#"));
  rest = percent_decode (raw_rest);
  /* Python: rest.strip("/"), then partition on the first "/". */
  p = rest;
  while (*p == '/')
    p++;
  n = strlen (p);
  while (n > 0 && p[n - 1] == '/')
    n--;
  trim = g_strndup (p, n);
  slash = strchr (trim, '/');
  head = slash ? g_strndup (trim, (gsize) (slash - trim)) : g_strdup (trim);
  tail = (slash && slash[1]) ? slash + 1 : NULL;
  /* A leading "@" on the handle is not part of the URI. */
  handle = head;
  while (*handle == '@')
    handle++;
  candidate = g_strdup_printf ("at://%s%s%s", handle, tail ? "/" : "", tail ? tail : "");

  if (!wf_syntax_aturi_parse (candidate, &parsed)) {
    g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "malformed at:// URI: '%s'", uri);
    return FALSE;
  }

  /* The app accepts only did:plc and did:web, though the DID grammar allows more. */
  if (g_str_has_prefix (parsed.authority, "did:")) {
    gboolean supported;

    if (g_str_has_prefix (parsed.authority, "did:plc:"))
      supported = wf_syntax_did_plc_is_valid (parsed.authority);
    else if (g_str_has_prefix (parsed.authority, "did:web:"))
      supported = wf_syntax_did_is_valid (parsed.authority);
    else
      supported = FALSE;
    if (!supported) {
      wf_syntax_aturi_free (&parsed);
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "at:// URI has an unsupported DID: '%s'", uri);
      return FALSE;
    }
  }

  *authority = g_strdup (parsed.authority);
  if (collection != NULL)
    *collection = g_strdup (parsed.collection);
  if (rkey != NULL)
    *rkey = g_strdup (parsed.record_key);
  wf_syntax_aturi_free (&parsed);
  return TRUE;
}

gboolean
am_links_is_space_uri (const gchar *uri)
{
  g_autofree gchar *s = space_uri_normalised (uri);

  return s != NULL;
}

gboolean
am_links_parse_space_uri (const gchar *uri, AmSpaceUri *parts, GError **error)
{
  g_autofree gchar *s = NULL;
  g_autofree gchar *raw_rest = NULL;
  g_autofree gchar *rest = NULL;
  g_autofree gchar *clean = NULL;
  wf_space_uri out = {0};
  wf_status status;

  memset (parts, 0, sizeof (*parts));
  s = space_uri_normalised (uri);
  if (s == NULL) {
    g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "not an at:space/ URI: '%s'", uri ? uri : "NULL");
    return FALSE;
  }
  /* As for at:// links, a query, a fragment and percent-encoding are not part of the URI. */
  raw_rest = g_strndup (s + SPACE_PREFIX_LEN, strcspn (s + SPACE_PREFIX_LEN, "?#"));
  rest = percent_decode (raw_rest);
  clean = g_strconcat (SPACE_PREFIX, rest, NULL);

  status = wf_space_uri_parse (clean, &out);
  if (status != WF_OK) {
    g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "malformed at:space/ URI: '%s'", uri);
    return FALSE;
  }
  parts->authority = g_strdup (out.authority);
  parts->type = g_strdup (out.type);
  parts->skey = g_strdup (out.skey);
  parts->author = g_strdup (out.author);
  parts->collection = g_strdup (out.collection);
  parts->rkey = g_strdup (out.rkey);
  wf_space_uri_free (&out);
  return TRUE;
}

/* Path under the web client for a Bluesky record, or NULL when the collection
 * has none and the record goes to the record viewer. a is the quoted authority,
 * r the quoted record key (NULL when the link has none). */
static gchar *
web_path (const gchar *collection, const gchar *a, const gchar *r)
{
  if (strcmp (collection, "app.bsky.actor.profile") == 0)
    return g_strdup_printf ("/profile/%s", a);
  if (r == NULL)
    return NULL;
  if (strcmp (collection, "app.bsky.feed.post") == 0)
    return g_strdup_printf ("/profile/%s/post/%s", a, r);
  if (strcmp (collection, "app.bsky.feed.generator") == 0)
    return g_strdup_printf ("/profile/%s/feed/%s", a, r);
  if (strcmp (collection, "app.bsky.graph.list") == 0)
    return g_strdup_printf ("/profile/%s/lists/%s", a, r);
  if (strcmp (collection, "app.bsky.graph.starterpack") == 0)
    return g_strdup_printf ("/starter-pack/%s/%s", a, r);
  return NULL;
}

gchar *
am_links_web_url (const gchar *uri, const gchar *web_client, GError **error)
{
  g_autofree gchar *authority = NULL;
  g_autofree gchar *collection = NULL;
  g_autofree gchar *rkey = NULL;
  g_autofree gchar *client = NULL;
  g_autofree gchar *qa = NULL;
  g_autofree gchar *qr = NULL;
  g_autofree gchar *path = NULL;

  if (am_links_is_space_uri (uri)) {
    AmSpaceUri parts = {0};

    /* Space links are validated first, so a malformed one reports that. */
    if (!am_links_parse_space_uri (uri, &parts, error))
      return NULL;
    am_space_uri_clear (&parts);
    /* This app has no web address for space records, so a valid link is
     * refused rather than sent to a web client that may not show it. */
    g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT,
                 "'%s' addresses a record in an AT Protocol Space, which has no web address", uri);
    return NULL;
  }

  if (!am_links_parse_at_uri (uri, &authority, &collection, &rkey, error))
    return NULL;

  client = strip_trailing_slashes (web_client);
  qa = quote_component (authority, ":");
  if (collection == NULL)
    return g_strdup_printf ("%s/profile/%s", client, qa);

  qr = rkey ? quote_component (rkey, "") : NULL;
  path = web_path (collection, qa, qr);
  if (path != NULL)
    return g_strconcat (client, path, NULL);

  /* Other record types open in the generic record viewer. */
  if (rkey != NULL)
    return g_strdup_printf ("%sat://%s/%s/%s", RECORD_VIEWER, authority, collection, rkey);
  return g_strdup_printf ("%sat://%s/%s", RECORD_VIEWER, authority, collection);
}

gchar *
am_links_profile_url (const gchar *actor, const gchar *web_client, GError **error)
{
  g_autofree gchar *uri = g_strconcat ("at://", actor, NULL);

  return am_links_web_url (uri, web_client, error);
}

gboolean
am_links_open_url (const gchar *url, GError **error)
{
  g_autoptr (GError) local = NULL;

  if (url == NULL || !g_str_has_prefix (url, "https://")) {
    g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "refusing to open non-HTTPS URL '%s'", url ? url : "NULL");
    return FALSE;
  }
  if (!g_app_info_launch_default_for_uri (url, NULL, &local)) {
    g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "could not open %s: %s", url, local->message);
    return FALSE;
  }
  return TRUE;
}
