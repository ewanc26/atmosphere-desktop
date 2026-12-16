/* Replaces atmosphere_desktop/xrpc.py. Most of it is HTTP, which libwolfram now
 * does, so only the response shaping that remains is declared here. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

/* Error code and message from an XRPC error body (_error_fields). Both new strings or NULL. */
gboolean am_xrpc_error_fields (const guint8 *body, gsize len, gchar **error_code, gchar **message);

G_END_DECLS
