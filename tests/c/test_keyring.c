#include <glib.h>
#include "keyring.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;
  AmKeyring *keyring;

  keyring = am_keyring_new (&error);
  g_assert_null (keyring);
  AM_ASSERT_NOT_IMPLEMENTED (error);

  /* The memory store is a placeholder until the port: it returns NULL, not an error. */
  g_assert_null (am_keyring_new_memory ());
  am_keyring_free (NULL);

  g_assert_null (am_keyring_load (NULL, "did:plc:x", &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_keyring_save (NULL, "did:plc:x", NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_keyring_clear (NULL, "did:plc:x", &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/keyring/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
