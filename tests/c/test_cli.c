#include <stdarg.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <wolfram/identity.h>
#include "cli.h"
#include "am-error.h"
#include "notify.h"
#include "am-fake-server.h"

#define DID "did:plc:aaaaaaaaaaaaaaaaaaaaaaaa"
#define DID_DOC "{\"id\":\"" DID "\",\"alsoKnownAs\":[\"at://alice.test\"],\"service\":[" \
  "{\"id\":\"#atproto_pds\",\"type\":\"AtprotoPersonalDataServer\",\"serviceEndpoint\":\"https://pds.test\"}]}"

/* Every test gets its own HOME and XDG directories, so the user's config, state and
 * keyring are never read or written. */
static gchar *
fresh_home (void)
{
  gchar *root = g_dir_make_tmp ("am-cli-XXXXXX", NULL);
  gchar *config = g_build_filename (root, "config", NULL);
  gchar *state = g_build_filename (root, "state", NULL);

  g_assert_nonnull (root);
  g_setenv ("HOME", root, TRUE);
  g_setenv ("XDG_CONFIG_HOME", config, TRUE);
  g_setenv ("XDG_STATE_HOME", state, TRUE);
  g_free (config);
  g_free (state);
  return root;
}

/* Run the CLI with the given arguments (NULL-terminated, after the program name).
 * The strings are owned by args; argv only borrows them, because the CLI's option
 * parser rearranges argv in place and would otherwise drop one of the owned pointers. */
static gint
cli (const gchar *first, ...)
{
  g_autoptr (GPtrArray) args = g_ptr_array_new_with_free_func (g_free);
  g_autofree gchar **argv = NULL;
  const gchar *arg;
  va_list ap;
  gint rc;
  guint i;

  g_ptr_array_add (args, g_strdup ("atmosphere-desktop"));
  va_start (ap, first);
  for (arg = first; arg != NULL; arg = va_arg (ap, const gchar *))
    g_ptr_array_add (args, g_strdup (arg));
  va_end (ap);

  argv = g_new (gchar *, args->len + 1);
  for (i = 0; i < args->len; i++)
    argv[i] = g_ptr_array_index (args, i);
  argv[args->len] = NULL;
  rc = am_cli_main ((gint) args->len, argv);
  return rc;
}

static GVariant *
config_now (void)
{
  GError *error = NULL;
  GVariant *cfg = am_cli_load_config (&error);

  g_assert_no_error (error);
  g_assert_nonnull (cfg);
  return cfg;
}

/* Create the directory that will hold path. */
static void
make_parent_dir (const gchar *path)
{
  g_autofree gchar *dir = g_path_get_dirname (path);

  g_mkdir_with_parents (dir, 0755);
}

static void
test_exit_codes (void)
{
  GError *error;

  g_assert_cmpint (am_cli_exit_code (NULL), ==, 0);

  error = g_error_new (AM_ERROR, AM_ERROR_POST, "too long");
  g_assert_cmpint (am_cli_exit_code (error), ==, 65);
  g_error_free (error);

  error = g_error_new (AM_ERROR, AM_ERROR_TEMPORARY, "try later");
  g_assert_cmpint (am_cli_exit_code (error), ==, 75);
  g_error_free (error);

  error = g_error_new (AM_ERROR, AM_ERROR_LOCAL_WRITE, "cannot write");
  g_assert_cmpint (am_cli_exit_code (error), ==, 73);
  g_error_free (error);

  error = g_error_new (AM_ERROR, AM_ERROR_FAILED, "other");
  g_assert_cmpint (am_cli_exit_code (error), ==, 69);
  g_error_free (error);
}

