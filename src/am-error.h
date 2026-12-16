/* Shared GError domain for the C port (docs/c-rewrite-plan.md). Each code
 * stands for one Python exception class, so a ported module reports the same
 * failure the Python version raised. Replaces the exception classes in every
 * atmosphere_desktop Python module. */
#pragma once

#include <glib.h>

G_BEGIN_DECLS

#define AM_ERROR (am_error_quark ())
GQuark am_error_quark (void);

typedef enum {
  AM_ERROR_NOT_IMPLEMENTED,    /* stub, before the module is ported */
  AM_ERROR_FAILED,             /* any other failure */
  AM_ERROR_INVALID_INPUT,      /* ValueError, LinkError, MediaError */
  AM_ERROR_UNAVAILABLE,        /* KeyringUnavailable, AccountsUnavailable, missing libwolfram */
  AM_ERROR_PROFILE,            /* ProfileError */
  AM_ERROR_TEMPORARY,          /* TemporaryError: retry later */
  AM_ERROR_NETWORK,            /* NetworkError */
  AM_ERROR_ACCOUNT_INACTIVE,   /* AccountInactive */
  AM_ERROR_XRPC,               /* XrpcError, HttpStatus, HttpFailure */
  AM_ERROR_AUTH,               /* AuthError */
  AM_ERROR_OAUTH,              /* OAuthError */
  AM_ERROR_POST,               /* PostError */
  AM_ERROR_MEDIA,              /* MediaError */
  AM_ERROR_SYNC,               /* SyncError */
  AM_ERROR_LOCAL_WRITE,        /* LocalWriteError */
  AM_ERROR_KEYRING,            /* KeyringError */
  AM_ERROR_ACCOUNTS,           /* AccountsError */
} AmErrorCode;

/* Set AM_ERROR_NOT_IMPLEMENTED on *error for a stub named what, and return
 * nothing; callers then return FALSE or NULL. */
void am_error_not_implemented (GError **error, const gchar *what);

G_END_DECLS
