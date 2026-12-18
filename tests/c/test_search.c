/* Tests for the C search module (src/search.c), ported from the Python desktop tests
 * (class Search). The AppView is a local fake on 127.0.0.1 (am-fake-server), never
 * the public one. The D-Bus cases need the private bus (tests/c/private-bus.sh) and
 * skip without it. */
#include <string.h>
#include <glib.h>
#include <gio/gio.h>

#include "search.h"
#include "am-fake-server.h"

#define DID "did:plc:aaaaaaaaaaaaaaaaaaaaaaaa"
#define SEARCH_PATH "/xrpc/app.bsky.actor.searchActorsTypeahead"
#define SKELETON_PATH "/xrpc/app.bsky.unspecced.searchStarterPacksSkeleton"
#define HYDRATE_PATH "/xrpc/app.bsky.graph.getStarterPacks"

/* A realistic AppView reply: labels, viewer and null fields, plus two entries that
 * must be dropped (a non-object, and an actor with no handle). */
#define TYPEAHEAD_JSON "{\"actors\":[" \
  "{\"did\":\"" DID "\",\"handle\":\"alice.test\",\"displayName\":\" Alice \"," \
  "\"avatar\":null,\"labels\":[],\"viewer\":{},\"associated\":{\"chat\":null}}," \
  "3," \
  "{\"did\":\"did:plc:bbbbbbbbbbbbbbbbbbbbbbbb\",\"displayName\":\"No handle\"}]}"

/* Python's Searcher keeps the query before the request, so the request count is the
 * test's proof that nothing was sent. */
static AmSearcher *
searcher_for (AmFakeServer *server)
{
  gchar *url = am_fake_server_url (server);
  AmSearcher *searcher = am_searcher_new (url, NULL);

  g_free (url);
  return searcher;
}

static void
test_query_from_python_cases (void)
{
  g_autofree gchar *q = NULL;

  q = am_search_query_from ("holiday photos");
  g_assert_null (q);
  g_clear_pointer (&q, g_free);

  q = am_search_query_from ("@a");
  g_assert_null (q);
  g_clear_pointer (&q, g_free);

  q = am_search_query_from ("@alice smith");
  g_assert_cmpstr (q, ==, "alice smith");
  g_clear_pointer (&q, g_free);

  q = am_search_query_from ("@ bob");
  g_assert_cmpstr (q, ==, "bob");
}

static void
test_query_from_list_form (void)
{
  const gchar *alice[] = { "@alice", "smith", NULL };
  const gchar *holiday[] = { "holiday", "photos", NULL };
  const gchar *none[] = { NULL };
  gchar *q;

  q = am_search_query_from_strv (alice);
  g_assert_cmpstr (q, ==, "alice smith");
  g_free (q);

  q = am_search_query_from_strv (holiday);
  g_assert_null (q);

  q = am_search_query_from_strv (none);
  g_assert_null (q);

  g_assert_null (am_search_query_from_strv (NULL));
}

/* Characters, not bytes, decide the minimum: "é" is one character, so "@é" is too short
 * even though it is two bytes. Python's str.strip removes Unicode whitespace. */
static void
test_query_from_characters_and_whitespace (void)
{
  gchar *q;

  q = am_search_query_from ("@\xc3\xa9");
  g_assert_null (q);

  q = am_search_query_from ("@\xc3\xa9\xc3\xa9");
  g_assert_cmpstr (q, ==, "\xc3\xa9\xc3\xa9");
  g_free (q);

  q = am_search_query_from ("\t@bob\n");
  g_assert_cmpstr (q, ==, "bob");
  g_free (q);

  q = am_search_query_from ("@\xc2\xa0" "bob");          /* no-break space */
  g_assert_cmpstr (q, ==, "bob");
  g_free (q);

  q = am_search_query_from ("@\xe2\x80\x83" "bob");      /* em space */
  g_assert_cmpstr (q, ==, "bob");
  g_free (q);
}

static void
test_query_from_rejects_bad_input (void)
{
  g_assert_null (am_search_query_from (NULL));
  g_assert_null (am_search_query_from (""));
  g_assert_null (am_search_query_from ("a@bob"));
  g_assert_null (am_search_query_from ("@\xff\xfe"));
}

