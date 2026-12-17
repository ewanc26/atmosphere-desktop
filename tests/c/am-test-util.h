/* Helpers shared by the per-module C tests. */
#pragma once

#include <glib.h>
#include "am-error.h"

/* Assert that a stub reported AM_ERROR_NOT_IMPLEMENTED, then clear the error. */
#define AM_ASSERT_NOT_IMPLEMENTED(error) G_STMT_START { \
    g_assert_error ((error), AM_ERROR, AM_ERROR_NOT_IMPLEMENTED); \
    g_clear_error (&(error)); \
  } G_STMT_END

/* A throwaway self-signed certificate for the local TLS fakes (never a real one), made
 * with openssl: CN 127.0.0.1 and subjectAltName san, such as "IP:127.0.0.1" or
 * "DNS:localhost,IP:127.0.0.1". Returns FALSE if openssl is missing or fails. */
static inline gboolean
am_test_make_certificate (const gchar *cert, const gchar *key, const gchar *san)
{
  gchar *openssl = g_find_program_in_path ("openssl");
  gchar *subject_alt = g_strdup_printf ("subjectAltName=%s", san);
  gchar *argv[] = { openssl, "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                    "-nodes", "-keyout", (gchar *) key, "-out", (gchar *) cert, "-days", "1",
                    "-subj", "/CN=127.0.0.1", "-addext", subject_alt,
                    "-addext", "basicConstraints=critical,CA:TRUE", NULL };
  gint status = 1;
  gboolean ok = FALSE;

  if (openssl != NULL)
    ok = g_spawn_sync (NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                       NULL, NULL, NULL, NULL, &status, NULL)
         && g_spawn_check_wait_status (status, NULL);
  g_free (subject_alt);
  g_free (openssl);
  return ok;
}