static void
test_config_path (void)
{
  gchar *root = fresh_home ();
  gchar *legacy_dir = g_build_filename (root, "config", "atproto-user-sync", NULL);
  gchar *legacy = g_build_filename (legacy_dir, "config.json", NULL);
  gchar *current = g_build_filename (root, "config", "atmosphere-desktop", "config.json", NULL);
  gchar *path;

  /* No file yet: the current name. */
  path = am_cli_config_path ();
  g_assert_cmpstr (path, ==, current);
  g_free (path);

  /* Only a legacy file: keep using it in place. */
  g_mkdir_with_parents (legacy_dir, 0755);
  g_file_set_contents (legacy, "{}", -1, NULL);
  path = am_cli_config_path ();
  g_assert_cmpstr (path, ==, legacy);
  g_free (path);

  /* Once the current file exists it wins. */
  make_parent_dir (current);
  g_file_set_contents (current, "{}", -1, NULL);
  path = am_cli_config_path ();
  g_assert_cmpstr (path, ==, current);
  g_free (path);

  g_free (legacy_dir);
  g_free (legacy);
  g_free (current);
  g_free (root);
}

static void
test_config_round_trip_is_sorted (void)
{
  GVariantBuilder b;
  GVariant *cfg;
  GVariant *loaded;
  GError *error = NULL;
  gchar *path;
  gchar *text = NULL;
  gsize len;
  gchar *root = fresh_home ();

  g_variant_builder_init (&b, G_VARIANT_TYPE ("a{sv}"));
  g_variant_builder_add (&b, "{sv}", "zeta", g_variant_new_string ("last"));
  g_variant_builder_add (&b, "{sv}", "alpha", g_variant_new_boolean (TRUE));
  cfg = g_variant_builder_end (&b);

  g_assert_true (am_cli_save_config (cfg, &error));
  g_assert_no_error (error);
  g_variant_unref (cfg);

  path = am_cli_config_path ();
  g_assert_true (g_file_get_contents (path, &text, &len, NULL));
  g_assert_nonnull (strstr (text, "\"alpha\""));
  g_assert_true (strstr (text, "\"alpha\"") < strstr (text, "\"zeta\""));
  g_assert_cmpint (text[len - 1], ==, '\n');
  g_free (text);
  g_free (path);

  loaded = config_now ();
  {
    g_autoptr (GVariant) alpha = g_variant_lookup_value (loaded, "alpha", G_VARIANT_TYPE_BOOLEAN);
    g_autoptr (GVariant) zeta = g_variant_lookup_value (loaded, "zeta", G_VARIANT_TYPE_STRING);

    g_assert_nonnull (alpha);
    g_assert_cmpstr (g_variant_get_string (zeta, NULL), ==, "last");
  }
  g_variant_unref (loaded);
  g_free (root);
}

static void
test_config_invalid_json (void)
{
  gchar *root = fresh_home ();
  gchar *path = am_cli_config_path ();
  GError *error = NULL;
  GVariant *cfg;

  make_parent_dir (path);
  g_file_set_contents (path, "{ not json", -1, NULL);
  cfg = am_cli_load_config (&error);
  g_assert_null (cfg);
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_error_free (error);
  g_free (path);
  g_free (root);
}

static void
test_notification_types (void)
{
  gchar *root = fresh_home ();
  GVariant *cfg;
  GVariant *types;
  gboolean value;

  g_assert_cmpint (cli ("notifications", "disable", "replies", NULL), ==, 0);
  cfg = config_now ();
  types = g_variant_lookup_value (cfg, "notification_types", G_VARIANT_TYPE_VARDICT);
  g_assert_nonnull (types);
  {
    g_autoptr (GVariant) replies = g_variant_lookup_value (types, "replies", G_VARIANT_TYPE_BOOLEAN);

    g_assert_nonnull (replies);
  }
  g_variant_lookup (types, "replies", "b", &value);
  g_assert_false (value);
  g_variant_unref (types);
  g_variant_unref (cfg);

  g_assert_cmpint (cli ("notifications", "enable", "replies", NULL), ==, 0);
  g_assert_cmpint (cli ("notifications", "status", NULL), ==, 0);
  g_free (root);
}

/* Python test_types_are_saved_and_reported, the status text: a disabled type reads "off",
 * the others "on", and quiet hours "off" by default. Run in a child so its stdout is
 * captured by the trap. */
static void
test_notification_status_text_child (void)
{
  gchar *root = fresh_home ();

  g_assert_cmpint (cli ("notifications", "disable", "likes", NULL), ==, 0);
  g_assert_cmpint (cli ("notifications", "status", NULL), ==, 0);
  g_free (root);
}

