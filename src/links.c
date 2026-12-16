#include "links.h"

void
am_space_uri_clear (AmSpaceUri *parts)
{
  (void) parts;
}

gboolean
am_links_parse_at_uri (const gchar *uri, gchar **authority, gchar **collection, gchar **rkey, GError **error)
{
  (void) uri; (void) authority; (void) collection; (void) rkey;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gboolean
am_links_is_space_uri (const gchar *uri)
{
  (void) uri;
  return FALSE;
}

gboolean
am_links_parse_space_uri (const gchar *uri, AmSpaceUri *parts, GError **error)
{
  (void) uri; (void) parts;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gchar *
am_links_web_url (const gchar *uri, const gchar *web_client, GError **error)
{
  (void) uri; (void) web_client;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gchar *
am_links_profile_url (const gchar *actor, const gchar *web_client, GError **error)
{
  (void) actor; (void) web_client;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_links_open_url (const gchar *url, GError **error)
{
  (void) url;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}
