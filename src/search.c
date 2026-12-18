#include "search.h"

#include <string.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include <wolfram/syntax.h>
#include <wolfram/xrpc.h>

#include "atproto.h"

#define SEARCH_NSID "app.bsky.actor.searchActorsTypeahead"
#define POSTS_NSID "app.bsky.feed.searchPosts"
#define SKELETON_NSID "app.bsky.unspecced.searchStarterPacksSkeleton"
#define STARTER_PACKS_NSID "app.bsky.graph.getStarterPacks"
#define HTTP_DEADLINE_MS (AM_ATPROTO_DEADLINE * 1000L)

struct _AmSearcher
{
  gchar *search_url;     /* without trailing slashes */
  gchar *ca_file;        /* NULL: the system trust store */
  GHashTable *cache;    /* DID -> a{sv} actor (GVariant, owned) */
};

/* Python's str.isspace, as far as GLib's Unicode tables allow. */
static gboolean
is_space (gunichar c)
{
  if (g_unichar_isspace (c))
    return TRUE;
  switch (g_unichar_type (c))
    {
    case G_UNICODE_SPACE_SEPARATOR:
    case G_UNICODE_LINE_SEPARATOR:
    case G_UNICODE_PARAGRAPH_SEPARATOR:
      return TRUE;
    default:
      return c == 0x1c || c == 0x1d || c == 0x1e || c == 0x1f || c == 0x85;
    }
}

/* A new copy of valid UTF-8 text with leading and trailing whitespace removed. */
static gchar *
strip_utf8 (const gchar *text)
{
  const gchar *start = text;
  const gchar *end = text + strlen (text);

  while (*start != '\0' && is_space (g_utf8_get_char (start)))
    start = g_utf8_next_char (start);
  while (end > start)
    {
      const gchar *prev = g_utf8_find_prev_char (start, end);

      if (prev == NULL || !is_space (g_utf8_get_char (prev)))
        break;
      end = prev;
    }
  return g_strndup (start, end - start);
}

static gchar *
query_from_text (const gchar *terms)
{
  gchar *text;
  gchar *rest;

  if (terms == NULL || !g_utf8_validate (terms, -1, NULL))
    return NULL;
  text = strip_utf8 (terms);
  if (!g_str_has_prefix (text, AM_SEARCH_PREFIX))
    {
      g_free (text);
      return NULL;
    }
  rest = strip_utf8 (text + strlen (AM_SEARCH_PREFIX));
  g_free (text);
  /* Characters, not bytes: a two-byte character is one character to Python. */
  if (g_utf8_strlen (rest, -1) < AM_SEARCH_MIN_CHARS)
    {
      g_free (rest);
      return NULL;
    }
  return rest;
}

gchar *
am_search_query_from (const gchar *terms)
{
  return query_from_text (terms);
}

gchar *
am_search_query_from_strv (const gchar *const *terms)
{
  GString *joined;
  gchar *query;

  if (terms == NULL)
    return NULL;
  joined = g_string_new (NULL);
  for (const gchar *const *t = terms; *t != NULL; t++)
    {
      if (joined->len > 0)
        g_string_append_c (joined, ' ');
      g_string_append (joined, *t);
    }
  query = query_from_text (joined->str);
  g_string_free (joined, TRUE);
  return query;
}

/* A hashtag: one word after the #, with no other # and no whitespace inside. */
static gchar *
hashtag_from_text (const gchar *terms)
{
  gchar *text;
  gchar *rest;

  if (terms == NULL || !g_utf8_validate (terms, -1, NULL))
    return NULL;
  text = strip_utf8 (terms);
  if (!g_str_has_prefix (text, AM_SEARCH_HASHTAG_PREFIX))
    {
      g_free (text);
      return NULL;
    }
  rest = strip_utf8 (text + strlen (AM_SEARCH_HASHTAG_PREFIX));
  g_free (text);
  if (*rest == '\0' || *rest == '#')
    {
      g_free (rest);
      return NULL;
    }
  for (const gchar *p = rest; *p != '\0'; p = g_utf8_next_char (p))
    if (is_space (g_utf8_get_char (p)))
      {
        g_free (rest);
        return NULL;
      }
  return rest;
}

gchar *
am_search_hashtag_query_from (const gchar *terms)
{
  return hashtag_from_text (terms);
}

