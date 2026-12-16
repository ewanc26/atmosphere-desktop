/* Ports the keyring behaviour of atmosphere_desktop/keyring.py and the
 * MemoryStore its tests use. The Secret Service cases need a private keyring:
 * tests/c/private-bus.sh --keyring runs them on a throwaway session bus with
 * its own gnome-keyring, and sets AM_TEST_PRIVATE_KEYRING=1. Without that
 * variable they are skipped, so the login keyring is never touched. */
#include <string.h>
#include <glib.h>
#include <libsecret/secret.h>
#include "keyring.h"

#define TEST_DID "did:plc:aaaaaaaaaaaaaaaaaaaaaaaa"

static const SecretSchema test_schema = {
  .name = AM_KEYRING_SCHEMA_NAME,
  .flags = SECRET_SCHEMA_NONE,
  .attributes = { { "did", SECRET_SCHEMA_ATTRIBUTE_STRING }, { NULL, 0 } },
};

static const SecretSchema test_legacy_schema = {
  .name = AM_KEYRING_LEGACY_SCHEMA_NAME,
  .flags = SECRET_SCHEMA_NONE,
  .attributes = { { "did", SECRET_SCHEMA_ATTRIBUTE_STRING }, { NULL, 0 } },
};

/* An a{sv} secret like the one the Python version saves: an app password and a handle. */
static GVariant *
make_secret (const gchar *password)
{
  GVariantBuilder builder;

  g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&builder, "{sv}", "app_password", g_variant_new_string (password));
  g_variant_builder_add (&builder, "{sv}", "handle", g_variant_new_string ("alice.test"));
  return g_variant_builder_end (&builder);
}

/* Write raw text straight into the Secret Service, as an older version or another app would. */
static void
store_raw (const SecretSchema *schema, const gchar *text)
{
  GError *error = NULL;

  g_assert_true (secret_password_store_sync (schema, SECRET_COLLECTION_DEFAULT, "test", text,
                                             NULL, &error, "did", TEST_DID, NULL));
  g_assert_no_error (error);
}

static gchar *
lookup_raw (const SecretSchema *schema)
{
  GError *error = NULL;
  gchar *text = secret_password_lookup_sync (schema, NULL, &error, "did", TEST_DID, NULL);

  g_assert_no_error (error);
  return text;
}

static void
test_memory_round_trip (void)
{
  AmKeyring *keyring = am_keyring_new_memory ();
  GError *error = NULL;
  GVariant *secret = g_variant_ref_sink (make_secret ("pw-1"));
  GVariant *loaded;

  g_assert_true (am_keyring_save (keyring, TEST_DID, secret, &error));
  g_assert_no_error (error);

  loaded = am_keyring_load (keyring, TEST_DID, &error);
  g_assert_no_error (error);
  g_assert_nonnull (loaded);
  g_assert_true (g_variant_equal (loaded, secret));
  g_variant_unref (loaded);

  g_assert_true (am_keyring_clear (keyring, TEST_DID, &error));
  g_assert_no_error (error);
  g_assert_null (am_keyring_load (keyring, TEST_DID, &error));
  g_assert_no_error (error);

  /* Clearing an absent entry is not an error, as in Python. */
  g_assert_true (am_keyring_clear (keyring, TEST_DID, &error));
  g_assert_no_error (error);

  g_variant_unref (secret);
  am_keyring_free (keyring);
}

static void
test_memory_load_missing_is_none (void)
{
  AmKeyring *keyring = am_keyring_new_memory ();
  GError *error = NULL;

  g_assert_null (am_keyring_load (keyring, TEST_DID, &error));
  g_assert_no_error (error);
  am_keyring_free (keyring);
}

static void
test_memory_save_replaces (void)
{
  AmKeyring *keyring = am_keyring_new_memory ();
  GError *error = NULL;
  GVariant *first = g_variant_ref_sink (make_secret ("old"));
  GVariant *second = g_variant_ref_sink (make_secret ("new"));
  GVariant *loaded;

  g_assert_true (am_keyring_save (keyring, TEST_DID, first, &error));
  g_assert_true (am_keyring_save (keyring, TEST_DID, second, &error));
  g_assert_no_error (error);

  loaded = am_keyring_load (keyring, TEST_DID, &error);
  g_assert_true (g_variant_equal (loaded, second));
  g_variant_unref (loaded);

  g_variant_unref (first);
  g_variant_unref (second);
  am_keyring_free (keyring);
}

