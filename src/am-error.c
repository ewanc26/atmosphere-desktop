#include "am-error.h"

G_DEFINE_QUARK (am-error-quark, am_error)

void
am_error_not_implemented (GError **error, const gchar *what)
{
  g_set_error (error, AM_ERROR, AM_ERROR_NOT_IMPLEMENTED,
               "%s is not implemented in the C port yet", what);
}
