/* Helpers shared by the per-module C tests. */
#pragma once

#include <stdlib.h>
#include <string.h>
#include <glib.h>
#include "am-error.h"

/* Some test executables do not depend on libwolfram, so its headers are only in
 * their include path when the target lists wolfram_dep. */
#if defined(__has_include)
#  if __has_include (<wolfram/xrpc.h>)
#    define AM_TEST_HAVE_WOLFRAM 1
#  endif
#endif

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

#ifdef AM_TEST_HAVE_WOLFRAM
#include <wolfram/xrpc.h>

/* Fill a wf_response for a mocked wf_xrpc_handler_fn. libwolfram frees body with
 * free(), so it is allocated with malloc. Returns WF_OK for 2xx and WF_ERR_HTTP
 * otherwise, as the handler contract requires. */
static inline wf_status
am_test_wire_reply (wf_response *out, long status, const gchar *body)
{
  memset (out, 0, sizeof *out);
  out->status = status;
  if (body != NULL)
    {
      size_t len = strlen (body);

      out->body = malloc (len + 1);
      if (out->body == NULL)
        return WF_ERR_ALLOC;
      memcpy (out->body, body, len + 1);
      out->body_len = len;
    }
  return status >= 200 && status < 300 ? WF_OK : WF_ERR_HTTP;
}

/* A DNS TXT answer for wf_handle_set_dns_txt_resolver: status WF_OK returns a copy of
 * did; any other status is returned as-is. qname, when set, is asserted. */
typedef struct
{
  wf_status status;
  const gchar *did;
  const gchar *qname;
} AmTestDnsFake;

static inline wf_status
am_test_fake_dns_txt (void *userdata, const char *qname, char **out_did)
{
  AmTestDnsFake *dns = userdata;

  if (dns->qname != NULL)
    g_assert_cmpstr (qname, ==, dns->qname);
  if (dns->status == WF_OK && dns->did != NULL)
    {
      size_t len = strlen (dns->did);

      *out_did = malloc (len + 1);
      if (*out_did == NULL)
        return WF_ERR_ALLOC;
      memcpy (*out_did, dns->did, len + 1);
      return WF_OK;
    }
  return dns->status;
}
#endif /* AM_TEST_HAVE_WOLFRAM */
