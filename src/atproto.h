/* Replaces the Python atproto module: DID and handle resolution, profile and
 * avatar reads, the CID check. Every request goes through libwolfram. */
#pragma once

#include <glib.h>
#include <wolfram/xrpc.h>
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

/* Client using the given PLC directory and resolver URLs and an optional CA bundle
 * (Client.__init__). A NULL or empty resolver_url turns the resolveHandle fallback off. */
AmAtprotoClient *am_atproto_client_new (const gchar *plc_url, const gchar *resolver_url, const gchar *ca_file);
void am_atproto_client_free (AmAtprotoClient *client);

/* Resolve a handle or DID to an identity, DID first (resolve). A handle must be claimed
 * by its DID document. The identity is written only on success. */
gboolean am_atproto_resolve (AmAtprotoClient *client, const gchar *actor, AmAtprotoIdentity *identity, GError **error);

/* Resolve a DID to its identity. The document must name the DID and the PDS must be
 * https (resolve_did). The identity is written only on success. */
gboolean am_atproto_resolve_did (AmAtprotoClient *client, const gchar *did, AmAtprotoIdentity *identity, GError **error);

/* Resolve a handle to a DID, DNS and well-known first, then the resolver (resolve_handle).
 * Returns a new string, or NULL with error set. The caller must still check the document. */
gchar *am_atproto_resolve_handle (AmAtprotoClient *client, const gchar *handle, GError **error);

/* The identity's handle if its DID document claims it and it resolves back to the DID,
 * else NULL (verified_handle). Returns a new string. */
gchar *am_atproto_verified_handle (AmAtprotoClient *client, const AmAtprotoIdentity *identity);

/* Read the profile record for an identity (profile). *profile is filled on success; the
 * caller clears it with am_atproto_profile_clear. */
gboolean am_atproto_profile (AmAtprotoClient *client, const AmAtprotoIdentity *identity, AmAtprotoProfile *profile, GError **error);

/* The web address of a standard.site document at an at:// URI: its site (or the publication it
 * names) plus its path. Returns a new string, or NULL with no error when the record has no
 * canonical address, so the caller falls back to the record viewer. */
gchar *am_atproto_document_web_url (AmAtprotoClient *client, const AmAtprotoIdentity *identity, const gchar *uri,
                                     GError **error);

/* The canonical web address of a standard.site document at an at:// URI, or NULL with no
 * error when it has none or cannot be resolved: the caller then opens the record viewer. */
gchar *am_atproto_standard_site_url (AmAtprotoClient *client, const gchar *uri);

/* Download the avatar bytes for a profile (avatar). */
GBytes *am_atproto_avatar (AmAtprotoClient *client, const AmAtprotoProfile *profile, GError **error);

/* TRUE if data hashes to cid (cid_matches). Only the raw sha2-256 form is judged. */
gboolean am_atproto_cid_matches (const gchar *cid, const guint8 *data, gsize len);

/* TRUE for the errors Python's TemporaryError covers (nothing is known to be wrong:
 * try again later): AM_ERROR_TEMPORARY, AM_ERROR_NETWORK and AM_ERROR_ACCOUNT_INACTIVE. */
gboolean am_atproto_error_is_temporary (const GError *error);

/* Test seam: install an XRPC handler on transports created by this module (resolve_did,
 * resolve_handle and the XRPC queries). Pass NULL to restore real network I/O. Not for
 * production use. */
void am_atproto_set_transport_handler_for_test (wf_xrpc_handler_fn fn, void *userdata);

G_END_DECLS
