/* Helpers shared by the per-module C tests. */
#pragma once

#include <glib.h>
#include "am-error.h"

/* Assert that a stub reported AM_ERROR_NOT_IMPLEMENTED, then clear the error. */
#define AM_ASSERT_NOT_IMPLEMENTED(error) G_STMT_START { \
    g_assert_error ((error), AM_ERROR, AM_ERROR_NOT_IMPLEMENTED); \
    g_clear_error (&(error)); \
  } G_STMT_END
