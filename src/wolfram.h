/* Replaces the Python wolfram module. The C code links libwolfram directly
 * (the wolfram headers), so this header declares only the availability check. Every
 * other binding in the Python wolfram module is a ctypes wrapper that the port drops. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_WOLFRAM_ENV_LIB "ATMOSPHERE_WOLFRAM_LIB"

/* TRUE if libwolfram is installed and loads (available). */
gboolean am_wolfram_available (void);

/* Why libwolfram is unavailable, or NULL if it is (unavailable_reason). Returns a new string. */
gchar *am_wolfram_unavailable_reason (void);

G_END_DECLS
