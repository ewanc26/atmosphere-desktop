/* Replaces atmosphere_desktop/atproto.py: DID and handle resolution, profile and
 * avatar reads, the CID check. Every request goes through libwolfram. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_ATPROTO_DEFAULT_PLC_URL "https://plc.directory"
#define AM_ATPROTO_DEFAULT_RESOLVER_URL "https://public.api.bsky.app"
#define AM_ATPROTO_USER_AGENT "atmosphere-desktop/0.1 (+https://github.com/ewanc26/atmosphere-desktop)"
#define AM_ATPROTO_DEADLINE 60            /* seconds for the whole response */
#define AM_ATPROTO_MAX_JSON_BYTES (1 << 20)
#define AM_ATPROTO_MAX_BLOB_BYTES (10 << 20)

/* A resolved account (Identity). handle is NULL if the DID document claims none. */
typedef struct {
  gchar *did;
  gchar *handle;
  gchar *pds;
} AmAtprotoIdentity;

/* Display name and avatar of an account (Profile). */
typedef struct {
  AmAtprotoIdentity identity;
  gchar *display_name;
  gchar *avatar_cid;
  gchar *avatar_mime;
} AmAtprotoProfile;

void am_atproto_identity_clear (AmAtprotoIdentity *identity);
void am_atproto_profile_clear (AmAtprotoProfile *profile);

typedef struct _AmAtprotoClient AmAtprotoClient;

/* Client using the given PLC directory and resolver URLs (Client.__init__).
 * Signature inferred from use; confirm in the port. */
AmAtprotoClient *am_atproto_client_new (const gchar *plc_url, const gchar *resolver_url, const gchar *ca_file);
void am_atproto_client_free (AmAtprotoClient *client);

/* Resolve a handle or DID to an identity, DID first (resolve). */
gboolean am_atproto_resolve (AmAtprotoClient *client, const gchar *actor, AmAtprotoIdentity *identity, GError **error);

/* Read the profile record for an identity (profile). */
gboolean am_atproto_profile (AmAtprotoClient *client, const AmAtprotoIdentity *identity, AmAtprotoProfile *profile, GError **error);

/* Download the avatar bytes for a profile (avatar). */
GBytes *am_atproto_avatar (AmAtprotoClient *client, const AmAtprotoProfile *profile, GError **error);

/* TRUE if data hashes to cid (cid_matches). */
gboolean am_atproto_cid_matches (const gchar *cid, const guint8 *data, gsize len);

G_END_DECLS