gchar *
am_search_hashtag_query_from_strv (const gchar *const *terms)
{
  GString *joined;
  gchar *tag;

  if (terms == NULL)
    return NULL;
  joined = g_string_new (NULL);
  for (const gchar *const *t = terms; *t != NULL; t++)
    {
      if (joined->len > 0)
        g_string_append_c (joined, ' ');
      g_string_append (joined, *t);
    }
  tag = hashtag_from_text (joined->str);
  g_string_free (joined, TRUE);
  return tag;
}

/* The starter-pack text: whatever follows the % (stripped), which must not be empty. */
static gchar *
starter_pack_from_text (const gchar *terms)
{
  gchar *text;
  gchar *rest;

  if (terms == NULL || !g_utf8_validate (terms, -1, NULL))
    return NULL;
  text = strip_utf8 (terms);
  if (!g_str_has_prefix (text, AM_SEARCH_STARTER_PACK_PREFIX))
    {
      g_free (text);
      return NULL;
    }
  rest = strip_utf8 (text + strlen (AM_SEARCH_STARTER_PACK_PREFIX));
  g_free (text);
  if (*rest == '\0')
    {
      g_free (rest);
      return NULL;
    }
  return rest;
}

gchar *
am_search_starter_pack_query_from (const gchar *terms)
{
  return starter_pack_from_text (terms);
}

gchar *
am_search_starter_pack_query_from_strv (const gchar *const *terms)
{
  GString *joined;
  gchar *text;

  if (terms == NULL)
    return NULL;
  joined = g_string_new (NULL);
  for (const gchar *const *t = terms; *t != NULL; t++)
    {
      if (joined->len > 0)
        g_string_append_c (joined, ' ');
      g_string_append (joined, *t);
    }
  text = starter_pack_from_text (joined->str);
  g_string_free (joined, TRUE);
  return text;
}

/* The transport for the search host, set up as the atproto transport: https only for an
 * https base, at most five redirects, the response size limit, the deadline and the app's
 * user agent. */
static wf_xrpc_client *
transport_new (const gchar *base, const gchar *ca_file)
{
  wf_xrpc_client *client = wf_xrpc_client_new (base);

  if (client == NULL)
    return NULL;
  if (g_str_has_prefix (base, "https://"))
    wf_xrpc_client_set_https_only (client, 1);
  wf_xrpc_client_set_max_redirects (client, 5);
  wf_xrpc_client_set_max_response_bytes (client, AM_ATPROTO_MAX_JSON_BYTES);
  wf_xrpc_client_set_total_timeout_ms (client, HTTP_DEADLINE_MS);
  if (ca_file != NULL)
    wf_xrpc_client_set_ca_bundle (client, ca_file);
  wf_xrpc_client_set_user_agent (client, AM_ATPROTO_USER_AGENT);
  return client;
}

AmSearcher *
am_searcher_new (const gchar *search_url, const gchar *ca_file)
{
  AmSearcher *searcher = g_new0 (AmSearcher, 1);
  gsize len;

  searcher->search_url = g_strdup (search_url != NULL ? search_url : AM_SEARCH_DEFAULT_URL);
  len = strlen (searcher->search_url);
  while (len > 0 && searcher->search_url[len - 1] == '/')
    searcher->search_url[--len] = '\0';
  searcher->ca_file = g_strdup (ca_file);
  searcher->cache = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                           (GDestroyNotify) g_variant_unref);
  return searcher;
}

void
am_searcher_free (AmSearcher *searcher)
{
  if (searcher == NULL)
    return;
  g_hash_table_destroy (searcher->cache);
  g_free (searcher->search_url);
  g_free (searcher->ca_file);
  g_free (searcher);
}

static const gchar *
get_string_member (JsonObject *object, const gchar *name)
{
  JsonNode *node;

  if (!json_object_has_member (object, name))
    return NULL;
  node = json_object_get_member (object, name);
  if (!JSON_NODE_HOLDS_VALUE (node) || json_node_get_value_type (node) != G_TYPE_STRING)
    return NULL;
  return json_node_get_string (node);
}

/* An a{sv} actor with did and handle, and displayName if the actor has a string one. */
static GVariant *
actor_new (const gchar *did, const gchar *handle, const gchar *display_name)
{
  GVariantBuilder builder;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", "did", g_variant_new_string (did));
  g_variant_builder_add (&builder, "{sv}", "handle", g_variant_new_string (handle));
  if (display_name != NULL)
    g_variant_builder_add (&builder, "{sv}", "displayName", g_variant_new_string (display_name));
  return g_variant_builder_end (&builder);
}