static void
test_search_request_and_filter (void)
{
  AmFakeServer *server = am_fake_server_new (NULL, NULL);
  AmSearcher *searcher = searcher_for (server);
  GPtrArray *actors;
  GVariant *actor;
  GError *error = NULL;
  const AmFakeRequest *request;
  g_autofree gchar *title = NULL;
  g_autofree gchar *subtitle = NULL;

  am_fake_server_queue (server, 200, NULL, TYPEAHEAD_JSON);
  actors = am_searcher_search (searcher, "alice smith", &error);
  g_assert_no_error (error);

  /* The query is sent as the AppView expects: q, then limit 8. */
  g_assert_cmpuint (am_fake_server_count (server), ==, 1);
  request = am_fake_server_request (server, 0);
  g_assert_cmpstr (request->method, ==, "GET");
  g_assert_cmpstr (request->target, ==, SEARCH_PATH "?q=alice%20smith&limit=8");

  g_assert_cmpuint (actors->len, ==, 1);
  actor = g_ptr_array_index (actors, 0);
  title = am_search_actor_title (actor);
  g_assert_cmpstr (title, ==, "Alice");
  subtitle = am_search_actor_subtitle (actor);
  g_assert_cmpstr (subtitle, ==, "@alice.test");

  g_assert_nonnull (am_searcher_lookup (searcher, DID));
  g_assert_null (am_searcher_lookup (searcher, "did:plc:bbbbbbbbbbbbbbbbbbbbbbbb"));

  g_ptr_array_unref (actors);
  am_searcher_free (searcher);
  am_fake_server_free (server);
}

/* Python's test_search_offline_is_empty and the refusal cases: every ProfileError gives
 * no actors and no error. */
static void
test_search_failures_are_empty (void)
{
  AmFakeServer *server = am_fake_server_new (NULL, NULL);
  AmSearcher *searcher = searcher_for (server);
  GError *error = NULL;
  GPtrArray *actors;

  am_fake_server_queue (server, 500, NULL, "{\"error\":\"InternalServerError\"}");
  actors = am_searcher_search (searcher, "ali", &error);
  g_assert_no_error (error);
  g_assert_cmpuint (actors->len, ==, 0);
  g_ptr_array_unref (actors);

  am_fake_server_queue (server, 400, NULL, "{\"error\":\"InvalidRequest\",\"message\":\"no\"}");
  actors = am_searcher_search (searcher, "ali", &error);
  g_assert_no_error (error);
  g_assert_cmpuint (actors->len, ==, 0);
  g_ptr_array_unref (actors);

  am_fake_server_queue (server, 200, NULL, "not json");
  actors = am_searcher_search (searcher, "ali", &error);
  g_assert_no_error (error);
  g_assert_cmpuint (actors->len, ==, 0);
  g_ptr_array_unref (actors);

  am_fake_server_queue (server, 200, NULL, "[]");
  actors = am_searcher_search (searcher, "ali", &error);
  g_assert_no_error (error);
  g_assert_cmpuint (actors->len, ==, 0);
  g_ptr_array_unref (actors);

  am_fake_server_queue (server, 200, NULL, "{\"actors\":{\"did\":\"" DID "\"}}");
  actors = am_searcher_search (searcher, "ali", &error);
  g_assert_no_error (error);
  g_assert_cmpuint (actors->len, ==, 0);
  g_ptr_array_unref (actors);

  am_searcher_free (searcher);
  am_fake_server_free (server);

  /* Nothing listens on the port any more: the connection is refused. */
  {
    AmFakeServer *gone = am_fake_server_new (NULL, NULL);
    gchar *url = am_fake_server_url (gone);

    am_fake_server_free (gone);
    searcher = am_searcher_new (url, NULL);
    g_free (url);
    actors = am_searcher_search (searcher, "ali", &error);
    g_assert_no_error (error);
    g_assert_cmpuint (actors->len, ==, 0);
    g_ptr_array_unref (actors);
    am_searcher_free (searcher);
  }
}

/* Searching needs text. Nothing is sent for NULL, so an unmarked query can never reach
 * the network through this module. */
