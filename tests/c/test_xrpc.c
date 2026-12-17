/* Tests for the XRPC error envelope, ported from the Python Transport cases in
 * the Python atproto tests that concern the error body. src/xrpc.c's am_xrpc_error_fields has no
 * C caller: atproto.c reads the envelope with libwolfram's wf_xrpc_error, so these cases pin
 * that libwolfram model at the pinned SHA. The HTTP status, truncated-body and DPoP-nonce cases
 * are covered by tests/c/test_atproto.c and test_oauth.c. */
#include <stdlib.h>
#include <string.h>
#include <glib.h>
#include <wolfram/xrpc.h>

static wf_response
response_with_body (const gchar *body)
{
  wf_response res = { 0 };

  res.status = 400;
  res.body = g_strdup (body);
  res.body_len = strlen (body);
  return res;
}

static void
test_envelope_gives_error_and_message (void)
{
  wf_response res = response_with_body ("{\"error\":\"InvalidRequest\",\"message\":\"bad handle\"}");
  char *error = NULL, *message = NULL;

  g_assert_cmpint (wf_xrpc_error (&res, &error, &message), ==, WF_OK);
  g_assert_cmpstr (error, ==, "InvalidRequest");
  g_assert_cmpstr (message, ==, "bad handle");
  free (error);
  free (message);
  wf_response_free (&res);
}

static void
test_missing_message_is_null (void)
{
  wf_response res = response_with_body ("{\"error\":\"RepoNotFound\"}");
  char *error = NULL, *message = NULL;

  g_assert_cmpint (wf_xrpc_error (&res, &error, &message), ==, WF_OK);
  g_assert_cmpstr (error, ==, "RepoNotFound");
  g_assert_null (message);
  free (error);
  wf_response_free (&res);
}

/* No envelope gives a non-OK status and NULL outputs, which is all atproto.c reads. The status
 * differs by body at the pinned SHA: JSON without an error member is NOT_FOUND, and a body that
 * is not JSON is PARSE (Python's _error_fields returned None for both). */
static void
test_no_envelope_is_not_found (void)
{
  static const gchar *const not_found[] = { "{\"message\":\"no error name\"}", "[1,2]" };
  char *error = NULL, *message = NULL;

  for (gsize i = 0; i < G_N_ELEMENTS (not_found); i++)
    {
      wf_response res = response_with_body (not_found[i]);

      g_assert_cmpint (wf_xrpc_error (&res, &error, &message), ==, WF_ERR_NOT_FOUND);
      g_assert_null (error);
      g_assert_null (message);
      wf_response_free (&res);
    }
  {
    wf_response res = response_with_body ("not json");

    g_assert_cmpint (wf_xrpc_error (&res, &error, &message), ==, WF_ERR_PARSE);
    g_assert_null (error);
    g_assert_null (message);
    wf_response_free (&res);
  }
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/xrpc/error/envelope", test_envelope_gives_error_and_message);
  g_test_add_func ("/xrpc/error/missing-message", test_missing_message_is_null);
  g_test_add_func ("/xrpc/error/no-envelope", test_no_envelope_is_not_found);
  return g_test_run ();
}
