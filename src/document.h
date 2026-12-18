/* Publishing a standard.site document (site.standard.document). The record carries
 * metadata only: title, site, path and the publish time. No body text is uploaded,
 * because the lexicon has no body field libwolfram defines. */
#pragma once

#include <glib.h>
#include "am-error.h"
#include "session.h"

G_BEGIN_DECLS

#define AM_DOCUMENT_COLLECTION "site.standard.document"

/* The record value for a document. site is an https:// or at:// URI; path is optional
 * and gets a leading slash. Returns a new a{sv} value, or NULL with error set when a
 * field is invalid. */
GVariant *am_document_record_new (const gchar *title, const gchar *site, const gchar *path, const gchar *published_at,
                                  GError **error);

/* Write the document record to the session's repo (an explicit user action). Returns the
 * new record's at:// URI. */
gchar *am_document_publish (AmSession *session, const gchar *title, const gchar *site, const gchar *path,
                            GError **error);

G_END_DECLS
