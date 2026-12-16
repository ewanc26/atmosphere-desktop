#include "search.h"

gchar *
am_search_query_from (const gchar *terms)
{
  (void) terms;
  return NULL;
}

GPtrArray *
am_searcher_search (AmSearcher *searcher, const gchar *text, GError **error)
{
  (void) searcher; (void) text;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

void
am_searcher_free (AmSearcher *searcher)
{
  (void) searcher;
}

gchar *
am_search_actor_title (GVariant *actor)
{
  (void) actor;
  return NULL;
}

gchar *
am_search_actor_subtitle (GVariant *actor)
{
  (void) actor;
  return NULL;
}

const gchar *
am_search_gnome_xml (void)
{
  return NULL;
}

const gchar *
am_search_krunner_xml (void)
{
  return NULL;
}
