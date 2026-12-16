#include "keyring.h"

AmKeyring *
am_keyring_new (GError **error)
{
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

AmKeyring *
am_keyring_new_memory (void)
{
  return NULL;
}

void
am_keyring_free (AmKeyring *keyring)
{
  (void) keyring;
}

GVariant *
am_keyring_load (AmKeyring *keyring, const gchar *did, GError **error)
{
  (void) keyring; (void) did;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_keyring_save (AmKeyring *keyring, const gchar *did, GVariant *data, GError **error)
{
  (void) keyring; (void) did; (void) data;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gboolean
am_keyring_clear (AmKeyring *keyring, const gchar *did, GError **error)
{
  (void) keyring; (void) did;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}
