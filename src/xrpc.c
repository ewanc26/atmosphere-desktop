#include "xrpc.h"

gboolean
am_xrpc_error_fields (const guint8 *body, gsize len, gchar **error_code, gchar **message)
{
  (void) body; (void) len; (void) error_code; (void) message;
  return FALSE;
}