static void
test_save_rejects_non_dict (void)
{
  AmKeyring *keyring = am_keyring_new_memory ();
  GError *error = NULL;
  GVariant *text = g_variant_ref_sink (g_variant_new_string ("not a dict"));

  g_assert_false (am_keyring_save (keyring, TEST_DID, text, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);

  g_variant_unref (text);
  am_keyring_free (keyring);
}

static void
test_service_round_trip (void)
{
  GError *error = NULL;
  AmKeyring *keyring;
  GVariant *secret = g_variant_ref_sink (make_secret ("pw-service"));
  GVariant *loaded;

  if (g_getenv ("AM_TEST_PRIVATE_KEYRING") == NULL)
    g_test_skip ("needs a private keyring (tests/c/private-bus.sh --keyring)");

  keyring = am_keyring_new (&error);
  g_assert_no_error (error);
  g_assert_nonnull (keyring);

  g_assert_true (am_keyring_clear (keyring, TEST_DID, &error));
  g_assert_no_error (error);

  g_assert_true (am_keyring_save (keyring, TEST_DID, secret, &error));
  g_assert_no_error (error);

  loaded = am_keyring_load (keyring, TEST_DID, &error);
  g_assert_no_error (error);
  g_assert_nonnull (loaded);
  g_assert_true (g_variant_equal (loaded, secret));
  g_variant_unref (loaded);

  g_assert_true (am_keyring_clear (keyring, TEST_DID, &error));
  g_assert_null (am_keyring_load (keyring, TEST_DID, &error));
  g_assert_no_error (error);

  g_variant_unref (secret);
  am_keyring_free (keyring);
}

static void
test_service_reads_legacy_then_writes_new (void)
{
  GError *error = NULL;
  AmKeyring *keyring;
  GVariant *secret = g_variant_ref_sink (make_secret ("pw-legacy"));
  GVariant *loaded;
  gchar *text;

  if (g_getenv ("AM_TEST_PRIVATE_KEYRING") == NULL)
    g_test_skip ("needs a private keyring (tests/c/private-bus.sh --keyring)");

  keyring = am_keyring_new (&error);
  g_assert_no_error (error);
  g_assert_true (am_keyring_clear (keyring, TEST_DID, &error));

  /* An entry saved under the old schema name, as before the rename. */
  store_raw (&test_legacy_schema,
             "{\"app_password\": \"pw-legacy\", \"handle\": \"alice.test\"}");

  loaded = am_keyring_load (keyring, TEST_DID, &error);
  g_assert_no_error (error);
  g_assert_nonnull (loaded);
  g_assert_true (g_variant_equal (loaded, secret));
  g_variant_unref (loaded);

  /* The next save writes the new schema and the legacy entry is cleared with it. */
  g_assert_true (am_keyring_save (keyring, TEST_DID, secret, &error));
  g_assert_no_error (error);
  text = lookup_raw (&test_schema);
  g_assert_nonnull (text);
  g_assert_nonnull (strstr (text, "pw-legacy"));
  secret_password_free (text);

  g_assert_true (am_keyring_clear (keyring, TEST_DID, &error));
  g_assert_no_error (error);
  g_assert_null (lookup_raw (&test_schema));
  g_assert_null (lookup_raw (&test_legacy_schema));

  g_variant_unref (secret);
  am_keyring_free (keyring);
}

static void
test_service_unusable_entries_read_as_none (void)
{
  GError *error = NULL;
  AmKeyring *keyring;
  const gchar *cases[] = { "not json", "[1, 2]", "" };
  gsize i;

  if (g_getenv ("AM_TEST_PRIVATE_KEYRING") == NULL)
    g_test_skip ("needs a private keyring (tests/c/private-bus.sh --keyring)");

  keyring = am_keyring_new (&error);
  g_assert_no_error (error);

  for (i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      g_assert_true (am_keyring_clear (keyring, TEST_DID, &error));
      store_raw (&test_schema, cases[i]);
      g_assert_null (am_keyring_load (keyring, TEST_DID, &error));
      g_assert_no_error (error);
    }

  g_assert_true (am_keyring_clear (keyring, TEST_DID, &error));
  am_keyring_free (keyring);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/keyring/memory/round-trip", test_memory_round_trip);
  g_test_add_func ("/keyring/memory/missing-is-none", test_memory_load_missing_is_none);
  g_test_add_func ("/keyring/memory/save-replaces", test_memory_save_replaces);
  g_test_add_func ("/keyring/save-rejects-non-dict", test_save_rejects_non_dict);
  g_test_add_func ("/keyring/service/round-trip", test_service_round_trip);
  g_test_add_func ("/keyring/service/reads-legacy-then-writes-new",
                   test_service_reads_legacy_then_writes_new);
  g_test_add_func ("/keyring/service/unusable-entries-read-as-none",
                   test_service_unusable_entries_read_as_none);
  return g_test_run ();
}