/* Parse a searchActorsTypeahead body. Python's rule: an object with an "actors" array, and
 * an actor is kept only when its did and handle are strings. Anything else is no actors. */
static GPtrArray *
parse_actors (AmSearcher *searcher, const gchar *body, gsize len)
{
  GPtrArray *actors = g_ptr_array_new_with_free_func ((GDestroyNotify) g_variant_unref);
  JsonParser *parser = json_parser_new ();
  JsonNode *root;
  JsonArray *list;

  if (!json_parser_load_from_data (parser, body, (gssize) len, NULL))
    goto out;
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    goto out;
  if (!json_object_has_member (json_node_get_object (root), "actors"))
    goto out;
  if (json_node_get_node_type (json_object_get_member (json_node_get_object (root), "actors")) != JSON_NODE_ARRAY)
    goto out;
  list = json_node_get_array (json_object_get_member (json_node_get_object (root), "actors"));
  for (guint i = 0; i < json_array_get_length (list); i++)
    {
      JsonNode *node = json_array_get_element (list, i);
      JsonObject *object;
      const gchar *did;
      const gchar *handle;
      const gchar *display_name;
      GVariant *actor;

      if (!JSON_NODE_HOLDS_OBJECT (node))
        continue;
      object = json_node_get_object (node);
      did = get_string_member (object, "did");
      handle = get_string_member (object, "handle");
      if (did == NULL || handle == NULL)
        continue;
      display_name = get_string_member (object, "displayName");
      actor = actor_new (did, handle, display_name);
      g_hash_table_replace (searcher->cache, g_strdup (did), g_variant_ref (actor));
      g_ptr_array_add (actors, actor);
    }

out:
  g_object_unref (parser);
  return actors;
}

/* One GET of an NSID with the given parameters, through the search transport. Returns the
 * client, which the caller frees after reading res, or NULL with error set. *usable is TRUE
 * for a 2xx reply; any other reply leaves res to be freed but unread. */
static wf_xrpc_client *
xrpc_get (AmSearcher *searcher, const gchar *nsid, const wf_xrpc_param *params, size_t count,
          wf_response *res, gboolean *usable, GError **error)
{
  wf_xrpc_client *client;
  wf_status status;

  memset (res, 0, sizeof *res);
  *usable = FALSE;
  client = transport_new (searcher->search_url, searcher->ca_file);
  if (client == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "%s: no HTTP client", G_STRFUNC);
      return NULL;
    }

  status = wf_xrpc_query_params (client, nsid, params, count, res);
  *usable = status == WF_OK && res->status >= 200 && res->status < 300;
  return client;
}

/* A search NSID with q and limit (AM_SEARCH_LIMIT unless limit is given). See xrpc_get. */
static wf_xrpc_client *
search_get (AmSearcher *searcher, const gchar *nsid, const gchar *text, wf_response *res,
            gboolean *usable, GError **error)
{
  wf_xrpc_client *client;
  wf_xrpc_param params[2];
  gchar *limit;

  limit = g_strdup_printf ("%d", AM_SEARCH_LIMIT);
  params[0].name = "q";
  params[0].value = text;
  params[1].name = "limit";
  params[1].value = limit;

  client = xrpc_get (searcher, nsid, params, G_N_ELEMENTS (params), res, usable, error);
  g_free (limit);
  return client;
}

GPtrArray *
am_searcher_search (AmSearcher *searcher, const gchar *text, GError **error)
{
  wf_xrpc_client *client;
  wf_response res;
  gboolean usable;
  GPtrArray *actors;

  if (searcher == NULL || text == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "%s: no search text", G_STRFUNC);
      return NULL;
    }

  client = search_get (searcher, SEARCH_NSID, text, &res, &usable, error);
  if (client == NULL)
    return NULL;

  /* Python's Searcher.search returns [] on every ProfileError: offline, a refusal and an
   * unreadable reply all give no actors, not a failure. */
  if (usable)
    actors = parse_actors (searcher, res.body != NULL ? res.body : "", res.body != NULL ? res.body_len : 0);
  else
    actors = g_ptr_array_new_with_free_func ((GDestroyNotify) g_variant_unref);

  wf_response_free (&res);
  wf_xrpc_client_free (client);
  return actors;
}

