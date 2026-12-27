#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sysexits.h>
#include <unistd.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <wolfram/identity.h>
#include "cli.h"
#include "cli-internal.h"
#include "atproto.h"
#include "session.h"
#include "keyring.h"
#include "am-test-util.h"
#include "am-error.h"
#include "notify.h"
#include "am-fake-server.h"
#include <wolfram/xrpc.h>
#include <stdlib.h>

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
 * test_unresolvable_handle_asks_for_did, test_handle_lookup_offline_is_temporary,
 * Options.test_empty_resolver_disables_fallback).
 * libwolfram resolves a handle by DNS TXT and the HTTPS well-known file in parallel;
 * both have test seams (wf_handle_set_dns_txt_resolver and wf_xrpc_set_handler on the
 * transport). atproto.c creates the transport, so the app installs the handler on it
 * through a test-only seam. Each case runs in a subprocess: the seams are process-wide
 * and libwolfram's handle race uses worker threads. No real DNS or network is used;
 * the DID document and resolver replies are answered by the handler. */

typedef struct
{
  AmTestDnsFake dns;           /* DNS TXT answer, including the expected qname */
  const gchar *did;            /* DID for a well-known answer, or NULL */
  wf_status well_known_status; /* status the well-known seam returns */
  const gchar *plc_url;        /* only answer DID requests for this base */
  const gchar *doc;            /* DID document JSON for the PLC */
  const gchar *resolver_body;  /* JSON for com.atproto.identity.resolveHandle, or NULL */
  GPtrArray *seen;             /* URLs the handler answered, owned strings */
} HandleFake;

static wf_status
fake_handle_xrpc (void *userdata, const char *method, const char *url, const char *content_type,
                  const char *body, size_t body_len, const wf_http_header *headers, size_t header_count,
                  wf_response *out)
{
  HandleFake *fake = userdata;
  const gchar *suffix;

  (void) method;
  (void) content_type;
  (void) body;
  (void) body_len;
  (void) headers;
  (void) header_count;
  if (fake->seen != NULL)
    g_ptr_array_add (fake->seen, g_strdup (url));
  if (g_str_has_suffix (url, "/.well-known/atproto-did"))
    {
      if (fake->well_known_status == WF_OK && fake->did != NULL)
        return am_test_wire_reply (out, 200, fake->did);
      if (fake->well_known_status != WF_ERR_HTTP)
        {
          memset (out, 0, sizeof *out);
          return fake->well_known_status;
        }
      return am_test_wire_reply (out, 404, "not found");
    }
  if (strstr (url, "/xrpc/com.atproto.identity.resolveHandle?") != NULL)
    return fake->resolver_body != NULL
           ? am_test_wire_reply (out, 200, fake->resolver_body)
           : am_test_wire_reply (out, 404, "not found");
  /* A DID document lookup against the local fake PLC. */
  if (fake->plc_url != NULL && g_str_has_prefix (url, fake->plc_url))
    {
      suffix = url + strlen (fake->plc_url);
      if (*suffix == '/')
        suffix++;
      if (g_str_has_prefix (suffix, "did:plc:") && fake->doc != NULL)
        return am_test_wire_reply (out, 200, fake->doc);
    }
  return am_test_wire_reply (out, 404, "not found");
}

static void
handle_fake_clear (HandleFake *fake)
{
  am_atproto_set_transport_handler_for_test (NULL, NULL);
  wf_handle_set_dns_txt_resolver (NULL, NULL);
  if (fake->seen != NULL)
    {
      g_ptr_array_free (fake->seen, TRUE);
      fake->seen = NULL;
    }
}

static gboolean
handle_fake_seen (HandleFake *fake, const gchar *needle)
{
  guint i;

  if (fake->seen == NULL)
    return FALSE;
  for (i = 0; i < fake->seen->len; i++)
    if (strstr (fake->seen->pdata[i], needle) != NULL)
      return TRUE;
  return FALSE;
}

static void
test_handle_is_resolved_when_possible_child (void)
{
  gchar *root;
  gchar *path;
  gchar *url;
  gchar *config;
  GVariant *cfg;
  const gchar *did = NULL;
  AmFakeServer *plc;
  HandleFake fake = { 0 };

  if (!g_test_subprocess ())
    return;
  root = fresh_home ();
  path = am_cli_config_path ();
  plc = am_fake_server_new (NULL, NULL);
  url = am_fake_server_url (plc);
  config = g_strdup_printf ("{\"plc_url\": \"%s\"}", url);

  fake.dns.status = WF_OK;
  fake.dns.did = DID;
  fake.dns.qname = "_atproto.alice.test";
  fake.did = DID;
  fake.well_known_status = WF_OK;
  fake.plc_url = url;
  fake.doc = DID_DOC;
  wf_handle_set_dns_txt_resolver (am_test_fake_dns_txt, &fake.dns);
  am_atproto_set_transport_handler_for_test (fake_handle_xrpc, &fake);

  make_parent_dir (path);
  g_file_set_contents (path, config, -1, NULL);
  g_assert_cmpint (cli ("set", "alice.test", NULL), ==, 0);

  cfg = config_now ();
  g_assert_true (g_variant_lookup (cfg, "did", "&s", &did));
  g_assert_cmpstr (did, ==, DID);
  g_variant_unref (cfg);

  handle_fake_clear (&fake);
  g_free (config);
  g_free (url);
  am_fake_server_free (plc);
  g_free (path);
  g_free (root);
}

static void
test_handle_is_resolved_when_possible (void)
{
  g_test_trap_subprocess ("/cli/handle/is-resolved-when-possible/child", 0, 0);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stdout ("*Linked to " DID " (@alice.test).*");
}

