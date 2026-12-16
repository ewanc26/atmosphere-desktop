#include "atproto.h"

void
am_atproto_identity_clear (AmAtprotoIdentity *identity)
{
  (void) identity;
}

void
am_atproto_profile_clear (AmAtprotoProfile *profile)
{
  (void) profile;
}

AmAtprotoClient *
am_atproto_client_new (const gchar *plc_url, const gchar *resolver_url, const gchar *ca_file)
{
  (void) plc_url; (void) resolver_url; (void) ca_file;
  return NULL;
}

void
am_atproto_client_free (AmAtprotoClient *client)
{
  (void) client;
}

gboolean
am_atproto_resolve (AmAtprotoClient *client, const gchar *actor, AmAtprotoIdentity *identity, GError **error)
{
  (void) client; (void) actor; (void) identity;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gboolean
am_atproto_profile (AmAtprotoClient *client, const AmAtprotoIdentity *identity, AmAtprotoProfile *profile,
                    GError **error)
{
  (void) client; (void) identity; (void) profile;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

GBytes *
am_atproto_avatar (AmAtprotoClient *client, const AmAtprotoProfile *profile, GError **error)
{
  (void) client; (void) profile;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_atproto_cid_matches (const gchar *cid, const guint8 *data, gsize len)
{
  (void) cid; (void) data; (void) len;
  return FALSE;
}