/* A searchPosts body: an object with a "posts" array. A post is kept only when its uri and
 * author handle are strings; its text is "" when it has none. Anything else is no posts. */
static GPtrArray *
parse_posts (const gchar *body, gsize len)
{
  GPtrArray *posts = g_ptr_array_new_with_free_func ((GDestroyNotify) g_variant_unref);
  JsonParser *parser = json_parser_new ();
  JsonNode *root;
  JsonArray *list;

  if (!json_parser_load_from_data (parser, body, (gssize) len, NULL))
    goto out;
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    goto out;
  if (!json_object_has_member (json_node_get_object (root), "posts"))
    goto out;
  if (json_node_get_node_type (json_object_get_member (json_node_get_object (root), "posts")) != JSON_NODE_ARRAY)
    goto out;
  list = json_node_get_array (json_object_get_member (json_node_get_object (root), "posts"));
  for (guint i = 0; i < json_array_get_length (list); i++)
    {
      JsonNode *node = json_array_get_element (list, i);
      JsonObject *object;
      JsonObject *author;
      JsonObject *record = NULL;
      const gchar *uri;
      const gchar *handle;
      const gchar *text = NULL;
      GVariantBuilder builder;

      if (!JSON_NODE_HOLDS_OBJECT (node))
        continue;
      object = json_node_get_object (node);
      uri = get_string_member (object, "uri");
      if (uri == NULL || !json_object_has_member (object, "author") ||
          !JSON_NODE_HOLDS_OBJECT (json_object_get_member (object, "author")))
        continue;
      author = json_object_get_object_member (object, "author");
      handle = get_string_member (author, "handle");
      if (handle == NULL)
        continue;
      if (json_object_has_member (object, "record") && JSON_NODE_HOLDS_OBJECT (json_object_get_member (object, "record")))
        record = json_object_get_object_member (object, "record");
      if (record != NULL)
        text = get_string_member (record, "text");

      g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
      g_variant_builder_add (&builder, "{sv}", "uri", g_variant_new_string (uri));
      g_variant_builder_add (&builder, "{sv}", "handle", g_variant_new_string (handle));
      g_variant_builder_add (&builder, "{sv}", "text", g_variant_new_string (text != NULL ? text : ""));
      g_ptr_array_add (posts, g_variant_builder_end (&builder));
    }

out:
  g_object_unref (parser);
  return posts;
}

GPtrArray *
am_searcher_search_posts (AmSearcher *searcher, const gchar *tag, GError **error)
{
  wf_xrpc_client *client;
  wf_response res;
  gboolean usable;
  g_autofree gchar *q = NULL;
  GPtrArray *posts;

  if (searcher == NULL || tag == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "%s: no hashtag", G_STRFUNC);
      return NULL;
    }

  q = g_strconcat (AM_SEARCH_HASHTAG_PREFIX, tag, NULL);
  client = search_get (searcher, POSTS_NSID, q, &res, &usable, error);
  if (client == NULL)
    return NULL;

  /* As am_searcher_search: offline, a refusal and an unreadable reply give no posts. */
  if (usable)
    posts = parse_posts (res.body != NULL ? res.body : "", res.body != NULL ? res.body_len : 0);
  else
    posts = g_ptr_array_new_with_free_func ((GDestroyNotify) g_variant_unref);

  wf_response_free (&res);
  wf_xrpc_client_free (client);
  return posts;
}

/* The URIs of a skeleton body: an object with a "starterPacks" array, each an object whose
 * uri is a valid at:// URI (wf_syntax_aturi_parse). Anything else adds no URIs. At most
 * AM_SEARCH_STARTER_PACKS_MAX are added. */
static void
parse_skeleton_uris (const gchar *body, gsize len, GPtrArray *uris)
{
  JsonParser *parser = json_parser_new ();
  JsonNode *root;
  JsonArray *list;

  if (!json_parser_load_from_data (parser, body, (gssize) len, NULL))
    goto out;
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    goto out;
  if (!json_object_has_member (json_node_get_object (root), "starterPacks"))
    goto out;
  if (json_node_get_node_type (json_object_get_member (json_node_get_object (root), "starterPacks")) != JSON_NODE_ARRAY)
    goto out;
  list = json_node_get_array (json_object_get_member (json_node_get_object (root), "starterPacks"));
  for (guint i = 0; i < json_array_get_length (list) && uris->len < AM_SEARCH_STARTER_PACKS_MAX; i++)
    {
      JsonNode *node = json_array_get_element (list, i);
      const gchar *uri;
      wf_syntax_aturi parsed;

      if (!JSON_NODE_HOLDS_OBJECT (node))
        continue;
      uri = get_string_member (json_node_get_object (node), "uri");
      if (uri == NULL || !wf_syntax_aturi_parse (uri, &parsed))
        continue;
      wf_syntax_aturi_free (&parsed);
      g_ptr_array_add (uris, g_strdup (uri));
    }

out:
  g_object_unref (parser);
}