static void
test_notification_status_text (void)
{
  g_test_trap_subprocess ("/cli/notifications/status-text/child", 0, 0);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stdout ("*  mentions: on*  likes: off*quiet hours: off*");
}

/* Python test_logout_and_unlink_erase_held_notifications, for logout. It needs the
 * private keyring (tests/c/private-bus.sh --keyring). The DID is resolved through a local
 * PLC fake, the keyring holds no session, so logout forgets the account's keyring entry
 * and the held state, and nothing reaches a PDS. */
static void
test_logout_erases_held_notifications (void)
{
  gchar *root;
  gchar *state;
  gchar *path;
  gchar *text = NULL;
  AmFakeServer *plc;
  gchar *base;
  GVariant *config;
  GError *error = NULL;

  if (g_getenv ("AM_TEST_PRIVATE_KEYRING") == NULL)
    {
      g_test_skip ("needs the private keyring (tests/c/private-bus.sh --keyring)");
      return;
    }
  root = fresh_home ();
  state = g_build_filename (root, "state", "atmosphere-desktop", NULL);
  path = g_build_filename (state, AM_NOTIFY_STATE_FILE, NULL);
  g_mkdir_with_parents (state, 0755);
  g_file_set_contents (path,
                       "{\"notified_until\":\"2026-12-15T09:00:00Z\",\"held\":{\"since\":1.0,"
                       "\"counts\":{\"mention\":1},\"items\":[{\"summary\":\"Bob mentioned you\","
                       "\"body\":\"secret\",\"url\":null,\"indexed_at\":\"2026-12-15T10:00:00Z\","
                       "\"reason\":\"mention\",\"icon_url\":null}]}}", -1, &error);
  g_assert_no_error (error);

  plc = am_fake_server_new (NULL, NULL);
  base = am_fake_server_url (plc);
  am_fake_server_queue (plc, 200, NULL, DID_DOC);
  config = g_variant_new_parsed ("@a{sv} {'did': <%s>, 'plc_url': <%s>}", DID, base);
  g_assert_true (am_cli_save_config (config, &error));
  g_assert_no_error (error);
  g_variant_unref (config);
  wf_did_cache_clear ();

  g_assert_cmpint (cli ("logout", NULL), ==, 0);
  g_assert_cmpuint (am_fake_server_count (plc), ==, 1);
  if (g_file_get_contents (path, &text, NULL, NULL))
    g_assert_null (strstr (text, "secret"));
  g_free (text);

  am_fake_server_free (plc);
  g_free (base);
  g_free (path);
  g_free (state);
  g_free (root);
}

static void
test_notification_bad_arguments (void)
{
  gchar *root = fresh_home ();

  g_assert_cmpint (cli ("notifications", "enable", "bogus", NULL), ==, 64);
  g_assert_cmpint (cli ("notifications", "enable", NULL), ==, 64);
  g_assert_cmpint (cli ("notifications", "status", "replies", NULL), ==, 64);
  g_assert_cmpint (cli ("notifications", "sideways", NULL), ==, 2);
  /* Refused before anything is written (Python: load_config() == {}). */
  gchar *path = am_cli_config_path ();

  g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
  g_free (path);
  g_free (root);
}

/* Python test_legacy_config_is_still_used: the value is read from the legacy file, not only its path. */
static void
test_legacy_config_is_read (void)
{
  gchar *root = fresh_home ();
  gchar *legacy_dir = g_build_filename (root, "config", "atproto-user-sync", NULL);
  gchar *legacy = g_build_filename (legacy_dir, "config.json", NULL);
  GVariant *cfg;
  const gchar *did = NULL;

  g_mkdir_with_parents (legacy_dir, 0755);
  g_file_set_contents (legacy, "{\"did\": \"" DID "\"}", -1, NULL);
  cfg = config_now ();
  g_assert_true (g_variant_lookup (cfg, "did", "&s", &did));
  g_assert_cmpstr (did, ==, DID);
  g_variant_unref (cfg);

  g_free (legacy_dir);
  g_free (legacy);
  g_free (root);
}

