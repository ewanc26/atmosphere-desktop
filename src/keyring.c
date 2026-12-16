#include <json-glib/json-glib.h>
#include <libsecret/secret.h>
#include "keyring.h"

/* The Secret Service stores one JSON object per DID, as the Python version
 * did, so entries written by atmosphere_desktop/keyring.py still load. */

static const SecretSchema am_schema = {
  .name = AM_KEYRING_SCHEMA_NAME,
  .flags = SECRET_SCHEMA_NONE,
  .attributes = { { "did", SECRET_SCHEMA_ATTRIBUTE_STRING }, { NULL, 0 } },
};

/* Renamed from atproto-user-sync: existing entries are read from the old
 * schema and written back under the new one on the next save. */
static const SecretSchema am_legacy_schema = {
  .name = AM_KEYRING_LEGACY_SCHEMA_NAME,
  .flags = SECRET_SCHEMA_NONE,
  .attributes = { { "did", SECRET_SCHEMA_ATTRIBUTE_STRING }, { NULL, 0 } },
};

struct _AmKeyring
{
  /* NULL for the Secret Service store; otherwise the test store (did -> a{sv}). */
  GHashTable *items;
};

static void
set_unavailable (GError **error, const gchar *what, GError *cause)
{
  g_set_error (error, AM_ERROR, AM_ERROR_UNAVAILABLE, "keyring: %s: %s", what, cause->message);
  g_error_free (cause);
}

AmKeyring *
am_keyring_new (GError **error)
{
  AmKeyring *keyring;
  SecretService *service;
  GError *err = NULL;

  /* Reaching the service is the only way to tell that there is no keyring. */
  service = secret_service_get_sync (SECRET_SERVICE_NONE, NULL, &err);
  if (service == NULL)
    {
      set_unavailable (error, "open", err);
      return NULL;
    }
  g_object_unref (service);

  keyring = g_new0 (AmKeyring, 1);
  return keyring;
}

AmKeyring *
am_keyring_new_memory (void)
{
  AmKeyring *keyring = g_new0 (AmKeyring, 1);

  keyring->items = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                          (GDestroyNotify) g_variant_unref);
  return keyring;
}

void
am_keyring_free (AmKeyring *keyring)
{
  if (keyring == NULL)
    return;
  if (keyring->items != NULL)
    g_hash_table_unref (keyring->items);
  g_free (keyring);
}

/* Look up the raw JSON for did in schema. *raw is NULL when there is no entry. */
static gboolean
lookup_raw (const SecretSchema *schema, const gchar *did, gchar **raw, GError **error)
{
  GError *err = NULL;

  *raw = secret_password_lookup_sync (schema, NULL, &err, "did", did, NULL);
  if (err != NULL)
    {
      set_unavailable (error, "lookup", err);
      return FALSE;
    }
  return TRUE;
}

GVariant *
am_keyring_load (AmKeyring *keyring, const gchar *did, GError **error)
{
  gchar *raw = NULL;
  JsonParser *parser;
  JsonNode *root;
  GVariant *data = NULL;
  GError *err = NULL;

  g_return_val_if_fail (keyring != NULL && did != NULL, NULL);

  if (keyring->items != NULL)
    {
      GVariant *stored = g_hash_table_lookup (keyring->items, did);

      return stored != NULL ? g_variant_ref (stored) : NULL;
    }

  if (!lookup_raw (&am_schema, did, &raw, error))
    return NULL;
  if (raw == NULL && !lookup_raw (&am_legacy_schema, did, &raw, error))
    return NULL;
  /* An empty entry is treated as absent, as in the Python version. */
  if (raw == NULL || raw[0] == '\0')
    {
      secret_password_free (raw);
      return NULL;
    }

  /* Bad JSON and non-object JSON read as no secret, as in the Python version. */
  parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, raw, -1, NULL))
    goto out;
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    goto out;

  data = json_gvariant_deserialize (root, "a{sv}", &err);
  if (data == NULL)
    g_set_error (error, AM_ERROR, AM_ERROR_KEYRING,
                 "keyring: stored secret for %s is not usable: %s", did, err->message);
  g_clear_error (&err);

out:
  g_object_unref (parser);
  secret_password_free (raw);
  return data;
}

gboolean
am_keyring_save (AmKeyring *keyring, const gchar *did, GVariant *data, GError **error)
{
  GError *err = NULL;
  gchar *json;
  gchar *label;
  gboolean ok;

  g_return_val_if_fail (keyring != NULL && did != NULL && data != NULL, FALSE);

  if (!g_variant_is_of_type (data, G_VARIANT_TYPE ("a{sv}")))
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "keyring: secret must be an a{sv}");
      return FALSE;
    }

  if (keyring->items != NULL)
    {
      g_hash_table_replace (keyring->items, g_strdup (did), g_variant_ref_sink (data));
      return TRUE;
    }

  json = json_gvariant_serialize_data (data, NULL);
  label = g_strconcat ("AT Protocol app password for ", did, NULL);
  ok = secret_password_store_sync (&am_schema, SECRET_COLLECTION_DEFAULT, label, json,
                                  NULL, &err, "did", did, NULL);
  g_free (label);
  g_free (json);

  if (!ok)
    {
      set_unavailable (error, "store", err);
      return FALSE;
    }
  return TRUE;
}

/* Clear did from schema. A missing entry is not an error. */
static gboolean
clear_schema (const SecretSchema *schema, const gchar *did, GError **error)
{
  GError *err = NULL;

  secret_password_clear_sync (schema, NULL, &err, "did", did, NULL);
  if (err != NULL)
    {
      set_unavailable (error, "clear", err);
      return FALSE;
    }
  return TRUE;
}

gboolean
am_keyring_clear (AmKeyring *keyring, const gchar *did, GError **error)
{
  g_return_val_if_fail (keyring != NULL && did != NULL, FALSE);

  if (keyring->items != NULL)
    {
      g_hash_table_remove (keyring->items, did);
      return TRUE;
    }

  /* Clear the legacy entry too, so a signed-out account leaves nothing behind. */
  return clear_schema (&am_schema, did, error)
    && clear_schema (&am_legacy_schema, did, error);
}