/* A getStarterPacks body: an object with a "starterPacks" array. A pack is kept only when its
 * uri and creator handle are strings; its name is "" when the record has none. Each kept pack
 * is appended to packs as an a{sv} with "uri", "handle" and "name". */
static void
parse_starter_packs (const gchar *body, gsize len, GPtrArray *packs)
{
  JsonParser *parser = json_parser_new ();
  JsonNode *root;
  JsonArray *list;

  if (!json_parser_load_from_data (parser, body, (gssize) len, NULL))
    goto out;
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    goto out;
  if (!json_object_has_member (json_node_get_object (root), "starterPacks"))
    goto out;
  if (json_node_get_node_type (json_object_get_member (json_node_get_object (root), "starterPacks")) != JSON_NODE_ARRAY)
    goto out;
  list = json_node_get_array (json_object_get_member (json_node_get_object (root), "starterPacks"));
  for (guint i = 0; i < json_array_get_length (list); i++)
    {
      JsonNode *node = json_array_get_element (list, i);
      JsonObject *object;
      JsonObject *creator;
      JsonObject *record = NULL;
      const gchar *uri;
      const gchar *handle;
      const gchar *name = NULL;
      GVariantBuilder builder;

      if (!JSON_NODE_HOLDS_OBJECT (node))
        continue;
      object = json_node_get_object (node);
      uri = get_string_member (object, "uri");
      if (uri == NULL || !json_object_has_member (object, "creator") ||
          !JSON_NODE_HOLDS_OBJECT (json_object_get_member (object, "creator")))
        continue;
      creator = json_object_get_object_member (object, "creator");
      handle = get_string_member (creator, "handle");
      if (handle == NULL)
        continue;
      if (json_object_has_member (object, "record") && JSON_NODE_HOLDS_OBJECT (json_object_get_member (object, "record")))
        record = json_object_get_object_member (object, "record");
      if (record != NULL)
        name = get_string_member (record, "name");

      g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
      g_variant_builder_add (&builder, "{sv}", "uri", g_variant_new_string (uri));
      g_variant_builder_add (&builder, "{sv}", "handle", g_variant_new_string (handle));
      g_variant_builder_add (&builder, "{sv}", "name", g_variant_new_string (name != NULL ? name : ""));
      g_ptr_array_add (packs, g_variant_builder_end (&builder));
    }

out:
  g_object_unref (parser);
}

GPtrArray *
am_searcher_search_starter_packs (AmSearcher *searcher, const gchar *text, GError **error)
{
  wf_xrpc_client *client;
  wf_response res;
  gboolean usable;
  g_autoptr (GPtrArray) uris = g_ptr_array_new_with_free_func (g_free);
  g_autofree gchar *limit = NULL;
  wf_xrpc_param params[2];
  GPtrArray *packs;

  if (searcher == NULL || text == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "%s: no starter-pack text", G_STRFUNC);
      return NULL;
    }

  /* Step 1: the skeleton, which gives the URIs of the matching packs. */
  limit = g_strdup_printf ("%d", AM_SEARCH_STARTER_PACKS_MAX);
  params[0].name = "q";
  params[0].value = text;
  params[1].name = "limit";
  params[1].value = limit;
  client = xrpc_get (searcher, SKELETON_NSID, params, G_N_ELEMENTS (params), &res, &usable, error);
  if (client == NULL)
    return NULL;
  if (usable)
    parse_skeleton_uris (res.body != NULL ? res.body : "", res.body != NULL ? res.body_len : 0, uris);
  wf_response_free (&res);
  wf_xrpc_client_free (client);

  /* Step 2: the packs themselves, AM_SEARCH_STARTER_PACK_BATCH URIs a request. As the
   * typeahead, a batch that is refused or unreadable gives no packs and no error. */
  packs = g_ptr_array_new_with_free_func ((GDestroyNotify) g_variant_unref);
  for (guint start = 0; start < uris->len; start += AM_SEARCH_STARTER_PACK_BATCH)
    {
      guint n = MIN (AM_SEARCH_STARTER_PACK_BATCH, uris->len - start);
      g_autofree wf_xrpc_param *uri_params = g_new0 (wf_xrpc_param, n);

      for (guint i = 0; i < n; i++)
        {
          uri_params[i].name = "uris";
          uri_params[i].value = g_ptr_array_index (uris, start + i);
        }
      client = xrpc_get (searcher, STARTER_PACKS_NSID, uri_params, n, &res, &usable, error);
      if (client == NULL)
        {
          g_ptr_array_unref (packs);
          return NULL;
        }
      if (usable)
        parse_starter_packs (res.body != NULL ? res.body : "", res.body != NULL ? res.body_len : 0, packs);
      wf_response_free (&res);
      wf_xrpc_client_free (client);
    }
  return packs;
}

