/* Replaces the Python search module: the GNOME SearchProvider2 and KRunner
 * query side. Only queries the user marked with @ (accounts), # (posts) or % (starter packs)
 * are sent. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_SEARCH_DEFAULT_URL "https://public.api.bsky.app"
#define AM_SEARCH_PREFIX "@"
#define AM_SEARCH_MIN_CHARS 2
#define AM_SEARCH_HASHTAG_PREFIX "#"
#define AM_SEARCH_STARTER_PACK_PREFIX "%"
#define AM_SEARCH_STARTER_PACKS_MAX 10
#define AM_SEARCH_STARTER_PACK_BATCH 25
#define AM_SEARCH_LIMIT 8
#define AM_SEARCH_GNOME_PATH "/uk/ewancroft/AtmosphereDesktop/SearchProvider"
#define AM_SEARCH_KRUNNER_PATH "/uk/ewancroft/AtmosphereDesktop/krunner"

typedef struct _AmSearcher AmSearcher;

/* The search text after the @ prefix, or NULL if the terms are not marked with @ or
 * the text is shorter than AM_SEARCH_MIN_CHARS characters (query_from). Terms are
 * stripped of Unicode whitespace; NULL or invalid UTF-8 gives NULL. Returns a new string. */
gchar *am_search_query_from (const gchar *terms);

/* As am_search_query_from, for a list of terms joined with single spaces, as GNOME
 * Shell passes its terms (query_from with a list). NULL terms give NULL. */
gchar *am_search_query_from_strv (const gchar *const *terms);

/* The tag after a # prefix (without the #), or NULL if the terms do not start with # or
 * the tag is empty, has a space in it, or starts with another #. Unicode whitespace is
 * stripped from the ends. Returns a new string. Only a tag is ever searched as posts:
 * am_search_query_from never returns a # query, so the two cannot mix. */
gchar *am_search_hashtag_query_from (const gchar *terms);

/* As am_search_hashtag_query_from, for a list of terms joined with single spaces. */
gchar *am_search_hashtag_query_from_strv (const gchar *const *terms);

/* The text after a % prefix (a starter-pack search), or NULL if the terms do not start with %
 * or nothing follows it. Unicode whitespace is stripped from the ends. Returns a new string. */
gchar *am_search_starter_pack_query_from (const gchar *terms);

/* As am_search_starter_pack_query_from, for a list of terms joined with single spaces. */
gchar *am_search_starter_pack_query_from_strv (const gchar *const *terms);

/* A searcher that asks search_url (Searcher.__init__). The URL's trailing slashes are
 * dropped. ca_file may be NULL for the system trust store. Free with am_searcher_free. */
AmSearcher *am_searcher_new (const gchar *search_url, const gchar *ca_file);

/* Search actors for text (Searcher.search). Returns a GPtrArray of a{sv} actors, each with
 * "did" and "handle" strings and, if the actor has one, "displayName". The caller frees it.
 * Offline, refused or unreadable replies give an empty array and no error. text NULL is
 * AM_ERROR_INVALID_INPUT and sends nothing. Every actor is kept in the searcher's cache. */
GPtrArray *am_searcher_search (AmSearcher *searcher, const gchar *text, GError **error);

/* Search posts for a hashtag (am_search_hashtag_query_from), sent to app.bsky.feed.searchPosts
 * as "#tag" on the same search host. Returns a GPtrArray of a{sv} posts, each with "uri" (an
 * at:// URI), "handle" and "text" ("" if none). Offline, refused or unreadable replies give an
 * empty array and no error, as am_searcher_search. The caller frees it. tag NULL is
 * AM_ERROR_INVALID_INPUT and sends nothing. Posts are not kept in the cache. */
GPtrArray *am_searcher_search_posts (AmSearcher *searcher, const gchar *tag, GError **error);

/* The last actor seen for a DID, or NULL. Borrowed; valid until the next search or free
 * (Searcher.cache lookup). */
/* Search starter packs for text (am_search_starter_pack_query_from, without the %). Step 1 asks
 * app.bsky.unspecced.searchStarterPacksSkeleton for at most AM_SEARCH_STARTER_PACKS_MAX URIs; step 2
 * hydrates them with app.bsky.graph.getStarterPacks, AM_SEARCH_STARTER_PACK_BATCH URIs a request.
 * Returns a GPtrArray of a{sv} packs, each with "uri", "handle" (the creator's) and "name" ("" if
 * none). Offline, refused or unreadable replies at either step give an empty array and no error. Packs
 * are not kept in the cache. The caller frees it. text NULL is AM_ERROR_INVALID_INPUT and sends nothing. */
GPtrArray *am_searcher_search_starter_packs (AmSearcher *searcher, const gchar *text, GError **error);

GVariant *am_searcher_lookup (AmSearcher *searcher, const gchar *did);

void am_searcher_free (AmSearcher *searcher);

/* Display title and subtitle for an actor a{sv} (title, subtitle). Return new strings,
 * or NULL if the actor lacks the fields it needs. */
gchar *am_search_actor_title (GVariant *actor);
gchar *am_search_actor_subtitle (GVariant *actor);

/* Introspection XML for the GNOME provider and KRunner (GNOME_XML, KRUNNER_XML). Static strings. */
const gchar *am_search_gnome_xml (void);
const gchar *am_search_krunner_xml (void);

G_END_DECLS