static void
test_handle_lookup_offline_is_temporary_child (void)
{
  gchar *root;
  gchar *path;
  gchar *url;
  gchar *config;
  AmFakeServer *plc;
  HandleFake fake = { 0 };

  if (!g_test_subprocess ())
    return;
  root = fresh_home ();
  path = am_cli_config_path ();
  plc = am_fake_server_new (NULL, NULL);
  url = am_fake_server_url (plc);
  /* No resolver fallback: the wire handle lookup's offline status is reported. */
  config = g_strdup_printf ("{\"plc_url\": \"%s\", \"resolver_url\": \"\"}", url);

  fake.dns.status = WF_ERR_NETWORK;
  fake.dns.qname = "_atproto.alice.test";
  fake.well_known_status = WF_ERR_NETWORK;
  fake.plc_url = url;
  wf_handle_set_dns_txt_resolver (am_test_fake_dns_txt, &fake.dns);
  am_atproto_set_transport_handler_for_test (fake_handle_xrpc, &fake);

  make_parent_dir (path);
  g_file_set_contents (path, config, -1, NULL);
  g_assert_cmpint (cli ("set", "alice.test", NULL), ==, EX_TEMPFAIL);
  {
    GVariant *cfg = config_now ();
    const gchar *did = NULL;

    g_assert_false (g_variant_lookup (cfg, "did", "&s", &did));
    g_variant_unref (cfg);
  }

  handle_fake_clear (&fake);
  g_free (config);
  g_free (url);
  am_fake_server_free (plc);
  g_free (path);
  g_free (root);
}

static void
test_handle_lookup_offline_is_temporary (void)
{
  g_test_trap_subprocess ("/cli/handle/lookup-offline-is-temporary/child", 0, 0);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stderr ("*Give your account's DID instead*");
}

/* The branch of SetCommand.test_unresolvable_handle_asks_for_did where a valid handle
 * has no DID: DNS says not found, well-known is 404 and the resolver has no answer. */
static void
test_unresolvable_handle_lookup_fails_child (void)
{
  gchar *root;
  gchar *path;
  gchar *url;
  gchar *config;
  AmFakeServer *plc;
  HandleFake fake = { 0 };

  if (!g_test_subprocess ())
    return;
  root = fresh_home ();
  path = am_cli_config_path ();
  plc = am_fake_server_new (NULL, NULL);
  url = am_fake_server_url (plc);
  config = g_strdup_printf ("{\"plc_url\": \"%s\"}", url);

  fake.dns.status = WF_ERR_NOT_FOUND;
  fake.dns.qname = "_atproto.alice.test";
  fake.well_known_status = WF_ERR_HTTP;
  fake.plc_url = url;
  fake.doc = DID_DOC;
  fake.seen = g_ptr_array_new_with_free_func (g_free);
  wf_handle_set_dns_txt_resolver (am_test_fake_dns_txt, &fake.dns);
  am_atproto_set_transport_handler_for_test (fake_handle_xrpc, &fake);

  make_parent_dir (path);
  g_file_set_contents (path, config, -1, NULL);
  g_assert_cmpint (cli ("set", "alice.test", NULL), ==, EX_USAGE);
  {
    GVariant *cfg = config_now ();
    const gchar *did = NULL;

    g_assert_false (g_variant_lookup (cfg, "did", "&s", &did));
    g_variant_unref (cfg);
  }
  g_assert_true (handle_fake_seen (&fake, "/.well-known/atproto-did"));
  g_assert_true (handle_fake_seen (&fake, "/xrpc/com.atproto.identity.resolveHandle?"));

  handle_fake_clear (&fake);
  g_free (config);
  g_free (url);
  am_fake_server_free (plc);
  g_free (path);
  g_free (root);
}

static void
test_unresolvable_handle_lookup_fails (void)
{
  g_test_trap_subprocess ("/cli/handle/unresolvable-lookup-fails/child", 0, 0);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stderr ("*Give your account's DID instead*");
}

/* Options.test_empty_resolver_disables_fallback: an empty resolver_url in the config
 * sends no resolveHandle request; the default (no resolver_url) does. */
static void
test_empty_resolver_disables_fallback_child (void)
{
  gchar *root;
  gchar *path;
  gchar *url;
  gchar *config;
  GVariant *cfg;
  const gchar *did = NULL;
  AmFakeServer *plc;
  HandleFake fake = { 0 };

  if (!g_test_subprocess ())
    return;
  root = fresh_home ();
  path = am_cli_config_path ();
  plc = am_fake_server_new (NULL, NULL);
  url = am_fake_server_url (plc);

  fake.dns.status = WF_ERR_NOT_FOUND;
  fake.dns.qname = "_atproto.alice.test";
  fake.well_known_status = WF_ERR_HTTP;
  fake.plc_url = url;
  fake.doc = DID_DOC;
  fake.resolver_body = "{\"did\":\"" DID "\"}";
  fake.seen = g_ptr_array_new_with_free_func (g_free);
  wf_handle_set_dns_txt_resolver (am_test_fake_dns_txt, &fake.dns);
  am_atproto_set_transport_handler_for_test (fake_handle_xrpc, &fake);
  make_parent_dir (path);

  config = g_strdup_printf ("{\"plc_url\": \"%s\", \"resolver_url\": \"\"}", url);
  g_file_set_contents (path, config, -1, NULL);
  g_assert_cmpint (cli ("set", "alice.test", NULL), ==, EX_USAGE);
  g_assert_false (handle_fake_seen (&fake, "/xrpc/com.atproto.identity.resolveHandle?"));
  g_free (config);

  /* The default resolver is used when the config has no resolver_url. */
  g_ptr_array_set_size (fake.seen, 0);
  config = g_strdup_printf ("{\"plc_url\": \"%s\"}", url);
  g_file_set_contents (path, config, -1, NULL);
  g_assert_cmpint (cli ("set", "alice.test", NULL), ==, 0);
  g_assert_true (handle_fake_seen (&fake, "/xrpc/com.atproto.identity.resolveHandle?"));
  cfg = config_now ();
  g_assert_true (g_variant_lookup (cfg, "did", "&s", &did));
  g_assert_cmpstr (did, ==, DID);
  g_variant_unref (cfg);

  handle_fake_clear (&fake);
  g_free (config);
  g_free (url);
  am_fake_server_free (plc);
  g_free (path);
  g_free (root);
}