GVariant *
am_searcher_lookup (AmSearcher *searcher, const gchar *did)
{
  if (searcher == NULL || did == NULL)
    return NULL;
  return g_hash_table_lookup (searcher->cache, did);
}

static const gchar *
actor_string (GVariant *actor, const gchar *key)
{
  const gchar *value = NULL;

  if (actor == NULL || !g_variant_lookup (actor, key, "&s", &value))
    return NULL;
  return value;
}

/* Python's title(): the stripped display name, else "@handle". */
gchar *
am_search_actor_title (GVariant *actor)
{
  const gchar *handle = actor_string (actor, "handle");
  const gchar *name = actor_string (actor, "displayName");
  gchar *stripped;
  gchar *title;

  if (handle == NULL)
    return NULL;
  if (name != NULL && g_utf8_validate (name, -1, NULL))
    {
      stripped = strip_utf8 (name);
      if (*stripped != '\0')
        return stripped;
      g_free (stripped);
    }
  title = g_strconcat ("@", handle, NULL);
  return title;
}

/* Python's subtitle(): the handle, or the DID when the title already is the handle. */
gchar *
am_search_actor_subtitle (GVariant *actor)
{
  const gchar *did = actor_string (actor, "did");
  const gchar *handle = actor_string (actor, "handle");
  gchar *title;
  gchar *handle_text;
  gchar *result;

  if (did == NULL || handle == NULL)
    return NULL;
  handle_text = g_strconcat ("@", handle, NULL);
  title = am_search_actor_title (actor);
  result = g_strdup (g_strcmp0 (title, handle_text) == 0 ? did : handle_text);
  g_free (title);
  g_free (handle_text);
  return result;
}

const gchar *
am_search_gnome_xml (void)
{
  return "<node>\n"
         "  <interface name=\"org.gnome.Shell.SearchProvider2\">\n"
         "    <method name=\"GetInitialResultSet\"><arg type=\"as\" direction=\"in\"/><arg type=\"as\" direction=\"out\"/></method>\n"
         "    <method name=\"GetSubsearchResultSet\"><arg type=\"as\" direction=\"in\"/><arg type=\"as\" direction=\"in\"/><arg type=\"as\" direction=\"out\"/></method>\n"
         "    <method name=\"GetResultMetas\"><arg type=\"as\" direction=\"in\"/><arg type=\"aa{sv}\" direction=\"out\"/></method>\n"
         "    <method name=\"ActivateResult\"><arg type=\"s\" direction=\"in\"/><arg type=\"as\" direction=\"in\"/><arg type=\"u\" direction=\"in\"/></method>\n"
         "    <method name=\"LaunchSearch\"><arg type=\"as\" direction=\"in\"/><arg type=\"u\" direction=\"in\"/></method>\n"
         "  </interface>\n"
         "</node>";
}

const gchar *
am_search_krunner_xml (void)
{
  return "<node>\n"
         "  <interface name=\"org.kde.krunner1\">\n"
         "    <method name=\"Actions\"><arg type=\"a(sss)\" direction=\"out\"/></method>\n"
         "    <method name=\"Match\"><arg type=\"s\" direction=\"in\"/><arg type=\"a(sssida{sv})\" direction=\"out\"/></method>\n"
         "    <method name=\"Run\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/></method>\n"
         "  </interface>\n"
         "</node>";
}