static void
test_unlink_removes_config (void)
{
  gchar *root = fresh_home ();
  gchar *path = am_cli_config_path ();

  make_parent_dir (path);
  g_file_set_contents (path, "{\"did\": \"did:plc:abc\"}", -1, NULL);
  g_assert_cmpint (cli ("unlink", NULL), ==, 0);
  g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
  g_free (path);
  g_free (root);
}

/* Python test_did_needs_no_handle_lookup: a DID is resolved from the PLC directory
 * (here a local fake, through the plc_url config key) and stored, with no handle lookup. */
static void
test_set_did_needs_no_handle_lookup (void)
{
  gchar *root = fresh_home ();
  gchar *path = am_cli_config_path ();
  AmFakeServer *plc = am_fake_server_new (NULL, NULL);
  gchar *url = am_fake_server_url (plc);
  gchar *config = g_strdup_printf ("{\"plc_url\": \"%s\"}", url);
  gchar *doc_path = g_strconcat ("/", DID, NULL);
  const AmFakeRequest *req;
  GVariant *cfg;
  const gchar *did = NULL;

  am_fake_server_queue (plc, 200, NULL, DID_DOC);
  make_parent_dir (path);
  g_file_set_contents (path, config, -1, NULL);

  g_assert_cmpint (cli ("set", DID, NULL), ==, 0);
  g_assert_cmpuint (am_fake_server_count (plc), ==, 1);
  req = am_fake_server_request (plc, 0);
  g_assert_cmpstr (req->target, ==, doc_path);

  cfg = config_now ();
  g_assert_true (g_variant_lookup (cfg, "did", "&s", &did));
  g_assert_cmpstr (did, ==, DID);
  g_variant_unref (cfg);

  g_free (doc_path);
  g_free (config);
  g_free (url);
  am_fake_server_free (plc);
  g_free (path);
  g_free (root);
}

static void
test_set_refuses_unsupported_did (void)
{
  gchar *root = fresh_home ();
  gchar *path = am_cli_config_path ();

  /* Refused before any lookup: no network, and nothing is saved. */
  g_assert_cmpint (cli ("set", "did:key:zQ3shExample", NULL), ==, 64);
  g_assert_cmpint (cli ("set", "did:plc:", NULL), ==, 64);
  g_assert_cmpint (cli ("set", "did:plc:short", NULL), ==, 64);
  g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
  g_free (path);
  g_free (root);
}

/* Handle resolution (Python's test_handle_is_resolved_when_possible,
 * test_unresolvable_handle_asks_for_did, test_handle_lookup_offline_is_temporary). A real handle
 * is looked up by libwolfram's DNS TXT query first (wf_handle_resolve), and that query has no
 * seam a local fake can stand in for, so the two cases that need a lookup answer are skipped
 * with the reason. The refusal path runs without a lookup: a handle libwolfram rejects as
 * syntax never reaches DNS, and it takes the same "not resolved" branch as a failed lookup. */
static void
test_handle_is_resolved_when_possible (void)
{
  g_test_skip ("libwolfram resolves a handle by DNS TXT first (wf_handle_resolve); no DNS seam in the C tests, "
               "so a local fake cannot answer it and no real DNS is queried");
}

static void
test_handle_lookup_offline_is_temporary (void)
{
  g_test_skip ("the offline result needs a DNS lookup to fail with a network status (wf_handle_resolve); "
               "no DNS seam in the C tests, and no real DNS is queried");
}

static void
test_unresolvable_handle_asks_for_did_child (void)
{
  gchar *root;
  gchar *path;

  if (!g_test_subprocess ())
    return;
  root = fresh_home ();
  path = am_cli_config_path ();
  /* "localhost" is not a valid handle, so the lookup is refused before any request. */
  g_assert_cmpint (cli ("set", "localhost", NULL), ==, 64);
  g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
  g_free (path);
  g_free (root);
}

static void
test_unresolvable_handle_asks_for_did (void)
{
  g_test_trap_subprocess ("/cli/handle/unresolvable-asks-for-did/child", 0, 0);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stderr ("*Give your account's DID instead*");
}

static void
test_accounts_need_a_linked_account (void)
{
  gchar *root = fresh_home ();

  g_assert_cmpint (cli ("login", NULL), ==, 78);
  g_assert_cmpint (cli ("logout", NULL), ==, 78);
  g_free (root);
}

