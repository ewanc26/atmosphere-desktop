/* Replaces atmosphere_desktop/links.py: at:// and at:space/ links, web URLs
 * and opening https links. Parsing goes through libwolfram. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_LINKS_DEFAULT_WEB_CLIENT "https://bsky.app"
#define AM_LINKS_DEFAULT_RECORD_VIEWER "https://pdsls.dev/"

/* Parts of an at:space/ URI. The last three are NULL for a space reference. */
typedef struct {
  gchar *authority;
  gchar *type;
  gchar *skey;
  gchar *author;
  gchar *collection;
  gchar *rkey;
} AmSpaceUri;

/* Free the strings in parts and reset them to NULL. */
void am_space_uri_clear (AmSpaceUri *parts);

/* Split an at:// URI into authority, collection and rkey (parse_at_uri). */
gboolean am_links_parse_at_uri (const gchar *uri, gchar **authority, gchar **collection, gchar **rkey, GError **error);

/* TRUE if uri starts with at:space/, ignoring case and surrounding space (is_space_uri). */
gboolean am_links_is_space_uri (const gchar *uri);

/* Split an at:space/ URI into its parts (parse_space_uri). */
gboolean am_links_parse_space_uri (const gchar *uri, AmSpaceUri *parts, GError **error);

/* Web-client URL for a record (web_url). Returns a new string. */
gchar *am_links_web_url (const gchar *uri, const gchar *web_client, GError **error);

/* Web-client URL for a profile (profile_url). Returns a new string. */
gchar *am_links_profile_url (const gchar *actor, const gchar *web_client, GError **error);

/* Open an https URL in the default browser through GAppInfo (open_url). */
gboolean am_links_open_url (const gchar *url, GError **error);

G_END_DECLS
