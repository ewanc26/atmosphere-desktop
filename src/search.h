/* Replaces atmosphere_desktop/search.py: the GNOME SearchProvider2 and KRunner
 * query side. Only queries the user marked with @ are sent. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_SEARCH_DEFAULT_URL "https://public.api.bsky.app"
#define AM_SEARCH_PREFIX "@"
#define AM_SEARCH_MIN_CHARS 2
#define AM_SEARCH_LIMIT 8

typedef struct _AmSearcher AmSearcher;

/* The query after the @ prefix in terms, or NULL if it is not marked or too short (query_from). */
gchar *am_search_query_from (const gchar *terms);

/* Search actors for text. Returns the actors as a GPtrArray of a{sv} (Searcher.search). */
GPtrArray *am_searcher_search (AmSearcher *searcher, const gchar *text, GError **error);

void am_searcher_free (AmSearcher *searcher);

/* Display title and subtitle for an actor a{sv} (title, subtitle). Return new strings. */
gchar *am_search_actor_title (GVariant *actor);
gchar *am_search_actor_subtitle (GVariant *actor);

/* Introspection XML for the GNOME provider and KRunner (GNOME_XML, KRUNNER_XML). Static strings. */
const gchar *am_search_gnome_xml (void);
const gchar *am_search_krunner_xml (void);

G_END_DECLS