static void
test_usage (void)
{
  gchar *root = fresh_home ();

  g_assert_cmpint (cli ("open", NULL), ==, 2);
  g_assert_cmpint (cli ("set", NULL), ==, 2);
  g_assert_cmpint (cli ("set", "did:plc:abc", "extra", NULL), ==, 2);
  g_assert_cmpint (cli ("--version", NULL), ==, 0);
  g_free (root);
}

/* Unlink forgets the poll cursor and the held state, which belong to one account (Python's
 * forget_notification_state): a cursor saved before unlink is gone after it. */
static void
test_unlink_clears_notification_state (void)
{
  gchar *root = fresh_home ();
  gchar *state = g_build_filename (root, "state", "atmosphere-desktop", NULL);
  AmNotifyCursor *cursor;
  GError *error = NULL;
  gchar *value;

  g_mkdir_with_parents (state, 0755);
  cursor = am_notify_cursor_new (state, &error);
  g_assert_no_error (error);
  g_assert_true (am_notify_cursor_save (cursor, "2026-01-01T00:00:00.000Z", FALSE, &error));
  g_assert_no_error (error);
  am_notify_cursor_free (cursor);

  g_assert_cmpint (cli ("unlink", NULL), ==, 0);

  cursor = am_notify_cursor_new (state, &error);
  g_assert_no_error (error);
  value = am_notify_cursor_load (cursor, &error);
  g_assert_no_error (error);
  g_assert_null (value);
  am_notify_cursor_free (cursor);
  g_free (state);
  g_free (root);
}

static void
test_open_child (void)
{
  gchar *root;

  if (!g_test_subprocess ())
    return;
  root = fresh_home ();
  g_assert_cmpint (cli ("open", "at://did:plc:ragtjsm2j2vknwkz3zp4oxrd/app.bsky.feed.post/3k", "--print", NULL), ==, 0);
  g_free (root);
}

static void
test_open_prints_web_address (void)
{
  g_test_trap_subprocess ("/cli/open-prints-web-address/child", 0, 0);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stdout ("https://bsky.app/*");
}

/* compose is in C. Without a linked account it stops before the window, with the auth exit code. */
static void
test_compose_child (void)
{
  if (!g_test_subprocess ())
    return;
  g_assert_cmpint (cli ("compose", "photo.png", "--text", "hello", NULL), ==, 77);
}

static void
test_compose_needs_a_linked_account (void)
{
  gchar *root = fresh_home ();

  g_test_trap_subprocess ("/cli/compose/needs-a-linked-account/child", 0, 0);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stdout ("");
  g_free (root);
}

/* Options are parsed before anything runs: an unknown one is a usage error (2). */
static void
test_compose_bad_arguments (void)
{
  gchar *root = fresh_home ();

  g_assert_cmpint (cli ("compose", "--bogus", NULL), ==, 2);
  g_assert_cmpint (cli ("compose", "--text", NULL), ==, 2);
  g_free (root);
}

/* post is in C. With no linked account it is refused (77) before the keyring is touched. */
static void
test_post_child (void)
{
  if (!g_test_subprocess ())
    return;
  gchar *root = fresh_home ();

  g_assert_cmpint (cli ("post", "hello", NULL), ==, 77);
  g_assert_cmpint (cli ("post", "--lang", "en-GB", "hello", NULL), ==, 77);
  g_free (root);
}

static void
test_post_routes_to_c (void)
{
  g_test_trap_subprocess ("/cli/post/child", 0, 0);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stdout ("");
  g_test_trap_assert_stderr ("*no account linked*");
}

/* Bad arguments are refused before any account or keyring is used: extra positionals (2),
 * an unknown option such as a password flag (2), more --alt than --image (64), and an image
 * that cannot be read (66). */
static void
test_post_bad_arguments (void)
{
  gchar *root = fresh_home ();

  g_assert_cmpint (cli ("post", "a", "b", NULL), ==, 2);
  g_assert_cmpint (cli ("post", "--password", "secret", "hi", NULL), ==, 2);
  g_assert_cmpint (cli ("post", "--alt", "x", "hi", NULL), ==, 64);
  g_assert_cmpint (cli ("post", "-i", "/nonexistent/atmosphere-test.png", "hi", NULL), ==, 66);
  g_free (root);
}