static void
test_empty_resolver_disables_fallback (void)
{
  g_test_trap_subprocess ("/cli/handle/empty-resolver-disables-fallback/child", 0, 0);
  g_test_trap_assert_passed ();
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

/* ----- the notification poller (daemon_poll, cli-internal.h) -------------- */

/* The poller is driven against two local fakes: a PLC directory (plain HTTP) whose DID
 * documents point at a PDS, and the PDS itself, a TLS fake with a throwaway certificate
 * (account document must name an https PDS). The keyring is the in-memory store. The
 * desktop's Do Not Disturb answer is a stand-in function, so no notification server is
 * needed. Nothing here reaches a real PLC, PDS or account. */
#define DID_NOTE "did:plc:cccccccccccccccccccccccc"
#define POLL_PASSWORD "app-pass"

typedef struct
{
  gchar *notes;      /* listNotifications members, without brackets */
  gchar *login_did;  /* createSession and refreshSession answer with this account */
} PollPds;

typedef struct
{
  gchar *pds_url;    /* the PDS named by every account document */
} PollPlc;

typedef struct
{
  gchar *root;
  gchar *did_a;     /* the account under test, unique to this test */
  gchar *did_b;     /* the account it switches to */
  gchar *state_dir;
  gchar *cert;
  gchar *key;
  gchar *config;     /* the config file the poller reads on every poll */
  gchar *config_dir; /* its directory, created by poll_setup */
  gchar *plc_live;   /* the PLC fake's address */
  gchar *plc_dead;   /* a port with nothing listening */
  PollPds pds_state;
  PollPlc plc_state;
  AmFakeServer *pds;
  AmFakeServer *plc;
  AmKeyring *store;  /* holds the app passwords of the account and the second account */
  Poller *p;
  guint dnd_calls;
  gboolean dnd_answer;
  gboolean hold_fails;
} PollFixture;

static void
handle_poll_pds (const AmFakeRequest *request, AmFakeReply *reply, gpointer user_data)
{
  PollPds *fake = user_data;

  if (g_str_has_prefix (request->target, "/xrpc/com.atproto.server.createSession")
      || g_str_has_prefix (request->target, "/xrpc/com.atproto.server.refreshSession"))
    reply->body = g_strdup_printf ("{\"did\":\"%s\",\"handle\":\"alice.test\","
                                   "\"accessJwt\":\"access1\",\"refreshJwt\":\"refresh1\"}", fake->login_did);
  else if (g_str_has_prefix (request->target, "/xrpc/app.bsky.notification.listNotifications"))
    reply->body = g_strdup_printf ("{\"notifications\":[%s]}", fake->notes != NULL ? fake->notes : "");
  else if (g_str_has_prefix (request->target, "/xrpc/app.bsky.graph.getMutes"))
    reply->body = g_strdup ("{\"mutes\":[]}");
  else if (g_str_has_prefix (request->target, "/xrpc/app.bsky.graph.getBlocks"))
    reply->body = g_strdup ("{\"blocks\":[]}");
  else if (g_str_has_prefix (request->target, "/xrpc/app.bsky.actor.getPreferences"))
    reply->body = g_strdup ("{\"preferences\":[]}");
  else
    {
      reply->status = 404;
      reply->body = g_strdup ("{\"error\":\"NotFound\"}");
      return;
    }
  reply->status = 200;
}

static void
handle_poll_plc (const AmFakeRequest *request, AmFakeReply *reply, gpointer user_data)
{
  PollPlc *fake = user_data;
  const gchar *did = request->target + 1;

  if (request->target[0] != '/' || !g_str_has_prefix (did, "did:plc:"))
    {
      reply->status = 404;
      reply->body = g_strdup ("{}");
      return;
    }
  /* The document names the account it was asked for (the resolver refuses a mismatch). */
  reply->status = 200;
  reply->body = g_strdup_printf ("{\"id\":\"%s\",\"alsoKnownAs\":[\"at://alice.test\"],\"service\":[{"
                                 "\"id\":\"#atproto_pds\",\"type\":\"AtprotoPersonalDataServer\","
                                 "\"serviceEndpoint\":\"%s\"}]}", did, fake->pds_url);
}

/* One notification from DID_NOTE. The minute makes each one distinct. */
static gchar *
poll_note (const gchar *reason, guint minute)
{
  return g_strdup_printf ("{\"uri\":\"at://%s/app.bsky.feed.post/r%u\",\"reason\":\"%s\","
                          "\"indexedAt\":\"2026-12-15T10:%02u:00.000Z\",\"author\":{\"did\":\"%s\","
                          "\"handle\":\"bob.test\",\"displayName\":\"Bob\"},\"record\":{\"text\":\"hi\"}}",
                          DID_NOTE, minute, reason, minute, DID_NOTE);
}

/* Set the notifications the PDS answers with (one note, or a join of two). */
static void
poll_set_notes (PollFixture *f, gchar *notes)
{
  g_free (f->pds_state.notes);
  f->pds_state.notes = notes;
}

static gchar *
poll_two (gchar *first, gchar *second)
{
  gchar *joined = g_strdup_printf ("%s,%s", first, second);

  g_free (first);
  g_free (second);
  return joined;
}

static gchar *
poll_did (gchar letter)
{
  gchar *fill = g_strnfill (24, letter);
  gchar *did = g_strconcat ("did:plc:", fill, NULL);

  g_free (fill);
  return did;
}

static gboolean
poll_fake_dnd (AmNotifier *notifier, gpointer user_data)
{
  PollFixture *f = user_data;

  (void) notifier;
  f->dnd_calls++;
  return f->dnd_answer;
}

/* Write the config the poller reads: the account, the PLC, the CA and the notification types. */
static void
poll_write_config (PollFixture *f, const gchar *did, const gchar *plc, gboolean likes, gboolean reposts)
{
  gchar *text = g_strdup_printf ("{\"did\":\"%s\",\"plc_url\":\"%s\",\"ca_file\":\"%s\","
                                 "\"notification_types\":{\"likes\":%s,\"reposts\":%s}}",
                                 did, plc, f->cert, likes ? "true" : "false", reposts ? "true" : "false");

  g_assert_true (g_file_set_contents (f->config, text, -1, NULL));
  g_free (text);
}

/* Seed the keyring with an app-password session for did (am_session_login stores it). */
static void
poll_seed_account (PollFixture *f, const gchar *did)
{
  AmAtprotoIdentity ident = { 0 };
  AmSession *session;
  GError *error = NULL;

  f->pds_state.login_did = (gchar *) did;
  ident.did = g_strdup (did);
  ident.handle = g_strdup ("alice.test");
  ident.pds = am_fake_server_url (f->pds);
  session = am_session_login (&ident, f->store, POLL_PASSWORD, f->cert, AM_SESSION_DEFAULT_APPVIEW, &error);
  g_assert_no_error (error);
  g_assert_nonnull (session);
  am_session_free (session);
  am_atproto_identity_clear (&ident);
}

static gboolean
poll_setup (PollFixture *f, gchar letter_a, gchar letter_b)
{
  gchar *tls = NULL;
  GError *error = NULL;

  memset (f, 0, sizeof *f);
  f->did_a = poll_did (letter_a);
  f->did_b = poll_did (letter_b);
  f->root = fresh_home ();
  f->state_dir = g_build_filename (f->root, "state", "atmosphere-desktop", NULL);
  g_mkdir_with_parents (f->state_dir, 0755);
  tls = g_build_filename (f->root, "tls", NULL);
  g_mkdir_with_parents (tls, 0755);
  f->cert = g_build_filename (tls, "cert.pem", NULL);
  f->key = g_build_filename (tls, "key.pem", NULL);
  g_free (tls);
  if (!am_test_make_certificate (f->cert, f->key, "IP:127.0.0.1"))
    return FALSE;

  f->config = am_cli_config_path ();
  f->config_dir = g_path_get_dirname (f->config);
  g_mkdir_with_parents (f->config_dir, 0755);
  f->pds = am_fake_server_new_tls (handle_poll_pds, &f->pds_state, f->cert, f->key);
  f->plc = am_fake_server_new (handle_poll_plc, &f->plc_state);
  f->plc_state.pds_url = am_fake_server_url (f->pds);
  f->plc_live = am_fake_server_url (f->plc);
  f->plc_dead = g_strdup ("http://127.0.0.1:1");

  f->store = am_keyring_new_memory ();
  poll_seed_account (f, f->did_a);
  poll_seed_account (f, f->did_b);

  /* The daemon starts with a config in hand; each poll then rereads the file. */
  poll_write_config (f, f->did_a, f->plc_live, TRUE, TRUE);
  f->p = g_new0 (Poller, 1);
  f->p->state_dir = g_strdup (f->state_dir);
  f->p->cursor = am_notify_cursor_new (f->state_dir, &error);
  g_assert_no_error (error);
  f->p->accounts = am_notify_accounts_new ();
  f->p->cfg = am_cli_load_config (&error);
  g_assert_no_error (error);
  g_assert_nonnull (f->p->cfg);
  f->p->store = f->store;
  f->p->dnd = poll_fake_dnd;
  f->p->dnd_data = f;
  f->dnd_answer = TRUE;
  /* The first poll only sets the cursor (poll_with_notes), so each test starts from a
   * baseline poll with nothing new. What the test then polls is new. */
  /* The error is checked first, so a failure names the cause (a PDS or PLC the fakes did not reach,
   * a keyring the store did not hold) instead of only the return value. */
  {
    gint rc = daemon_poll (f->p, &error);

    g_assert_no_error (error);
    g_assert_cmpint (rc, ==, 0);
  }
  f->dnd_calls = 0;
  return TRUE;
}

static void
poll_teardown (PollFixture *f)
{
  Poller *p = f->p;

  if (p != NULL)
    {
      poller_drop_session (p);
      p->store = NULL; /* borrowed: freed below with the fixture's store */
      am_notify_cursor_free (p->cursor);
      am_notify_accounts_free (p->accounts);
      if (p->cfg != NULL)
        g_variant_unref (p->cfg);
      g_free (p->state_dir);
      g_free (p);
    }
  am_fake_server_free (f->pds);
  am_fake_server_free (f->plc);
  am_keyring_free (f->store);
  g_free (f->pds_state.notes);
  g_free (f->plc_state.pds_url);
  g_free (f->plc_live);
  g_free (f->plc_dead);
  g_free (f->config);
  g_free (f->config_dir);
  g_free (f->state_dir);
  g_free (f->cert);
  g_free (f->key);
  g_free (f->did_a);
  g_free (f->did_b);
  g_free (f->root);
}

/* One poll of the daemon, with the config as it is on disk. */
static gint
poll_daemon (PollFixture *f, GError **error)
{
  return daemon_poll (f->p, error);
}

/* How many notifications of reason are held (the state the daemon writes while holding). */
static guint
poll_held (PollFixture *f, const gchar *reason)
{
  AmNotifyCursor *cursor;
  GHashTable *counts = NULL;
  GPtrArray *items = NULL;
  gdouble since = -1;
  GError *error = NULL;
  guint count = 0;
  gpointer value;

  cursor = am_notify_cursor_new (f->state_dir, &error);
  g_assert_no_error (error);
  g_assert_true (am_notify_cursor_load_held (cursor, &counts, &items, &since, &error));
  g_assert_no_error (error);
  am_notify_cursor_free (cursor);
  if (g_hash_table_lookup_extended (counts, reason, NULL, &value))
    count = GPOINTER_TO_UINT (value);
  g_hash_table_unref (counts);
  g_ptr_array_unref (items);
  return count;
}

/* The check command's poll (cmd_notifications_check) passes hold FALSE and shows what
 * is new. Its shown items are recorded by indexedAt. */
static gboolean
poll_check_collect (const AmNotifyItem *item, gpointer user_data, GError **error)
{
  (void) error;
  g_ptr_array_add ((GPtrArray *) user_data, g_strdup (item->indexed_at));
  return TRUE;
}

static gboolean
poll_shown_contains (GPtrArray *shown, const gchar *indexed_at)
{
  guint i;

  for (i = 0; i < shown->len; i++)
    if (g_strcmp0 (g_ptr_array_index (shown, i), indexed_at) == 0)
      return TRUE;
  return FALSE;
}

/* The daemon holds what is new when Do Not Disturb is on, and the check does not. */
static void
test_poller_holds_for_the_daemon_but_not_for_check (void)
{
  PollFixture f;
  GError *error = NULL;
  GPtrArray *shown = g_ptr_array_new_with_free_func (g_free);
  gint n;

  if (!poll_setup (&f, 'c', '2'))
    {
      g_test_skip ("needs openssl to make the test certificate");
      return;
    }
  poll_write_config (&f, f.did_a, f.plc_live, TRUE, TRUE);
  poll_set_notes (&f, poll_note ("like", 1));
  f.dnd_answer = TRUE;

  n = poll_daemon (&f, &error);
  g_assert_no_error (error);
  g_assert_cmpint (n, ==, 1);
  g_assert_cmpuint (poll_held (&f, "like"), ==, 1);

  /* The check's arguments (am_notify_poll with hold FALSE, cmd_notifications_check) show
   * what is new, and release what was held. The note that is new now must be among them. */
  poll_set_notes (&f, poll_two (poll_note ("like", 1), poll_note ("like", 2)));
  n = am_notify_poll (f.p->session, f.p->cursor, "https://bsky.app", poll_check_collect, shown, NULL,
                      f.p->accounts, FALSE, FALSE, f.did_a, &error);
  g_assert_no_error (error);
  g_assert_cmpint (n, >=, 1);
  g_assert_true (poll_shown_contains (shown, "2026-12-15T10:02:00.000Z"));
  g_ptr_array_unref (shown);
  poll_teardown (&f);
}

/* The config is read again on every poll: a change saved after the daemon started is used. */
static void
test_poller_passes_on_the_settings_saved_since_it_started (void)
{
  PollFixture f;
  GError *error = NULL;

  if (!poll_setup (&f, 'd', '3'))
    {
      g_test_skip ("needs openssl to make the test certificate");
      return;
    }
  /* Likes are muted at first, reposts are not. */
  poll_write_config (&f, f.did_a, f.plc_live, FALSE, TRUE);
  poll_set_notes (&f, poll_note ("repost", 1));
  g_assert_cmpint (poll_daemon (&f, &error), ==, 1);
  g_assert_no_error (error);
  g_assert_cmpuint (poll_held (&f, "repost"), ==, 1);

  /* Saved while the daemon runs: now reposts are muted and likes are not. */
  poll_write_config (&f, f.did_a, f.plc_live, TRUE, FALSE);
  poll_set_notes (&f, poll_two (poll_note ("repost", 2), poll_note ("like", 3)));
  g_assert_cmpint (poll_daemon (&f, &error), ==, 1);
  g_assert_no_error (error);
  /* Reposts are muted now: the repost held before is dropped with them, and the like is held. */
  g_assert_cmpuint (poll_held (&f, "repost"), ==, 0);
  g_assert_cmpuint (poll_held (&f, "like"), ==, 1);
  poll_teardown (&f);
}

/* The daemon asks the desktop about Do Not Disturb on every poll, and holds what is new
 * when the answer is yes. */
static void
test_daemon_asks_the_notifier_about_do_not_disturb (void)
{
  PollFixture f;
  GError *error = NULL;

  if (!poll_setup (&f, 'e', '4'))
    {
      g_test_skip ("needs openssl to make the test certificate");
      return;
    }
  poll_write_config (&f, f.did_a, f.plc_live, TRUE, TRUE);
  poll_set_notes (&f, poll_note ("like", 1));
  f.dnd_answer = TRUE;
  g_assert_cmpint (poll_daemon (&f, &error), ==, 1);
  g_assert_no_error (error);
  g_assert_cmpuint (f.dnd_calls, ==, 1);

  poll_set_notes (&f, poll_two (poll_note ("like", 1), poll_note ("like", 2)));
  g_assert_cmpint (poll_daemon (&f, &error), ==, 1);
  g_assert_no_error (error);
  g_assert_cmpuint (f.dnd_calls, ==, 2);
  g_assert_cmpuint (poll_held (&f, "like"), ==, 2);
  poll_teardown (&f);
}

/* A valid change is seen; a half-written file keeps the last good config. */
static void
test_daemon_sees_changes_and_keeps_the_last_good_config (void)
{
  PollFixture f;
  GError *error = NULL;

  if (!poll_setup (&f, 'f', '5'))
    {
      g_test_skip ("needs openssl to make the test certificate");
      return;
    }
  /* Reposts are muted: likes are held. */
  poll_write_config (&f, f.did_a, f.plc_live, TRUE, FALSE);
  poll_set_notes (&f, poll_two (poll_note ("like", 1), poll_note ("repost", 2)));
  g_assert_cmpint (poll_daemon (&f, &error), ==, 1);
  g_assert_no_error (error);
  g_assert_cmpuint (poll_held (&f, "like"), ==, 1);
  g_assert_cmpuint (poll_held (&f, "repost"), ==, 0);

  /* A valid change: likes are muted now, so reposts are held. */
  poll_write_config (&f, f.did_a, f.plc_live, FALSE, TRUE);
  poll_set_notes (&f, poll_two (poll_note ("like", 3), poll_note ("repost", 4)));
  g_assert_cmpint (poll_daemon (&f, &error), ==, 1);
  g_assert_no_error (error);
  g_assert_cmpuint (poll_held (&f, "repost"), ==, 1);

  /* A half-written file: the last good config (likes muted, reposts held) is kept. The like held
   * before went with its type; a new like is muted. With no config at all, it would be held. */
  g_assert_true (g_file_set_contents (f.config, "{\"did\": \"", -1, NULL));
  poll_set_notes (&f, poll_two (poll_note ("like", 5), poll_note ("repost", 6)));
  g_assert_cmpint (poll_daemon (&f, &error), ==, 1);
  g_assert_no_error (error);
  g_assert_cmpuint (poll_held (&f, "like"), ==, 0);
  g_assert_cmpuint (poll_held (&f, "repost"), ==, 2);
  poll_teardown (&f);
}

/* A locked keyring and an unreachable PLC are temporary errors, and the poll recovers
 * once they are back. */
static void
test_locked_keyring_and_offline_are_temporary_then_recover (void)
{
  PollFixture f;
  GError *error = NULL;
  const gchar *old_bus = g_getenv ("DBUS_SESSION_BUS_ADDRESS");
  gchar *old_bus_copy = old_bus != NULL ? g_strdup (old_bus) : NULL;
  gchar *no_bus;
  gchar *bus_address;
  gint n;

  if (!poll_setup (&f, 'g', '6'))
    {
      g_test_skip ("needs openssl to make the test certificate");
      return;
    }
  poll_write_config (&f, f.did_a, f.plc_live, TRUE, TRUE);
  poll_set_notes (&f, poll_note ("like", 1));

  /* Locked: the poller has no store and the session bus points at nothing, so the
   * Secret Service cannot be reached. The real keyring is never opened here. */
  poller_drop_session (f.p); /* a fresh start: the session from the baseline poll is not used */
  no_bus = g_build_filename (f.root, "no-bus", NULL);
  bus_address = g_strconcat ("unix:path=", no_bus, NULL);
  g_setenv ("DBUS_SESSION_BUS_ADDRESS", bus_address, TRUE);
  g_free (bus_address);
  f.p->store = NULL;
  n = poll_daemon (&f, &error);
  g_assert_cmpint (n, ==, -1);
  g_assert_true (am_atproto_error_is_temporary (error));
  g_clear_error (&error);
  g_assert_null (f.p->session);

  /* The keyring is back, but the PLC cannot be reached. The second account is used: libwolfram
   * caches a DID document for the process, and the first account's was resolved by the baseline. */
  if (old_bus_copy != NULL)
    g_setenv ("DBUS_SESSION_BUS_ADDRESS", old_bus_copy, TRUE);
  else
    g_unsetenv ("DBUS_SESSION_BUS_ADDRESS");
  f.p->store = f.store;
  poll_write_config (&f, f.did_b, f.plc_dead, TRUE, TRUE);
  n = poll_daemon (&f, &error);
  g_assert_cmpint (n, ==, -1);
  g_assert_true (am_atproto_error_is_temporary (error));
  g_clear_error (&error);

  /* Both are back: the second account's first poll only sets its cursor, then a note is held. */
  poll_write_config (&f, f.did_b, f.plc_live, TRUE, TRUE);
  poll_set_notes (&f, NULL);
  n = poll_daemon (&f, &error);
  g_assert_no_error (error);
  g_assert_cmpint (n, ==, 0);
  poll_set_notes (&f, poll_note ("like", 1));
  n = poll_daemon (&f, &error);
  g_assert_no_error (error);
  g_assert_cmpint (n, ==, 1);
  g_assert_cmpuint (poll_held (&f, "like"), ==, 1);

  g_free (no_bus);
  g_free (old_bus_copy);
  poll_teardown (&f);
}

/* A poll for another linked account drops the session and opens the new one. */
static void
test_poller_switches_to_a_newly_linked_account (void)
{
  PollFixture f;
  GError *error = NULL;

  if (!poll_setup (&f, 'h', '7'))
    {
      g_test_skip ("needs openssl to make the test certificate");
      return;
    }
  poll_write_config (&f, f.did_a, f.plc_live, TRUE, TRUE);
  poll_set_notes (&f, poll_note ("like", 1));
  g_assert_cmpint (poll_daemon (&f, &error), ==, 1);
  g_assert_no_error (error);
  g_assert_cmpstr (f.p->session_did, ==, f.did_a);

  /* Another account: its state is dropped on bind, so its first poll only sets its cursor.
   * The note that comes after is the one held, and the first account's hold is gone. */
  poll_write_config (&f, f.did_b, f.plc_live, TRUE, TRUE);
  poll_set_notes (&f, NULL);
  g_assert_cmpint (poll_daemon (&f, &error), ==, 0);
  g_assert_no_error (error);
  g_assert_cmpstr (f.p->session_did, ==, f.did_b);
  g_assert_cmpstr (am_session_did (f.p->session), ==, f.did_b);
  poll_set_notes (&f, poll_note ("like", 2));
  g_assert_cmpint (poll_daemon (&f, &error), ==, 1);
  g_assert_no_error (error);
  g_assert_cmpuint (poll_held (&f, "like"), ==, 1);
  poll_teardown (&f);
}


/* ----- the check command's credential seam (cli_check_keyring_open) ------- */

/* The check opens its store through cli_check_keyring_open. The fake copies the account's
 * entry out of check_source (the fixture's store, or an empty one) into a fresh in-memory
 * store, because the check frees the store it opens. Nothing here touches the Secret Service. */
static AmKeyring *check_source;
static gchar *check_did;
static guint check_opens;

static AmKeyring *
fake_check_keyring (GError **error)
{
  AmKeyring *store = am_keyring_new_memory ();
  GError *local = NULL;
  GVariant *secret;

  (void) error;
  check_opens++;
  secret = am_keyring_load (check_source, check_did, &local);
  g_assert_no_error (local);
  if (secret != NULL)
    {
      g_assert_true (am_keyring_save (store, check_did, secret, &local));
      g_assert_no_error (local);
      g_variant_unref (secret);
    }
  return store;
}

/* Everything under root as one string (names and contents), so two snapshots compare equal
 * only when nothing was created, changed or removed in between. */
static void
tree_dump_into (const gchar *dir, GString *out)
{
  GDir *d = g_dir_open (dir, 0, NULL);
  const gchar *name;

  g_assert_nonnull (d);
  while ((name = g_dir_read_name (d)) != NULL)
    {
      gchar *path = g_build_filename (dir, name, NULL);

      if (g_file_test (path, G_FILE_TEST_IS_DIR))
        {
          g_string_append_printf (out, "dir %s\n", path);
          tree_dump_into (path, out);
        }
      else
        {
          gchar *text = NULL;
          gsize len = 0;

          g_assert_true (g_file_get_contents (path, &text, &len, NULL));
          g_string_append_printf (out, "file %s %" G_GSIZE_FORMAT "\n", path, len);
          g_string_append_len (out, text, (gssize) len);
          g_free (text);
        }
      g_free (path);
    }
  g_dir_close (d);
}

static GString *
tree_dump (const gchar *root)
{
  GString *out = g_string_new (NULL);

  tree_dump_into (root, out);
  return out;
}

/* stdout and stderr go to a file while the check runs, so the test can read what it printed. */
static gint saved_fds[2] = { -1, -1 };

static void
capture_begin (const gchar *path)
{
  gint fd;

  fflush (stdout);
  fflush (stderr);
  saved_fds[0] = dup (STDOUT_FILENO);
  saved_fds[1] = dup (STDERR_FILENO);
  fd = g_open (path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  g_assert_cmpint (fd, >=, 0);
  g_assert_cmpint (dup2 (fd, STDOUT_FILENO), ==, STDOUT_FILENO);
  g_assert_cmpint (dup2 (fd, STDERR_FILENO), ==, STDERR_FILENO);
  close (fd);
}

static void
capture_end (void)
{
  fflush (stdout);
  fflush (stderr);
  dup2 (saved_fds[0], STDOUT_FILENO);
  dup2 (saved_fds[1], STDERR_FILENO);
  close (saved_fds[0]);
  close (saved_fds[1]);
  saved_fds[0] = saved_fds[1] = -1;
}

/* Run one check of the fixture's account with the given store behind the seam. */
static gint
check_with_source (PollFixture *f, AmKeyring *source, gchar **printed)
{
  g_autofree gchar *dir = g_dir_make_tmp ("am-check-out-XXXXXX", NULL);
  g_autofree gchar *path = g_build_filename (dir, "out.txt", NULL);
  CliGlobal g = { 0 };
  gint rc;

  check_source = source;
  check_did = f->did_a;
  check_opens = 0;
  cli_check_keyring_open = fake_check_keyring;
  capture_begin (path);
  rc = cmd_notifications_check (&g, f->p->cfg);
  capture_end ();
  cli_check_keyring_open = am_keyring_new;
  g_assert_cmpuint (check_opens, ==, 1);
  g_file_get_contents (path, printed, NULL, NULL);
  g_unlink (path);
  g_rmdir (dir);
  return rc;
}

/* (a) A valid session passes: the check signs in from the store and shows what is new. */
static void
test_check_valid_session_passes (void)
{
  PollFixture f;
  gchar *printed = NULL;
  gint rc;

  if (!poll_setup (&f, 'k', 'a'))
    {
      g_test_skip ("needs openssl to make the test certificate");
      return;
    }
  poll_set_notes (&f, poll_note ("like", 1));
  rc = check_with_source (&f, f.store, &printed);
  g_assert_cmpint (rc, ==, 0);
  g_assert_nonnull (printed);
  g_assert_cmpstr (printed, !=, "");
  g_assert_null (strstr (printed, "No new notifications."));
  g_free (printed);
  poll_teardown (&f);
}

/* (b) A missing credential is an error, and the check writes nothing: no config, cursor or
 * state file is created or changed, and no store entry is made. */
static void
test_check_missing_credential_writes_nothing (void)
{
  PollFixture f;
  AmKeyring *empty = am_keyring_new_memory ();
  GString *before;
  GString *after;
  gchar *printed = NULL;
  gint rc;

  if (!poll_setup (&f, 'i', '8'))
    {
      g_test_skip ("needs openssl to make the test certificate");
      return;
    }
  poll_set_notes (&f, poll_note ("like", 1));
  before = tree_dump (f.root);
  rc = check_with_source (&f, empty, &printed);
  after = tree_dump (f.root);

  g_assert_cmpint (rc, ==, EX_NOPERM);
  g_assert_nonnull (strstr (printed, "not signed in as"));
  g_assert_cmpstr (before->str, ==, after->str);

  g_string_free (before, TRUE);
  g_string_free (after, TRUE);
  g_free (printed);
  am_keyring_free (empty);
  poll_teardown (&f);
}

/* (c) The credential is never written to a file, a log line or the command line. The
 * fixture's password and tokens are searched for in the output, in every file under the
 * fresh HOME, and in this process's argv. */
/* True when needle occurs in the haystack of len bytes (a plain byte search). */
static gboolean
bytes_contain (const gchar *haystack, gsize len, const gchar *needle)
{
  gsize n = strlen (needle);
  gsize i;

  for (i = 0; n <= len && i <= len - n; i++)
    if (memcmp (haystack + i, needle, n) == 0)
      return TRUE;
  return FALSE;
}

static void
test_check_never_writes_the_secret (void)
{
  PollFixture f;
  gchar *printed = NULL;
  gchar *cmdline = NULL;
  gsize cmdline_len = 0;
  GString *files;
  gint rc;

  if (!poll_setup (&f, 'j', '9'))
    {
      g_test_skip ("needs openssl to make the test certificate");
      return;
    }
  poll_set_notes (&f, poll_note ("like", 1));
  rc = check_with_source (&f, f.store, &printed);
  g_assert_cmpint (rc, ==, 0);

  g_assert_null (strstr (printed, POLL_PASSWORD));
  g_assert_null (strstr (printed, "access1"));
  g_assert_null (strstr (printed, "refresh1"));

  files = tree_dump (f.root);
  g_assert_null (strstr (files->str, POLL_PASSWORD));
  g_assert_null (strstr (files->str, "access1"));
  g_assert_null (strstr (files->str, "refresh1"));
  g_string_free (files, TRUE);

  if (g_file_get_contents ("/proc/self/cmdline", &cmdline, &cmdline_len, NULL))
    {
      g_assert_false (bytes_contain (cmdline, cmdline_len, POLL_PASSWORD));
      g_assert_false (bytes_contain (cmdline, cmdline_len, "access1"));
      g_free (cmdline);
    }

  g_free (printed);
  poll_teardown (&f);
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
  g_test_add_func ("/cli/handle/is-resolved-when-possible/child", test_handle_is_resolved_when_possible_child);
  g_test_add_func ("/cli/handle/is-resolved-when-possible", test_handle_is_resolved_when_possible);
  g_test_add_func ("/cli/handle/unresolvable-asks-for-did/child", test_unresolvable_handle_asks_for_did_child);
  g_test_add_func ("/cli/handle/unresolvable-asks-for-did", test_unresolvable_handle_asks_for_did);
  g_test_add_func ("/cli/handle/lookup-offline-is-temporary/child", test_handle_lookup_offline_is_temporary_child);
  g_test_add_func ("/cli/handle/lookup-offline-is-temporary", test_handle_lookup_offline_is_temporary);
  g_test_add_func ("/cli/handle/unresolvable-lookup-fails/child", test_unresolvable_handle_lookup_fails_child);
  g_test_add_func ("/cli/handle/unresolvable-lookup-fails", test_unresolvable_handle_lookup_fails);
  g_test_add_func ("/cli/handle/empty-resolver-disables-fallback/child", test_empty_resolver_disables_fallback_child);
  g_test_add_func ("/cli/handle/empty-resolver-disables-fallback", test_empty_resolver_disables_fallback);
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
  g_test_add_func ("/cli/poller/holds-for-the-daemon-not-for-check", test_poller_holds_for_the_daemon_but_not_for_check);
  g_test_add_func ("/cli/check/valid-session-passes", test_check_valid_session_passes);
  g_test_add_func ("/cli/check/missing-credential-writes-nothing", test_check_missing_credential_writes_nothing);
  g_test_add_func ("/cli/check/never-writes-the-secret", test_check_never_writes_the_secret);
  g_test_add_func ("/cli/poller/passes-on-settings-saved-since-start", test_poller_passes_on_the_settings_saved_since_it_started);
  g_test_add_func ("/cli/poller/asks-the-notifier-about-do-not-disturb", test_daemon_asks_the_notifier_about_do_not_disturb);
  g_test_add_func ("/cli/poller/sees-changes-keeps-last-good-config", test_daemon_sees_changes_and_keeps_the_last_good_config);
  g_test_add_func ("/cli/poller/locked-keyring-and-offline-are-temporary", test_locked_keyring_and_offline_are_temporary_then_recover);
  g_test_add_func ("/cli/poller/switches-to-a-newly-linked-account", test_poller_switches_to_a_newly_linked_account);
  return g_test_run ();
}