static void
test_search_null_text_sends_nothing (void)
{
  AmFakeServer *server = am_fake_server_new (NULL, NULL);
  AmSearcher *searcher = searcher_for (server);
  GError *error = NULL;

  g_assert_null (am_searcher_search (searcher, NULL, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
  g_assert_cmpuint (am_fake_server_count (server), ==, 0);

  am_searcher_free (searcher);
  am_fake_server_free (server);
}

#define POSTS_PATH "/xrpc/app.bsky.feed.searchPosts"

/* A searchPosts reply: one full post, one with no text, and two that must be dropped (no
 * author, and an author with no handle). */
#define POSTS_JSON "{\"posts\":[" \
  "{\"uri\":\"at://" DID "/app.bsky.feed.post/3kaaaaaaaaaaa\",\"cid\":\"bafyreiabc\"," \
  "\"author\":{\"did\":\"" DID "\",\"handle\":\"alice.test\"}," \
  "\"record\":{\"$type\":\"app.bsky.feed.post\",\"text\":\" Rust #rust \"}}," \
  "{\"uri\":\"at://" DID "/app.bsky.feed.post/3kbbbbbbbbbbb\"," \
  "\"author\":{\"did\":\"" DID "\",\"handle\":\"bob.test\"},\"record\":{}}," \
  "{\"uri\":\"at://" DID "/app.bsky.feed.post/3kcccccccccccc\"}," \
  "{\"uri\":\"at://" DID "/app.bsky.feed.post/3kdddddddddddd\",\"author\":{\"did\":\"" DID "\"}}]}"

/* Hashtag terms: one word after the #. Anything else is not a hashtag search. */
static void
test_hashtag_query_from (void)
{
  gchar *tag;

  tag = am_search_hashtag_query_from ("#rust");
  g_assert_cmpstr (tag, ==, "rust");
  g_free (tag);

  tag = am_search_hashtag_query_from ("  #  rust\t");
  g_assert_cmpstr (tag, ==, "rust");
  g_free (tag);

  tag = am_search_hashtag_query_from ("#Ünïcode");
  g_assert_cmpstr (tag, ==, "Ünïcode");
  g_free (tag);

  g_assert_null (am_search_hashtag_query_from (NULL));
  g_assert_null (am_search_hashtag_query_from (""));
  g_assert_null (am_search_hashtag_query_from ("#"));
  g_assert_null (am_search_hashtag_query_from ("#   "));
  g_assert_null (am_search_hashtag_query_from ("##rust"));
  g_assert_null (am_search_hashtag_query_from ("#rust lang"));
  g_assert_null (am_search_hashtag_query_from ("rust"));
  g_assert_null (am_search_hashtag_query_from ("@rust"));
  g_assert_null (am_search_hashtag_query_from ("\xff#rust"));
}

/* Only @ text reaches the typeahead and only # text reaches searchPosts; neither gate ever
 * accepts the other's prefix, and unprefixed text reaches neither. */
static void
test_unprefixed_queries_are_never_sent (void)
{
  static const gchar *const unprefixed[] = { "rust", "alice", "tag rust", "a#b", "#", "", "  ", "a%b", "%" };
  AmFakeServer *server = am_fake_server_new (NULL, NULL);
  AmSearcher *searcher = searcher_for (server);

  for (gsize i = 0; i < G_N_ELEMENTS (unprefixed); i++)
    {
      g_autofree gchar *mention = am_search_query_from (unprefixed[i]);
      g_autofree gchar *tag = am_search_hashtag_query_from (unprefixed[i]);
      g_autofree gchar *pack = am_search_starter_pack_query_from (unprefixed[i]);

      g_assert_null (mention);
      g_assert_null (tag);
      g_assert_null (pack);
    }
  g_assert_null (am_search_query_from ("#rust"));
  g_assert_null (am_search_query_from ("%rust"));
  g_assert_null (am_search_query_from_strv ((const gchar *const[]) { "#rust", NULL }));
  g_assert_null (am_search_query_from_strv ((const gchar *const[]) { "%rust", NULL }));
  g_assert_null (am_search_hashtag_query_from ("@rust"));
  g_assert_null (am_search_hashtag_query_from ("%rust"));
  g_assert_null (am_search_hashtag_query_from_strv ((const gchar *const[]) { "@rust", NULL }));
  g_assert_null (am_search_starter_pack_query_from ("@rust"));
  g_assert_null (am_search_starter_pack_query_from ("#rust"));
  g_assert_null (am_search_starter_pack_query_from_strv ((const gchar *const[]) { "#rust", NULL }));

  /* Nothing passed the gates, so nothing was sent. */
  g_assert_cmpuint (am_fake_server_count (server), ==, 0);

  /* A % query is the one that reaches the skeleton endpoint, and only as q. */
  am_fake_server_queue (server, 200, NULL, "{\"starterPacks\":[]}");
  {
    g_autoptr (GPtrArray) packs = NULL;
    g_autofree gchar *text = am_search_starter_pack_query_from ("%rust");
    GError *error = NULL;

    packs = am_searcher_search_starter_packs (searcher, text, &error);
    g_assert_no_error (error);
    g_assert_cmpuint (packs->len, ==, 0);
    g_assert_cmpuint (am_fake_server_count (server), ==, 1);
    g_assert_cmpstr (am_fake_server_request (server, 0)->target, ==, SKELETON_PATH "?q=rust&limit=10");
  }

  am_searcher_free (searcher);
  am_fake_server_free (server);
}

/* The hashtag request goes to searchPosts as "#tag", and only posts with a uri and an
 * author handle are kept. */
static void
test_search_posts_request_and_filter (void)
{
  AmFakeServer *server = am_fake_server_new (NULL, NULL);
  AmSearcher *searcher = searcher_for (server);
  GPtrArray *posts;
  GVariant *post;
  GError *error = NULL;
  const AmFakeRequest *request;
  const gchar *value = NULL;

  am_fake_server_queue (server, 200, NULL, POSTS_JSON);
  posts = am_searcher_search_posts (searcher, "rust", &error);
  g_assert_no_error (error);

  g_assert_cmpuint (am_fake_server_count (server), ==, 1);
  request = am_fake_server_request (server, 0);
  g_assert_cmpstr (request->method, ==, "GET");
  g_assert_cmpstr (request->target, ==, POSTS_PATH "?q=%23rust&limit=8");

  g_assert_cmpuint (posts->len, ==, 2);
  post = g_ptr_array_index (posts, 0);
  g_assert_true (g_variant_lookup (post, "uri", "&s", &value));
  g_assert_cmpstr (value, ==, "at://" DID "/app.bsky.feed.post/3kaaaaaaaaaaa");
  g_assert_true (g_variant_lookup (post, "handle", "&s", &value));
  g_assert_cmpstr (value, ==, "alice.test");
  g_assert_true (g_variant_lookup (post, "text", "&s", &value));
  g_assert_cmpstr (value, ==, " Rust #rust ");

  post = g_ptr_array_index (posts, 1);
  g_assert_true (g_variant_lookup (post, "text", "&s", &value));
  g_assert_cmpstr (value, ==, "");

  /* Hashtag posts are not kept as actors. */
  g_assert_null (am_searcher_lookup (searcher, DID));

  g_ptr_array_unref (posts);
  am_searcher_free (searcher);
  am_fake_server_free (server);
}

/* As the typeahead: offline, a refusal and an unreadable reply are no posts and no error. */
static void
test_search_posts_failures_are_empty (void)
{
  AmFakeServer *server = am_fake_server_new (NULL, NULL);
  AmSearcher *searcher = searcher_for (server);
  GError *error = NULL;
  GPtrArray *posts;

  am_fake_server_queue (server, 500, NULL, "{\"error\":\"InternalServerError\"}");
  posts = am_searcher_search_posts (searcher, "rust", &error);
  g_assert_no_error (error);
  g_assert_cmpuint (posts->len, ==, 0);
  g_ptr_array_unref (posts);

  am_fake_server_queue (server, 200, NULL, "not json");
  posts = am_searcher_search_posts (searcher, "rust", &error);
  g_assert_no_error (error);
  g_assert_cmpuint (posts->len, ==, 0);
  g_ptr_array_unref (posts);

  am_fake_server_queue (server, 200, NULL, "{\"posts\":{\"uri\":\"x\"}}");
  posts = am_searcher_search_posts (searcher, "rust", &error);
  g_assert_no_error (error);
  g_assert_cmpuint (posts->len, ==, 0);
  g_ptr_array_unref (posts);

  am_searcher_free (searcher);
  am_fake_server_free (server);
}

static void
test_search_posts_null_tag_sends_nothing (void)
{
  AmFakeServer *server = am_fake_server_new (NULL, NULL);
  AmSearcher *searcher = searcher_for (server);
  GError *error = NULL;

  g_assert_null (am_searcher_search_posts (searcher, NULL, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
  g_assert_cmpuint (am_fake_server_count (server), ==, 0);

  am_searcher_free (searcher);
  am_fake_server_free (server);
}

static guint
count_substr (const gchar *text, const gchar *needle)
{
  guint n = 0;

  for (const gchar *p = strstr (text, needle); p != NULL; p = strstr (p + strlen (needle), needle))
    n++;
  return n;
}

/* Starter-pack terms: % then the query. An empty query, or any other prefix, is not one. */
static void
test_starter_pack_query_from (void)
{
  const gchar *rust[] = { "%rust", "lang", NULL };
  const gchar *none[] = { "%", NULL };
  gchar *text;

  text = am_search_starter_pack_query_from ("%rust");
  g_assert_cmpstr (text, ==, "rust");
  g_free (text);

  text = am_search_starter_pack_query_from ("  %  rust lang\t");
  g_assert_cmpstr (text, ==, "rust lang");
  g_free (text);

  text = am_search_starter_pack_query_from_strv (rust);
  g_assert_cmpstr (text, ==, "rust lang");
  g_free (text);

  g_assert_null (am_search_starter_pack_query_from_strv (none));
  g_assert_null (am_search_starter_pack_query_from_strv (NULL));
  g_assert_null (am_search_starter_pack_query_from (NULL));
  g_assert_null (am_search_starter_pack_query_from (""));
  g_assert_null (am_search_starter_pack_query_from ("%"));
  g_assert_null (am_search_starter_pack_query_from ("%   "));
  g_assert_null (am_search_starter_pack_query_from ("rust"));
  g_assert_null (am_search_starter_pack_query_from ("@rust"));
  g_assert_null (am_search_starter_pack_query_from ("#rust"));
  g_assert_null (am_search_starter_pack_query_from ("rust%"));
  g_assert_null (am_search_starter_pack_query_from ("\xff%rust"));
}

#define STARTER_PACK_URI_A "at://" DID "/app.bsky.graph.starterpack/3kaaaaaaaaaaa"
#define STARTER_PACK_URI_B "at://" DID "/app.bsky.graph.starterpack/3kbbbbbbbbbbb"

/* A skeleton: URIs only, with an entry that is not an at:// URI and one that is not an object. */
#define SKELETON_JSON "{\"starterPacks\":[{\"uri\":\"" STARTER_PACK_URI_A "\"}," \
  "{\"uri\":\"not a uri\"},4,{\"uri\":\"" STARTER_PACK_URI_B "\"}]}"

/* The hydrated packs: the second has no name, so it is "". */
#define HYDRATE_JSON "{\"starterPacks\":[" \
  "{\"uri\":\"" STARTER_PACK_URI_A "\",\"cid\":\"bafyreiabc\",\"record\":{\"name\":\"Rust starter\"}," \
  "\"creator\":{\"did\":\"" DID "\",\"handle\":\"alice.test\"}}," \
  "{\"uri\":\"" STARTER_PACK_URI_B "\",\"cid\":\"bafyreidef\",\"record\":{}," \
  "\"creator\":{\"did\":\"" DID "\",\"handle\":\"bob.test\"}}]}"

/* A % query sends the skeleton first (q, limit 10), then one hydrate request with the URIs. */
static void
test_starter_packs_request_and_hydrate (void)
{
  AmFakeServer *server = am_fake_server_new (NULL, NULL);
  AmSearcher *searcher = searcher_for (server);
  GPtrArray *packs;
  GVariant *pack;
  GError *error = NULL;
  const AmFakeRequest *request;
  const gchar *value = NULL;

  am_fake_server_queue (server, 200, NULL, SKELETON_JSON);
  am_fake_server_queue (server, 200, NULL, HYDRATE_JSON);
  packs = am_searcher_search_starter_packs (searcher, "rust", &error);
  g_assert_no_error (error);

  g_assert_cmpuint (am_fake_server_count (server), ==, 2);
  request = am_fake_server_request (server, 0);
  g_assert_cmpstr (request->method, ==, "GET");
  g_assert_cmpstr (request->target, ==, SKELETON_PATH "?q=rust&limit=10");
  request = am_fake_server_request (server, 1);
  g_assert_cmpstr (request->method, ==, "GET");
  g_assert_true (g_str_has_prefix (request->target, HYDRATE_PATH "?"));
  /* Both URIs go in one hydrate request, as repeated uris parameters. */
  g_assert_cmpuint (count_substr (request->target, "uris="), ==, 2);

  /* The invalid and non-object entries are dropped before hydration; the packs keep the skeleton's order. */
  g_assert_cmpuint (packs->len, ==, 2);
  pack = g_ptr_array_index (packs, 0);
  g_assert_true (g_variant_lookup (pack, "uri", "&s", &value));
  g_assert_cmpstr (value, ==, STARTER_PACK_URI_A);
  g_assert_true (g_variant_lookup (pack, "handle", "&s", &value));
  g_assert_cmpstr (value, ==, "alice.test");
  g_assert_true (g_variant_lookup (pack, "name", "&s", &value));
  g_assert_cmpstr (value, ==, "Rust starter");

  pack = g_ptr_array_index (packs, 1);
  g_assert_true (g_variant_lookup (pack, "name", "&s", &value));
  g_assert_cmpstr (value, ==, "");

  /* Starter packs are not kept as actors or posts. */
  g_assert_null (am_searcher_lookup (searcher, DID));

  g_ptr_array_unref (packs);
  am_searcher_free (searcher);
  am_fake_server_free (server);
}

/* A refused or unreadable skeleton sends no hydrate request; a refused hydrate gives no packs.
 * Neither is an error. */
static void
test_starter_packs_failures_are_empty (void)
{
  AmFakeServer *server = am_fake_server_new (NULL, NULL);
  AmSearcher *searcher = searcher_for (server);
  GError *error = NULL;
  GPtrArray *packs;

  am_fake_server_queue (server, 500, NULL, "{\"error\":\"InternalServerError\"}");
  packs = am_searcher_search_starter_packs (searcher, "rust", &error);
  g_assert_no_error (error);
  g_assert_cmpuint (packs->len, ==, 0);
  g_ptr_array_unref (packs);
  g_assert_cmpuint (am_fake_server_count (server), ==, 1);

  am_fake_server_queue (server, 200, NULL, SKELETON_JSON);
  am_fake_server_queue (server, 500, NULL, "{\"error\":\"InternalServerError\"}");
  packs = am_searcher_search_starter_packs (searcher, "rust", &error);
  g_assert_no_error (error);
  g_assert_cmpuint (packs->len, ==, 0);
  g_ptr_array_unref (packs);
  g_assert_cmpuint (am_fake_server_count (server), ==, 3);

  am_fake_server_queue (server, 200, NULL, "{\"starterPacks\":\"nope\"}");
  packs = am_searcher_search_starter_packs (searcher, "rust", &error);
  g_assert_no_error (error);
  g_assert_cmpuint (packs->len, ==, 0);
  g_ptr_array_unref (packs);

  am_searcher_free (searcher);
  am_fake_server_free (server);
}

/* NULL text is AM_ERROR_INVALID_INPUT and sends nothing. */
static void
test_starter_packs_null_text_sends_nothing (void)
{
  AmFakeServer *server = am_fake_server_new (NULL, NULL);
  AmSearcher *searcher = searcher_for (server);
  GError *error = NULL;
  GPtrArray *packs;

  packs = am_searcher_search_starter_packs (searcher, NULL, &error);
  g_assert_null (packs);
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
  g_assert_cmpuint (am_fake_server_count (server), ==, 0);

  am_searcher_free (searcher);
  am_fake_server_free (server);
}

static void
test_title_and_subtitle (void)
{
  GVariant *plain;
  GVariant *same_as_handle;
  GVariant *blank_name;
  GVariant *no_handle;
  gchar *text;

  plain = g_variant_new_parsed ("@a{sv} {'did': <'" DID "'>, 'handle': <'a.test'>, 'displayName': <'Alice'>}");
  text = am_search_actor_title (plain);
  g_assert_cmpstr (text, ==, "Alice");
  g_free (text);
  text = am_search_actor_subtitle (plain);
  g_assert_cmpstr (text, ==, "@a.test");
  g_free (text);

  /* A display name equal to the handle: the subtitle is the DID instead. */
  same_as_handle = g_variant_new_parsed ("@a{sv} {'did': <'" DID "'>, 'handle': <'alice.test'>, 'displayName': <'@alice.test'>}");
  text = am_search_actor_subtitle (same_as_handle);
  g_assert_cmpstr (text, ==, DID);
  g_free (text);

  /* A blank display name falls back to the handle. */
  blank_name = g_variant_new_parsed ("@a{sv} {'did': <'" DID "'>, 'handle': <'b.test'>, 'displayName': <'   '>}");
  text = am_search_actor_title (blank_name);
  g_assert_cmpstr (text, ==, "@b.test");
  g_free (text);

  no_handle = g_variant_new_parsed ("@a{sv} {'did': <'" DID "'>}");
  g_assert_null (am_search_actor_title (no_handle));
  g_assert_null (am_search_actor_subtitle (no_handle));

  g_variant_unref (plain);
  g_variant_unref (same_as_handle);
  g_variant_unref (blank_name);
  g_variant_unref (no_handle);
}

static void
test_introspection_names (void)
{
  GDBusNodeInfo *gnome = g_dbus_node_info_new_for_xml (am_search_gnome_xml (), NULL);
  GDBusNodeInfo *krunner = g_dbus_node_info_new_for_xml (am_search_krunner_xml (), NULL);
  GDBusInterfaceInfo *iface;

  g_assert_nonnull (gnome);
  g_assert_nonnull (krunner);
  iface = g_dbus_node_info_lookup_interface (gnome, "org.gnome.Shell.SearchProvider2");
  g_assert_nonnull (iface);
  g_assert_nonnull (g_dbus_interface_info_lookup_method (iface, "GetInitialResultSet"));
  g_assert_nonnull (g_dbus_interface_info_lookup_method (iface, "LaunchSearch"));
  iface = g_dbus_node_info_lookup_interface (krunner, "org.kde.krunner1");
  g_assert_nonnull (iface);
  g_assert_nonnull (g_dbus_interface_info_lookup_method (iface, "Match"));
  g_assert_nonnull (g_dbus_interface_info_lookup_method (iface, "Run"));
  g_dbus_node_info_unref (gnome);
  g_dbus_node_info_unref (krunner);
}

/* The two D-Bus interfaces on the private bus. The handlers are test code: they call only
 * the public search API, as the daemon will, and the fake's request count is the evidence.
 * Calls go out asynchronously and the test pumps the main loop, because the handlers run
 * on this thread's main context. */
typedef struct
{
  AmSearcher *searcher;
  guint gnome_calls;
  guint krunner_calls;
} Exports;

static void
handle_gnome (GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
              const gchar *method, GVariant *params, GDBusMethodInvocation *invocation, gpointer data)
{
  Exports *exports = data;
  g_autoptr (GPtrArray) dids = g_ptr_array_new ();
  g_auto (GStrv) terms = NULL;
  g_autofree gchar *q = NULL;

  (void) conn; (void) sender; (void) path; (void) iface;
  g_assert_cmpstr (method, ==, "GetInitialResultSet");
  exports->gnome_calls++;
  g_variant_get (params, "(^as)", &terms);
  q = am_search_query_from_strv ((const gchar * const *) terms);
  if (q != NULL)
    {
      GError *error = NULL;
      g_autoptr (GPtrArray) actors = am_searcher_search (exports->searcher, q, &error);

      g_assert_no_error (error);
      for (guint i = 0; i < actors->len; i++)
        g_ptr_array_add (dids, (gpointer) DID);
    }
  g_ptr_array_add (dids, NULL);
  g_dbus_method_invocation_return_value (invocation,
    g_variant_new ("(^as)", (const gchar * const *) dids->pdata));
}

static void
handle_krunner (GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface,
                const gchar *method, GVariant *params, GDBusMethodInvocation *invocation, gpointer data)
{
  Exports *exports = data;
  const gchar *text = NULL;
  g_autofree gchar *q = NULL;

  (void) conn; (void) sender; (void) path; (void) iface;
  g_assert_cmpstr (method, ==, "Match");
  exports->krunner_calls++;
  g_variant_get (params, "(&s)", &text);
  q = am_search_query_from (text);
  if (q != NULL)
    {
      GError *error = NULL;
      g_autoptr (GPtrArray) actors = am_searcher_search (exports->searcher, q, &error);

      g_assert_no_error (error);
    }
  g_dbus_method_invocation_return_value (invocation,
    g_variant_new ("(@a(sssida{sv}))",
                   g_variant_new_array (G_VARIANT_TYPE ("(sssida{sv})"), NULL, 0)));
}

typedef struct
{
  GMainLoop *loop;
  GVariant *reply;
  GError *error;
} Pending;

static void
call_done (GObject *source, GAsyncResult *result, gpointer data)
{
  Pending *pending = data;

  pending->reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &pending->error);
  g_main_loop_quit (pending->loop);
}

/* One call on the bus, pumped to completion on this thread. Returns the reply. */
static GVariant *
call_bus (GDBusConnection *conn, const gchar *path, const gchar *iface, const gchar *method, GVariant *params)
{
  Pending pending = { g_main_loop_new (NULL, FALSE), NULL, NULL };

  g_dbus_connection_call (conn, g_dbus_connection_get_unique_name (conn), path, iface, method,
                          params, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, call_done, &pending);
  g_main_loop_run (pending.loop);
  g_main_loop_unref (pending.loop);
  g_assert_no_error (pending.error);
  return pending.reply;
}

static void
test_private_bus_gate (void)
{
  AmFakeServer *server;
  Exports exports = { NULL, 0, 0 };
  GDBusConnection *conn;
  GDBusNodeInfo *gnome_info;
  GDBusNodeInfo *krunner_info;
  GDBusInterfaceVTable gnome_vtable = { handle_gnome, NULL, NULL };
  GDBusInterfaceVTable krunner_vtable = { handle_krunner, NULL, NULL };
  GError *error = NULL;
  GVariant *reply;
  guint ids[2];

  if (g_getenv ("AM_TEST_PRIVATE_BUS") == NULL)
    {
      g_test_skip ("needs a private bus (tests/c/private-bus.sh)");
      return;
    }

  server = am_fake_server_new (NULL, NULL);
  exports.searcher = searcher_for (server);
  conn = g_dbus_connection_new_for_address_sync (g_getenv ("DBUS_SESSION_BUS_ADDRESS"),
    G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
    NULL, NULL, &error);
  g_assert_no_error (error);
  gnome_info = g_dbus_node_info_new_for_xml (am_search_gnome_xml (), &error);
  g_assert_no_error (error);
  krunner_info = g_dbus_node_info_new_for_xml (am_search_krunner_xml (), &error);
  g_assert_no_error (error);

  ids[0] = g_dbus_connection_register_object (conn, AM_SEARCH_GNOME_PATH,
                                              gnome_info->interfaces[0], &gnome_vtable, &exports, NULL, &error);
  g_assert_no_error (error);
  ids[1] = g_dbus_connection_register_object (conn, AM_SEARCH_KRUNNER_PATH,
                                              krunner_info->interfaces[0], &krunner_vtable, &exports, NULL, &error);
  g_assert_no_error (error);

  /* Unmarked queries: the handlers run, but nothing reaches the AppView. */
  reply = call_bus (conn, AM_SEARCH_GNOME_PATH, "org.gnome.Shell.SearchProvider2", "GetInitialResultSet",
                    g_variant_new ("(^as)", (const gchar * const []) { "holiday", "photos", NULL }));
  g_assert_cmpstr (g_variant_get_type_string (reply), ==, "(as)");
  g_assert_cmpuint (g_variant_n_children (g_variant_get_child_value (reply, 0)), ==, 0);
  g_variant_unref (reply);

  reply = call_bus (conn, AM_SEARCH_KRUNNER_PATH, "org.kde.krunner1", "Match",
                    g_variant_new ("(s)", "holiday photos"));
  g_variant_unref (reply);

  reply = call_bus (conn, AM_SEARCH_KRUNNER_PATH, "org.kde.krunner1", "Match", g_variant_new ("(s)", "@a"));
  g_variant_unref (reply);

  g_assert_cmpuint (exports.gnome_calls, ==, 1);
  g_assert_cmpuint (exports.krunner_calls, ==, 2);
  g_assert_cmpuint (am_fake_server_count (server), ==, 0);

  /* A marked query reaches the AppView exactly once, and its actor comes back. */
  am_fake_server_queue (server, 200, NULL, TYPEAHEAD_JSON);
  reply = call_bus (conn, AM_SEARCH_GNOME_PATH, "org.gnome.Shell.SearchProvider2", "GetInitialResultSet",
                    g_variant_new ("(^as)", (const gchar * const []) { "@alice", "smith", NULL }));
  g_assert_cmpstr (g_variant_get_type_string (reply), ==, "(as)");
  g_assert_cmpuint (g_variant_n_children (g_variant_get_child_value (reply, 0)), ==, 1);
  g_variant_unref (reply);
  g_assert_cmpuint (am_fake_server_count (server), ==, 1);
  g_assert_cmpstr (am_fake_server_request (server, 0)->target, ==,
                   SEARCH_PATH "?q=alice%20smith&limit=8");

  g_dbus_connection_unregister_object (conn, ids[0]);
  g_dbus_connection_unregister_object (conn, ids[1]);
  g_dbus_node_info_unref (gnome_info);
  g_dbus_node_info_unref (krunner_info);
  g_dbus_connection_close_sync (conn, NULL, NULL);
  g_object_unref (conn);
  am_searcher_free (exports.searcher);
  am_fake_server_free (server);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/search/query-from/python-cases", test_query_from_python_cases);
  g_test_add_func ("/search/query-from/list-form", test_query_from_list_form);
  g_test_add_func ("/search/query-from/characters-and-whitespace", test_query_from_characters_and_whitespace);
  g_test_add_func ("/search/query-from/rejects-bad-input", test_query_from_rejects_bad_input);
  g_test_add_func ("/search/search/request-and-filter", test_search_request_and_filter);
  g_test_add_func ("/search/search/failures-are-empty", test_search_failures_are_empty);
  g_test_add_func ("/search/search/null-text-sends-nothing", test_search_null_text_sends_nothing);
  g_test_add_func ("/search/hashtag/query-from", test_hashtag_query_from);
  g_test_add_func ("/search/hashtag/unprefixed-never-sent", test_unprefixed_queries_are_never_sent);
  g_test_add_func ("/search/posts/request-and-filter", test_search_posts_request_and_filter);
  g_test_add_func ("/search/posts/failures-are-empty", test_search_posts_failures_are_empty);
  g_test_add_func ("/search/posts/null-tag-sends-nothing", test_search_posts_null_tag_sends_nothing);
  g_test_add_func ("/search/starter-pack/query-from", test_starter_pack_query_from);
  g_test_add_func ("/search/starter-pack/request-and-hydrate", test_starter_packs_request_and_hydrate);
  g_test_add_func ("/search/starter-pack/failures-are-empty", test_starter_packs_failures_are_empty);
  g_test_add_func ("/search/starter-pack/null-text-sends-nothing", test_starter_packs_null_text_sends_nothing);
  g_test_add_func ("/search/title-and-subtitle", test_title_and_subtitle);
  g_test_add_func ("/search/introspection-names", test_introspection_names);
  g_test_add_func ("/search/dbus/private-bus-gate", test_private_bus_gate);
  return g_test_run ();
}