/* sync and status are in C: without a linked account sync refuses (78), and both take no
 * positional arguments. */
static void
test_sync_needs_a_linked_account (void)
{
  gchar *root = fresh_home ();

  g_assert_cmpint (cli ("sync", NULL), ==, 78);
  g_assert_cmpint (cli ("sync", "-n", NULL), ==, 78);
  g_assert_cmpint (cli ("sync", "extra", NULL), ==, 2);
  g_assert_cmpint (cli ("status", "extra", NULL), ==, 2);
  g_free (root);
}

static void
test_status_child (void)
{
  if (!g_test_subprocess ())
    return;
  gchar *root = fresh_home ();

  g_assert_cmpint (cli ("status", NULL), ==, 0);
  g_free (root);
}

/* status with no account: the config path, "(none)", and "-" for what was never synced. */
static void
test_status_reports_no_account (void)
{
  g_test_trap_subprocess ("/cli/status/child", 0, 0);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stdout ("config: *\nlinked DID: (none)\n"
                             "last synced handle: -\nlast synced display name: -\n"
                             "last synced avatar cid: -\n");
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/cli/exit-codes", test_exit_codes);
  g_test_add_func ("/cli/config/path", test_config_path);
  g_test_add_func ("/cli/config/round-trip-sorted", test_config_round_trip_is_sorted);
  g_test_add_func ("/cli/config/invalid-json", test_config_invalid_json);
  g_test_add_func ("/cli/notifications/types", test_notification_types);
  g_test_add_func ("/cli/notifications/bad-arguments", test_notification_bad_arguments);
  g_test_add_func ("/cli/notifications/status-text/child", test_notification_status_text_child);
  g_test_add_func ("/cli/notifications/status-text", test_notification_status_text);
  g_test_add_func ("/cli/keyring/logout-erases-held-notifications", test_logout_erases_held_notifications);
  g_test_add_func ("/cli/config/legacy-file-is-read", test_legacy_config_is_read);
  g_test_add_func ("/cli/unlink/removes-config", test_unlink_removes_config);
  g_test_add_func ("/cli/unlink/clears-notification-state", test_unlink_clears_notification_state);
  g_test_add_func ("/cli/set/refuses-unsupported-did", test_set_refuses_unsupported_did);
  g_test_add_func ("/cli/set/did-needs-no-handle-lookup", test_set_did_needs_no_handle_lookup);
  g_test_add_func ("/cli/handle/is-resolved-when-possible", test_handle_is_resolved_when_possible);
  g_test_add_func ("/cli/handle/unresolvable-asks-for-did/child", test_unresolvable_handle_asks_for_did_child);
  g_test_add_func ("/cli/handle/unresolvable-asks-for-did", test_unresolvable_handle_asks_for_did);
  g_test_add_func ("/cli/handle/lookup-offline-is-temporary", test_handle_lookup_offline_is_temporary);
  g_test_add_func ("/cli/accounts/need-a-linked-account", test_accounts_need_a_linked_account);
  g_test_add_func ("/cli/sync/needs-a-linked-account", test_sync_needs_a_linked_account);
  g_test_add_func ("/cli/status/reports-no-account", test_status_reports_no_account);
  g_test_add_func ("/cli/status/child", test_status_child);
  g_test_add_func ("/cli/usage", test_usage);
  g_test_add_func ("/cli/open-prints-web-address/child", test_open_child);
  g_test_add_func ("/cli/open-prints-web-address", test_open_prints_web_address);
  g_test_add_func ("/cli/post/child", test_post_child);
  g_test_add_func ("/cli/post/routes-to-c", test_post_routes_to_c);
  g_test_add_func ("/cli/post/bad-arguments", test_post_bad_arguments);
  g_test_add_func ("/cli/compose/needs-a-linked-account/child", test_compose_child);
  g_test_add_func ("/cli/compose/needs-a-linked-account", test_compose_needs_a_linked_account);
  g_test_add_func ("/cli/compose/bad-arguments", test_compose_bad_arguments);
  return g_test_run ();
}
