#include "accounts.h"

AmAccounts *
am_accounts_new (GError **error)
{
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

void
am_accounts_free (AmAccounts *accounts)
{
  (void) accounts;
}

gchar *
am_accounts_get_real_name (AmAccounts *accounts, GError **error)
{
  (void) accounts;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gchar *
am_accounts_get_icon_file (AmAccounts *accounts, GError **error)
{
  (void) accounts;
  am_error_not_implemented (error, G_STRFUNC);
  return NULL;
}

gboolean
am_accounts_set_real_name (AmAccounts *accounts, const gchar *name, GError **error)
{
  (void) accounts; (void) name;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}

gboolean
am_accounts_set_icon_file (AmAccounts *accounts, const gchar *path, GError **error)
{
  (void) accounts; (void) path;
  am_error_not_implemented (error, G_STRFUNC);
  return FALSE;
}
