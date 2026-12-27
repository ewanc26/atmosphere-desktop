/* Tests for the C sync module (src/sync.c), ported from the Python sync tests.
 *
 * Nothing real is contacted. The PLC directory and the PDS are one local HTTPS fake on
 * 127.0.0.1 (am-fake-server, with a throwaway self-signed certificate made for each run).
 * AccountsService is a fake org.freedesktop.Accounts on the private bus that
 * tests/c/private-bus.sh sets up, never the host's. The no-write test checks that every
 * request the module makes to the PDS is a GET. Handle lookups use libwolfram's DNS TXT
 * resolver seam and XRPC transport handler seam, never real DNS or HTTP. */
#define _DEFAULT_SOURCE  /* symlink and flock are POSIX, not C11 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <wolfram/identity.h>
#include <wolfram/repo/cid.h>

#include "accounts.h"
#include "atproto.h"
#include "sync.h"
#include "am-error.h"
#include "am-fake-accounts.h"
#include "am-fake-server.h"
#include "am-test-util.h"

#define DID "did:plc:aaaaaaaaaaaaaaaaaaaaaaaa"
#define OTHER_DID "did:plc:bbbbbbbbbbbbbbbbbbbbbbbb"
#define DOC_PATH "/" DID
#define RECORD_PATH "/xrpc/com.atproto.repo.getRecord"
#define STATUS_PATH "/xrpc/com.atproto.sync.getRepoStatus"
#define BLOB_PATH "/xrpc/com.atproto.sync.getBlob"

typedef struct
{
  gchar *root;             /* throwaway directory for everything */
  AmSyncPaths paths;       /* state_dir and home, under root */
  gchar *cert;
  gchar *key;
  AmFakeServer *server;
  gchar *base;             /* https://127.0.0.1:PORT: the PLC directory, and the PDS at first */
  AmFakeServer *server2;   /* a second PDS, for migration */
  gchar *base2;
  gchar *pds;              /* the serviceEndpoint the DID document names */
  AmAtprotoClient *client;
  AmFakeAccounts *fake;    /* NULL when AccountsService is not used */
  AmAccounts *accounts;    /* NULL when AccountsService is not used */
  const gchar *claimed_handle; /* alsoKnownAs handle in the DID document (wire handler) */

  /* What the fake PDS serves. Changed between runs, never during one. */
  gchar *name;             /* displayName, or NULL */
  gchar *cid;              /* avatar CID, or NULL */
  GBytes *blob;            /* the bytes for cid */
  gboolean active;         /* the repo's active flag */
  gboolean profile_missing;
  guint blob_status;       /* 0: serve the blob; otherwise this HTTP status */
} Fixture;

static gchar *
cid_of (GBytes *bytes)
{
  wf_cid cid;
  gsize len = 0;
  const guint8 *data = g_bytes_get_data (bytes, &len);
  char *text;
  gchar *out;

  g_assert_cmpint (wf_cid_of_bytes (data, len, &cid), ==, WF_OK);
  text = wf_cid_to_string (&cid);
  out = g_strdup (text);
  free (text);
  return out;
}

/* A small solid PNG, encoded by GdkPixbuf. */
static GBytes *
make_png (guint32 rgba)
{
  GdkPixbuf *pix = gdk_pixbuf_new (GDK_COLORSPACE_RGB, FALSE, 8, 4, 4);
  gchar *buf = NULL;
  gsize len = 0;
  GError *error = NULL;

  gdk_pixbuf_fill (pix, rgba);
  g_assert_true (gdk_pixbuf_save_to_bufferv (pix, &buf, &len, "png", NULL, NULL, &error));
  g_assert_no_error (error);
  g_object_unref (pix);
  return g_bytes_new_take (buf, len);
}

static GBytes *
bytes_of (const gchar *text)
{
  return g_bytes_new (text, strlen (text));
}

/* Serve the avatar bytes given, and the CID of those bytes. Takes ownership of bytes. */
static void
set_avatar (Fixture *f, GBytes *bytes)
{
  g_clear_pointer (&f->blob, g_bytes_unref);
  f->blob = bytes;
  g_free (f->cid);
  f->cid = cid_of (bytes);
}

/* The PDS and PLC fake: a DID document, the profile record, repo status and blobs. */
static void
handle_pds (const AmFakeRequest *request, AmFakeReply *reply, gpointer data)
{
  Fixture *f = data;

  if (g_strcmp0 (request->target, DOC_PATH) == 0)
    {
      reply->body = g_strdup_printf ("{\"id\":\"%s\",\"service\":[{\"id\":\"#atproto_pds\","
                                     "\"type\":\"AtprotoPersonalDataServer\","
                                     "\"serviceEndpoint\":\"%s\"}]}", DID, f->pds);
      reply->status = 200;
    }
  else if (g_str_has_prefix (request->target, RECORD_PATH))
    {
      if (f->profile_missing || !f->active)
        {
          reply->status = 404;
          reply->body = g_strdup ("{\"error\":\"RecordNotFound\"}");
        }
      else
        {
          GString *json = g_string_new ("{\"value\":{");
          gboolean first = TRUE;

          if (f->name != NULL)
            {
              g_string_append_printf (json, "\"displayName\":\"%s\"", f->name);
              first = FALSE;
            }
          if (f->cid != NULL)
            {
              g_string_append_printf (json, "%s\"avatar\":{\"$type\":\"blob\",\"ref\":{\"$link\":\"%s\"},"
                                      "\"mimeType\":\"image/png\",\"size\":%zu}",
                                      first ? "" : ",", f->cid, f->blob != NULL ? g_bytes_get_size (f->blob) : 0);
            }
          g_string_append (json, "}}");
          reply->status = 200;
          reply->body = g_string_free (json, FALSE);
        }
    }
  else if (g_str_has_prefix (request->target, STATUS_PATH))
    {
      reply->status = 200;
      reply->body = g_strdup_printf ("{\"active\":%s,\"status\":\"%s\"}", f->active ? "true" : "false",
                                     f->active ? "active" : "deactivated");
    }
  else if (g_str_has_prefix (request->target, BLOB_PATH))
    {
      if (f->blob_status != 0)
        {
          reply->status = f->blob_status;
          reply->body = g_strdup ("{\"error\":\"InternalServerError\"}");
        }
      else if (f->blob != NULL)
        {
          reply->status = 200;
          reply->body = g_memdup2 (g_bytes_get_data (f->blob, NULL), g_bytes_get_size (f->blob));
          reply->body_len = g_bytes_get_size (f->blob);
        }
      else
        {
          reply->status = 404;
          reply->body = g_strdup ("{\"error\":\"BlobNotFound\"}");
        }
    }
  else
    {
      reply->status = 404;
      reply->body = g_strdup ("{\"error\":\"NotFound\"}");
    }
}

/* Test-only transport handler for the renamed-handle case: answers the .well-known
 * lookup after DNS TXT returns WF_ERR_NOT_FOUND, serves the DID document with the
 * handle the test claims, and delegates every other request to the local fake. */
static wf_status
handle_wire (void *userdata, const char *method, const char *url,
             const char *content_type, const char *body, size_t body_len,
             const wf_http_header *headers, size_t header_count, wf_response *out)
{
  Fixture *f = userdata;
  wf_status status;

  (void) content_type;
  (void) body;
  (void) body_len;
  (void) headers;
  (void) header_count;
  if (g_str_has_suffix (url, "/.well-known/atproto-did"))
    return am_test_wire_reply (out, 200, DID "\n");
  if (g_str_has_suffix (url, "/" DID))
    {
      gchar *doc = g_strdup_printf ("{\"id\":\"%s\",\"alsoKnownAs\":[\"at://%s\"],"
                                    "\"service\":[{\"id\":\"#atproto_pds\","
                                    "\"type\":\"AtprotoPersonalDataServer\","
                                    "\"serviceEndpoint\":\"%s\"}]}",
                                    DID, f->claimed_handle, f->pds);

      status = am_test_wire_reply (out, 200, doc);
      g_free (doc);
      return status;
    }
  if (g_str_has_prefix (url, f->base))
    {
      AmFakeRequest req = { 0 };
      AmFakeReply rep = { 0 };
      gsize len;

      req.method = (gchar *) method;
      req.target = (gchar *) (url + strlen (f->base));
      req.headers = NULL;
      req.body = "";
      req.body_len = 0;
      handle_pds (&req, &rep, f);
      len = rep.body != NULL ? (rep.body_len != 0 ? rep.body_len : strlen (rep.body)) : 0;
      memset (out, 0, sizeof *out);
      out->status = (long) rep.status;
      if (rep.body != NULL)
        {
          out->body = malloc (len + 1);
          if (out->body == NULL)
            {
              g_free (rep.headers);
              g_free (rep.body);
              return WF_ERR_ALLOC;
            }
          memcpy (out->body, rep.body, len);
          out->body[len] = '\0';
          out->body_len = len;
        }
      status = rep.status >= 200 && rep.status < 300 ? WF_OK : WF_ERR_HTTP;
      g_free (rep.headers);
      g_free (rep.body);
      return status;
    }
  return am_test_wire_reply (out, 404, "{\"error\":\"NotFound\"}");
}

static void
fixture_setup (Fixture *f, gconstpointer unused)
{
  gchar *home;
  GError *error = NULL;

  (void) unused;
  {
    gchar *openssl = g_find_program_in_path ("openssl");

    if (openssl == NULL)
      g_test_skip ("needs openssl to make the test certificate");
    g_free (openssl);
  }
  if (!am_fake_accounts_private_bus_ready ())
    g_test_skip ("needs a private bus (tests/c/private-bus.sh)");

  f->root = g_dir_make_tmp ("am-sync-XXXXXX", &error);
  g_assert_no_error (error);
  f->cert = g_build_filename (f->root, "cert.pem", NULL);
  f->key = g_build_filename (f->root, "key.pem", NULL);
  g_assert_true (am_test_make_certificate (f->cert, f->key, "IP:127.0.0.1"));

  home = g_build_filename (f->root, "home", NULL);
  g_mkdir_with_parents (home, 0755);
  f->paths.home = home;
  f->paths.state_dir = g_build_filename (f->root, "state", NULL);

  f->server = am_fake_server_new_tls (handle_pds, f, f->cert, f->key);
  f->base = am_fake_server_url (f->server);
  f->pds = g_strdup (f->base);
  wf_did_cache_clear ();
  f->client = am_atproto_client_new (f->base, NULL, f->cert);

  f->name = g_strdup ("Alice");
  f->claimed_handle = "alice.test";
  f->active = TRUE;
  f->profile_missing = FALSE;
  f->blob_status = 0;
  set_avatar (f, make_png (0xff0000ff));

  f->fake = am_fake_accounts_start ("", "");
  f->accounts = am_accounts_new (&error);
  g_assert_no_error (error);
}

static void
remove_tree (const gchar *path)
{
  if (g_file_test (path, G_FILE_TEST_IS_DIR) && !g_file_test (path, G_FILE_TEST_IS_SYMLINK))
    {
      GDir *dir = g_dir_open (path, 0, NULL);
      const gchar *name;

      while (dir != NULL && (name = g_dir_read_name (dir)) != NULL)
        {
          gchar *child = g_build_filename (path, name, NULL);

          remove_tree (child);
          g_free (child);
        }
      if (dir != NULL)
        g_dir_close (dir);
      g_rmdir (path);
    }
  else
    g_unlink (path);
}

static void
fixture_teardown (Fixture *f, gconstpointer unused)
{
  (void) unused;
  if (f->root == NULL)
    return;
  am_accounts_free (f->accounts);
  if (f->fake != NULL)
    am_fake_accounts_stop (f->fake);
  am_atproto_client_free (f->client);
  am_atproto_set_transport_handler_for_test (NULL, NULL);
  wf_handle_set_dns_txt_resolver (NULL, NULL);
  am_fake_server_free (f->server);
  am_fake_server_free (f->server2);
  g_free (f->base2);
  g_free (f->pds);
  g_bytes_unref (f->blob);
  g_free (f->name);
  g_free (f->cid);
  g_free (f->base);
  g_free (f->cert);
  g_free (f->key);
  g_free (f->paths.home);
  g_free (f->paths.state_dir);
  remove_tree (f->root);
  g_free (f->root);
}

static gboolean
run_sync (Fixture *f, gboolean dry_run, gboolean force, AmSyncResult *result, GError **error)
{
  return am_sync_run (DID, f->client, f->accounts, &f->paths, dry_run, force, result, error);
}

/* Run a sync that must succeed, and return its result for the caller to clear. */
static void
sync_ok (Fixture *f, AmSyncResult *result, gboolean dry_run)
{
  GError *error = NULL;

  am_sync_result_init (result);
  g_assert_true (run_sync (f, dry_run, FALSE, result, &error));
  g_assert_no_error (error);
}

static GBytes *
file_bytes (const gchar *path)
{
  gchar *text = NULL;
  gsize len = 0;
  GBytes *bytes;

  g_assert_true (g_file_get_contents (path, &text, &len, NULL));
  bytes = g_bytes_new_take (text, len);
  return bytes;
}

static gboolean
bytes_equal (GBytes *bytes, GBytes *other)
{
  return g_bytes_equal (bytes, other);
}

/* Assert a string value in a loaded state (NULL for null or absent). */
static void
assert_state (GVariant *state, const gchar *key, const gchar *expected)
{
  gchar *value = am_sync_state_string (state, key);

  g_assert_cmpstr (value, ==, expected);
  g_free (value);
}

static gchar *
state_path (Fixture *f)
{
  return am_sync_paths_state_file (&f->paths);
}

static gchar *
icon_path (Fixture *f)
{
  return am_sync_paths_avatar_file (&f->paths);
}

static gchar *
face_path (Fixture *f)
{
  return am_sync_paths_face (&f->paths);
}

/* The error at index i of a result, checked against a domain and code. */
static void
assert_error_at (GPtrArray *errors, guint i, GQuark domain, gint code)
{
  const GError *error = g_ptr_array_index (errors, i);

  g_assert_nonnull (error);
  g_assert_error (error, domain, code);
}

static gchar *
live_name (Fixture *f)
{
  gchar *name;

  g_mutex_lock (&f->fake->lock);
  name = g_strdup (f->fake->real_name);
  g_mutex_unlock (&f->fake->lock);
  return name;
}

static gchar *
live_icon (Fixture *f)
{
  gchar *icon;

  g_mutex_lock (&f->fake->lock);
  icon = g_strdup (f->fake->icon_file);
  g_mutex_unlock (&f->fake->lock);
  return icon;
}

/* Assert the picture path AccountsService holds (IconFile). */
static void
assert_live_icon (Fixture *f, const gchar *expected)
{
  gchar *icon = live_icon (f);

  g_assert_cmpstr (icon, ==, expected);
  g_free (icon);
}

static guint
account_writes (Fixture *f)
{
  guint n;

  g_mutex_lock (&f->fake->lock);
  n = f->fake->writes->len;
  g_mutex_unlock (&f->fake->lock);
  return n;
}

static void
clear_writes (Fixture *f)
{
  g_mutex_lock (&f->fake->lock);
  g_ptr_array_set_size (f->fake->writes, 0);
  g_mutex_unlock (&f->fake->lock);
}

static void
state_load (Fixture *f, GVariant **state)
{
  *state = am_sync_load_state (&f->paths, NULL);
}

/* Changes recorded in a result, joined with ";" for an easy comparison. */
static gchar *
joined (GPtrArray *items)
{
  GString *out = g_string_new (NULL);
  guint i;

  for (i = 0; i < items->len; i++)
    g_string_append_printf (out, "%s%s", i ? ";" : "", (const gchar *) g_ptr_array_index (items, i));
  return g_string_free (out, FALSE);
}

static void
test_normalise_name (void)
{
  static const struct { const gchar *raw; const gchar *want; } cases[] = {
    { "Smith, John", "Smith John" },
    { "Ewan: dev", "Ewan dev" },
    { "line1\nline2", "line1 line2" },
    { "tab\there\r\n", "tab here" },
    { "a b c\xc2\x85" "d", "a b c d" },
    { "\xe2\x80\xae" "evil\xe2\x80\xac name", "evil name" },
    { "  spaced   out  ", "spaced out" },
    { "\xf0\x9f\xa6\x8b \xc3\x89milie \xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb",
      "\xf0\x9f\xa6\x8b \xc3\x89milie \xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb" },
    { ",,::", NULL },
    { "", NULL },
    { NULL, NULL },
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      gchar *got = am_sync_normalise_name (cases[i].raw);

      g_assert_cmpstr (got, ==, cases[i].want);
      g_free (got);
    }
}

static void
test_sha256_and_missing (void)
{
  const guint8 abc[] = "abc";
  gchar *digest = am_sync_sha256 (abc, 3);
  gchar *missing;
  GError *error = NULL;

  g_assert_cmpstr (digest, ==, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  g_free (digest);
  missing = am_sync_file_sha256 ("/nonexistent/am-sync-test/face", &error);
  g_assert_no_error (error);
  g_assert_cmpstr (missing, ==, AM_SYNC_MISSING);
  g_free (missing);
}

static void
test_prepare_image (void)
{
  GBytes *png = make_png (0x336699ff);
  GBytes *out;
  GError *error = NULL;
  gsize len = 0;
  const guint8 *data = g_bytes_get_data (png, &len);

  /* A good, small PNG passes through untouched. */
  out = am_sync_prepare_image (data, len, &error);
  g_assert_no_error (error);
  g_assert_true (bytes_equal (out, png));
  g_bytes_unref (out);

  /* Truncated data is rejected before it is decoded. */
  out = am_sync_prepare_image (data, len - 20, &error);
  g_assert_null (out);
  g_assert_error (error, AM_ERROR, AM_ERROR_SYNC);
  g_clear_error (&error);

  /* Not an image at all. */
  out = am_sync_prepare_image ((const guint8 *) "<html>error page</html>", 23, &error);
  g_assert_null (out);
  g_assert_error (error, AM_ERROR, AM_ERROR_SYNC);
  g_clear_error (&error);
  g_bytes_unref (png);
}

/* Python test_pixbuf_converts_and_rejects: a format Bluesky never serves (BMP) is converted to a
 * PNG no larger than 512 px on its longest side (2000x1000 becomes 512x256). */
static void
test_prepare_image_converts_and_scales (void)
{
  GdkPixbuf *pix = gdk_pixbuf_new (GDK_COLORSPACE_RGB, FALSE, 8, 2000, 1000);
  GError *error = NULL;
  gchar *bmp = NULL;
  gsize bmp_len = 0;
  GBytes *out;
  GdkPixbufLoader *loader;
  GdkPixbuf *decoded;
  const guint8 *data;
  gsize len = 0;

  gdk_pixbuf_fill (pix, 0x336699ff);
  g_assert_true (gdk_pixbuf_save_to_bufferv (pix, &bmp, &bmp_len, "bmp", NULL, NULL, &error));
  g_assert_no_error (error);
  g_object_unref (pix);

  out = am_sync_prepare_image ((const guint8 *) bmp, bmp_len, &error);
  g_assert_no_error (error);
  g_assert_nonnull (out);
  data = g_bytes_get_data (out, &len);
  g_assert_cmpmem (data, MIN (len, 4), "\x89PNG", 4);

  loader = gdk_pixbuf_loader_new ();
  g_assert_true (gdk_pixbuf_loader_write (loader, data, len, &error));
  g_assert_true (gdk_pixbuf_loader_close (loader, &error));
  decoded = gdk_pixbuf_loader_get_pixbuf (loader);
  g_assert_cmpint (gdk_pixbuf_get_width (decoded), ==, 512);
  g_assert_cmpint (gdk_pixbuf_get_height (decoded), ==, 256);
  g_object_unref (loader);
  g_bytes_unref (out);
  g_free (bmp);
}

static void
test_first_sync_sets_name_picture_and_face (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GVariant *state;
  gchar *icon, *name, *digest;
  GBytes *want;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.errors->len, ==, 0);
  name = live_name (&f);
  g_assert_cmpstr (name, ==, "Alice");
  g_free (name);
  {
    gchar *ip = icon_path (&f);
    GBytes *got = file_bytes (ip);

    icon = live_icon (&f);
    g_assert_cmpstr (icon, ==, ip);
    g_assert_true (bytes_equal (got, f.blob));
    g_bytes_unref (got);
    g_free (icon);
    g_free (ip);
  }
  {
    gchar *fp = face_path (&f);
    gchar *link = g_build_filename (f.paths.home, ".face.icon", NULL);

    want = file_bytes (fp);
    g_assert_true (bytes_equal (want, f.blob));
    g_bytes_unref (want);
    g_assert_true (g_file_test (link, G_FILE_TEST_IS_SYMLINK));
    g_free (link);
    g_free (fp);
  }
  state_load (&f, &state);
  digest = am_sync_state_string (state, "icon_sha256");
  assert_state (state, "did", DID);
  assert_state (state, "avatar_cid", f.cid);
  g_assert_cmpstr (digest, !=, NULL);
  g_free (digest);
  g_variant_unref (state);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_second_sync_is_a_no_op (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *sp;
  struct stat before, after;
  guint blob_fetches = 0, i;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  clear_writes (&f);
  sp = state_path (&f);
  g_assert_cmpint (g_stat (sp, &before), ==, 0);
  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.changes->len, ==, 0);
  g_assert_cmpuint (r.errors->len, ==, 0);
  g_assert_cmpuint (account_writes (&f), ==, 0);
  g_assert_cmpint (g_stat (sp, &after), ==, 0);
  g_assert_cmpuint ((guint) after.st_ino, ==, (guint) before.st_ino);
  for (i = 0; i < am_fake_server_count (f.server); i++)
    if (g_str_has_prefix (am_fake_server_request (f.server, i)->target, BLOB_PATH))
      blob_fetches++;
  g_assert_cmpuint (blob_fetches, ==, 1);
  g_free (sp);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

/* NormalSync.test_renamed_handle_is_only_a_label: the DID document now claims a new
 * handle, and that handle resolves to the same DID. The handle is a label on the state
 * and result, not a reason to write to AccountsService. */
static void
test_renamed_handle_is_only_a_label (gconstpointer unused)
{
  AmTestDnsFake dns = { WF_ERR_NOT_FOUND, NULL, NULL };
  Fixture f = { 0 };
  AmSyncResult r;
  GVariant *state;

  (void) unused;
  fixture_setup (&f, NULL);
  wf_handle_set_dns_txt_resolver (am_test_fake_dns_txt, &dns);
  am_atproto_set_transport_handler_for_test (handle_wire, &f);
  sync_ok (&f, &r, FALSE);
  g_assert_cmpstr (r.handle, ==, "alice.test");
  am_sync_result_clear (&r);
  clear_writes (&f);

  wf_did_cache_clear ();
  f.claimed_handle = "alice.example.com";
  sync_ok (&f, &r, FALSE);
  g_assert_cmpstr (r.handle, ==, "alice.example.com");
  g_assert_cmpuint (account_writes (&f), ==, 0);
  state_load (&f, &state);
  assert_state (state, "handle", "alice.example.com");
  g_variant_unref (state);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_new_avatar_cid_replaces_picture (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GBytes *got;
  gchar *ip, *fp;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  set_avatar (&f, make_png (0x00ff00ff));
  sync_ok (&f, &r, FALSE);
  ip = icon_path (&f);
  fp = face_path (&f);
  got = file_bytes (ip);
  g_assert_true (bytes_equal (got, f.blob));
  g_bytes_unref (got);
  got = file_bytes (fp);
  g_assert_true (bytes_equal (got, f.blob));
  g_bytes_unref (got);
  g_free (ip);
  g_free (fp);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_dry_run_writes_nothing (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *fp, *sp;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, TRUE);
  g_assert_cmpuint (r.changes->len, >, 0);
  g_assert_cmpuint (account_writes (&f), ==, 0);
  fp = face_path (&f);
  sp = state_path (&f);
  g_assert_false (g_file_test (fp, G_FILE_TEST_EXISTS));
  g_assert_false (g_file_test (sp, G_FILE_TEST_EXISTS));
  g_free (fp);
  g_free (sp);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_switching_account_starts_afresh (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GVariant *state;
  gchar *sp;
  gchar *json;

  (void) unused;
  fixture_setup (&f, NULL);
  /* A state file for another account, with a picture of its own. */
  g_mkdir_with_parents (f.paths.state_dir, 0755);
  sp = state_path (&f);
  json = g_strdup_printf ("{\"avatar_cid\": \"bafkreiother\", \"did\": \"%s\", \"icon_sha256\": \"x\"}", OTHER_DID);
  g_assert_true (g_file_set_contents (sp, json, -1, NULL));
  g_free (json);
  sync_ok (&f, &r, FALSE);
  state_load (&f, &state);
  assert_state (state, "did", DID);
  assert_state (state, "avatar_cid", f.cid);
  g_variant_unref (state);
  g_free (sp);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_local_name_and_picture_drift_is_corrected (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *ip, *name;
  GBytes *got;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  g_mutex_lock (&f.fake->lock);
  g_free (f.fake->real_name);
  f.fake->real_name = g_strdup ("Local Name");
  g_mutex_unlock (&f.fake->lock);
  ip = icon_path (&f);
  g_assert_true (g_file_set_contents (ip, "drifted", -1, NULL));
  sync_ok (&f, &r, FALSE);
  name = live_name (&f);
  g_assert_cmpstr (name, ==, "Alice");
  g_free (name);
  got = file_bytes (ip);
  g_assert_true (bytes_equal (got, f.blob));
  g_bytes_unref (got);
  g_free (ip);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_icon_and_face_deleted_are_restored (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *ip, *fp;
  GBytes *got;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  ip = icon_path (&f);
  fp = face_path (&f);
  g_unlink (ip);
  sync_ok (&f, &r, FALSE);
  got = file_bytes (ip);
  g_assert_true (bytes_equal (got, f.blob));
  g_bytes_unref (got);
  am_sync_result_clear (&r);
  g_unlink (fp);
  sync_ok (&f, &r, FALSE);
  got = file_bytes (fp);
  g_assert_true (bytes_equal (got, f.blob));
  g_bytes_unref (got);
  g_free (ip);
  g_free (fp);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_corrupt_state_recovers (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GVariant *state;
  gchar *sp;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  sp = state_path (&f);
  g_assert_true (g_file_set_contents (sp, "{not json", -1, NULL));
  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.errors->len, ==, 0);
  state_load (&f, &state);
  assert_state (state, "avatar_cid", f.cid);
  g_variant_unref (state);
  g_free (sp);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

/* The state file as Python wrote it, with nulls: the picture set by this tool must still
 * count as ours, so the run is a no-op rather than backing up our own picture. */
static void
test_python_state_with_nulls_is_read (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GBytes *png;
  gchar *sp, *digest, *json, *backup;

  (void) unused;
  fixture_setup (&f, NULL);
  png = f.blob;
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  digest = am_sync_sha256 (g_bytes_get_data (png, NULL), g_bytes_get_size (png));
  sp = state_path (&f);
  json = g_strdup_printf ("{\n  \"avatar_cid\": \"%s\",\n  \"did\": \"%s\",\n  \"display_name\": null,\n"
                          "  \"handle\": null,\n  \"icon_sha256\": \"%s\"\n}\n", f.cid, DID, digest);
  g_assert_true (g_file_set_contents (sp, json, -1, NULL));
  clear_writes (&f);
  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.changes->len, ==, 0);
  g_assert_cmpuint (account_writes (&f), ==, 0);
  backup = g_build_filename (f.paths.home, ".face.before-atmosphere-desktop", NULL);
  g_assert_false (g_file_test (backup, G_FILE_TEST_EXISTS));
  g_free (backup);
  g_free (json);
  g_free (digest);
  g_free (sp);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_removed_avatar_clears_only_our_picture (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *icon, *fp, *sp;
  GVariant *state;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  g_free (f.cid);
  f.cid = NULL;
  g_bytes_unref (f.blob);
  f.blob = NULL;
  sync_ok (&f, &r, FALSE);
  icon = live_icon (&f);
  g_assert_cmpstr (icon, ==, "");
  g_free (icon);
  fp = face_path (&f);
  g_assert_false (g_file_test (fp, G_FILE_TEST_EXISTS));
  g_free (fp);
  state_load (&f, &state);
  assert_state (state, "avatar_cid", NULL);
  g_variant_unref (state);
  sp = state_path (&f);
  g_free (sp);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_removed_avatar_keeps_users_own_picture (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GBytes *user = make_png (0x0000ffff);
  gchar *ip, *fp;
  GBytes *got;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  ip = icon_path (&f);
  fp = face_path (&f);
  g_assert_true (g_file_set_contents (ip, (const gchar *) g_bytes_get_data (user, NULL),
                                      g_bytes_get_size (user), NULL));
  g_assert_true (g_file_set_contents (fp, (const gchar *) g_bytes_get_data (user, NULL),
                                      g_bytes_get_size (user), NULL));
  g_free (f.cid);
  f.cid = NULL;
  g_bytes_unref (f.blob);
  f.blob = NULL;
  sync_ok (&f, &r, FALSE);
  got = file_bytes (ip);
  g_assert_true (bytes_equal (got, user));
  g_bytes_unref (got);
  got = file_bytes (fp);
  g_assert_true (bytes_equal (got, user));
  g_bytes_unref (got);
  g_free (ip);
  g_free (fp);
  g_bytes_unref (user);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_no_avatar_ever_leaves_picture_alone (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *joined_changes;

  (void) unused;
  fixture_setup (&f, NULL);
  g_mutex_lock (&f.fake->lock);
  g_free (f.fake->icon_file);
  f.fake->icon_file = g_strdup ("/var/lib/AccountsService/icons/user");
  g_mutex_unlock (&f.fake->lock);
  g_free (f.cid);
  f.cid = NULL;
  g_bytes_unref (f.blob);
  f.blob = NULL;
  sync_ok (&f, &r, FALSE);
  joined_changes = joined (r.changes);
  g_assert_cmpstr (joined_changes, ==, "real name -> 'Alice'");
  g_free (joined_changes);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

/* A deactivated account: the profile read fails, so nothing is cleared or changed. */
static void
test_deactivated_account_clears_nothing (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GError *error = NULL;
  gchar *ip;
  GBytes *got;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  f.active = FALSE;
  f.profile_missing = TRUE;
  am_sync_result_init (&r);
  g_assert_false (run_sync (&f, FALSE, FALSE, &r, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_ACCOUNT_INACTIVE);
  g_clear_error (&error);
  ip = icon_path (&f);
  got = file_bytes (ip);
  g_assert_true (bytes_equal (got, f.blob));
  g_bytes_unref (got);
  g_free (ip);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

/* A blob that cannot be fetched fails the run before anything changes. */
static void
test_avatar_blob_fetch_failure_changes_nothing (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GError *error = NULL;
  gchar *ip;
  GBytes *got, *old;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  old = g_bytes_ref (f.blob);
  set_avatar (&f, make_png (0x123456ff));
  f.blob_status = 500;
  am_sync_result_init (&r);
  g_assert_false (run_sync (&f, FALSE, FALSE, &r, &error));
  g_assert_nonnull (error);
  g_clear_error (&error);
  ip = icon_path (&f);
  got = file_bytes (ip);
  g_assert_true (bytes_equal (got, old));
  g_bytes_unref (got);
  g_bytes_unref (old);
  g_free (ip);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_comma_name_syncs_and_is_idempotent (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *name;

  (void) unused;
  fixture_setup (&f, NULL);
  g_free (f.name);
  f.name = g_strdup ("Smith, John");
  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.errors->len, ==, 0);
  name = live_name (&f);
  g_assert_cmpstr (name, ==, "Smith John");
  g_free (name);
  am_sync_result_clear (&r);
  clear_writes (&f);
  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.changes->len, ==, 0);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_empty_display_name_leaves_real_name (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *name;

  (void) unused;
  fixture_setup (&f, NULL);
  g_mutex_lock (&f.fake->lock);
  g_free (f.fake->real_name);
  f.fake->real_name = g_strdup ("Existing");
  g_mutex_unlock (&f.fake->lock);
  g_free (f.name);
  f.name = g_strdup ("   ");
  sync_ok (&f, &r, FALSE);
  name = live_name (&f);
  g_assert_cmpstr (name, ==, "Existing");
  g_free (name);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_name_refused_picture_still_syncs (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *ip;
  GBytes *got;

  (void) unused;
  fixture_setup (&f, NULL);
  g_ptr_array_add (f.fake->deny, g_strdup ("SetRealName"));
  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.errors->len, ==, 1);
  ip = icon_path (&f);
  got = file_bytes (ip);
  g_assert_true (bytes_equal (got, f.blob));
  g_bytes_unref (got);
  g_free (ip);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_picture_refused_name_still_syncs_and_retries (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GVariant *state;
  gchar *name, *ip;
  GBytes *got;

  (void) unused;
  fixture_setup (&f, NULL);
  g_ptr_array_add (f.fake->deny, g_strdup ("SetIconFile"));
  sync_ok (&f, &r, FALSE);
  name = live_name (&f);
  g_assert_cmpstr (name, ==, "Alice");
  g_free (name);
  g_assert_cmpuint (r.errors->len, ==, 1);
  state_load (&f, &state);
  assert_state (state, "avatar_cid", NULL);
  g_variant_unref (state);
  am_sync_result_clear (&r);
  g_ptr_array_set_size (f.fake->deny, 0);
  sync_ok (&f, &r, FALSE);
  ip = icon_path (&f);
  got = file_bytes (ip);
  g_assert_true (bytes_equal (got, f.blob));
  g_bytes_unref (got);
  g_free (ip);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_bad_image_does_not_block_name (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *name;

  (void) unused;
  fixture_setup (&f, NULL);
  set_avatar (&f, bytes_of ("<html>error page</html>"));
  sync_ok (&f, &r, FALSE);
  name = live_name (&f);
  g_assert_cmpstr (name, ==, "Alice");
  g_free (name);
  g_assert_cmpuint (r.errors->len, ==, 1);
  assert_error_at (r.errors, 0, AM_ERROR, AM_ERROR_SYNC);
  assert_live_icon (&f, "");
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_truncated_image_rejected (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GBytes *png, *cut;
  gsize len = 0;
  const guint8 *data;

  (void) unused;
  fixture_setup (&f, NULL);
  png = make_png (0x7f7f7fff);
  data = g_bytes_get_data (png, &len);
  cut = g_bytes_new (data, len - 20);
  set_avatar (&f, cut);
  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.errors->len, ==, 1);
  assert_live_icon (&f, "");
  g_bytes_unref (png);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_no_accountsservice_writes_face_only (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GBytes *got;
  gchar *fp;

  (void) unused;
  fixture_setup (&f, NULL);
  am_sync_result_init (&r);
  g_assert_true (am_sync_run (DID, f.client, NULL, &f.paths, FALSE, FALSE, &r, NULL));
  fp = face_path (&f);
  got = file_bytes (fp);
  g_assert_true (bytes_equal (got, f.blob));
  g_bytes_unref (got);
  g_free (fp);
  g_assert_cmpuint (r.warnings->len, ==, 1);
  g_assert_cmpuint (r.errors->len, ==, 0);
  am_sync_result_clear (&r);
  am_sync_result_init (&r);
  g_assert_true (am_sync_run (DID, f.client, NULL, &f.paths, FALSE, FALSE, &r, NULL));
  g_assert_cmpuint (r.changes->len, ==, 0);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_face_is_a_directory (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *fp, *ip;
  GBytes *got;

  (void) unused;
  fixture_setup (&f, NULL);
  fp = face_path (&f);
  g_mkdir (fp, 0755);
  sync_ok (&f, &r, FALSE);
  ip = icon_path (&f);
  got = file_bytes (ip);
  g_assert_true (bytes_equal (got, f.blob));
  g_bytes_unref (got);
  g_assert_true (g_file_test (fp, G_FILE_TEST_IS_DIR));
  g_assert_cmpuint (r.errors->len, ==, 1);
  assert_error_at (r.errors, 0, AM_ERROR, AM_ERROR_SYNC);
  g_free (ip);
  g_free (fp);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_face_symlink_is_replaced_not_written_through (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *target, *fp, *backup;
  GBytes *got;
  GBytes *other = make_png (0xabcdefff);

  (void) unused;
  fixture_setup (&f, NULL);
  target = g_build_filename (f.root, "elsewhere.png", NULL);
  g_assert_true (g_file_set_contents (target, (const gchar *) g_bytes_get_data (other, NULL),
                                      g_bytes_get_size (other), NULL));
  fp = face_path (&f);
  g_assert_cmpint (symlink (target, fp), ==, 0);
  sync_ok (&f, &r, FALSE);
  got = file_bytes (target);
  g_assert_true (bytes_equal (got, other));
  g_bytes_unref (got);
  g_assert_false (g_file_test (fp, G_FILE_TEST_IS_SYMLINK));
  backup = g_build_filename (f.paths.home, ".face.before-atmosphere-desktop", NULL);
  g_assert_true (g_file_test (backup, G_FILE_TEST_IS_SYMLINK));
  g_free (backup);
  g_free (target);
  g_free (fp);
  g_bytes_unref (other);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_existing_face_is_backed_up_once (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GBytes *before = make_png (0x0f0f0fff);
  GBytes *got;
  gchar *fp, *backup;

  (void) unused;
  fixture_setup (&f, NULL);
  fp = face_path (&f);
  g_assert_true (g_file_set_contents (fp, (const gchar *) g_bytes_get_data (before, NULL),
                                      g_bytes_get_size (before), NULL));
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  set_avatar (&f, make_png (0x00ff00ff));
  sync_ok (&f, &r, FALSE);
  backup = g_build_filename (f.paths.home, ".face.before-atmosphere-desktop", NULL);
  got = file_bytes (backup);
  g_assert_true (bytes_equal (got, before));
  g_bytes_unref (got);
  g_free (backup);
  g_free (fp);
  g_bytes_unref (before);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

/* A state file that cannot be replaced (a directory is in its place) is reported, and no
 * temporary file is left behind. The picture is still synced. */
static void
test_disk_full_while_saving_state (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *sp;
  GDir *dir;
  const gchar *name;
  gboolean leftover = FALSE;

  (void) unused;
  fixture_setup (&f, NULL);
  sp = state_path (&f);
  g_mkdir_with_parents (sp, 0755);
  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.errors->len, ==, 1);
  assert_error_at (r.errors, 0, AM_ERROR, AM_ERROR_LOCAL_WRITE);
  dir = g_dir_open (f.paths.state_dir, 0, NULL);
  while ((name = g_dir_read_name (dir)) != NULL)
    leftover = leftover || g_str_has_prefix (name, ".state.json.");
  g_dir_close (dir);
  g_assert_false (leftover);
  g_free (sp);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

static void
test_read_only_home (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GError *error = NULL;
  gboolean found = FALSE;
  guint i;

  (void) unused;
  if (geteuid () == 0)
    {
      g_test_skip ("root ignores permissions");
      return;
    }
  fixture_setup (&f, NULL);
  g_chmod (f.paths.home, 0555);
  am_sync_result_init (&r);
  g_assert_true (run_sync (&f, FALSE, FALSE, &r, &error));
  g_chmod (f.paths.home, 0755);
  g_assert_no_error (error);
  for (i = 0; i < r.errors->len; i++)
    found = found || g_error_matches (g_ptr_array_index (r.errors, i), AM_ERROR, AM_ERROR_LOCAL_WRITE);
  g_assert_true (found);
  {
    GVariant *state;

    state_load (&f, &state);
    assert_state (state, "avatar_cid", NULL);
    g_variant_unref (state);
  }
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

/* Another sync holds the lock: this one backs off and changes nothing. */
static void
test_second_concurrent_sync_backs_off (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GError *error = NULL;
  gchar *lock;
  gint fd;

  (void) unused;
  fixture_setup (&f, NULL);
  g_mkdir_with_parents (f.paths.state_dir, 0755);
  lock = am_sync_paths_lock_file (&f.paths);
  fd = open (lock, O_RDWR | O_CREAT, 0600);
  g_assert_cmpint (fd, >=, 0);
  g_assert_cmpint (flock (fd, LOCK_EX | LOCK_NB), ==, 0);
  am_sync_result_init (&r);
  g_assert_false (run_sync (&f, FALSE, FALSE, &r, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_TEMPORARY);
  g_clear_error (&error);
  g_assert_cmpuint (account_writes (&f), ==, 0);
  close (fd);
  g_free (lock);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

/* Every request the sync makes is a read. The fake PDS records each request, and the
 * account setters are checked through the fake AccountsService. Covers a normal run, a
 * forced run, a dry run and a run after the avatar is removed. */
static void
test_one_way_sync_never_writes (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  guint i;
  static const gchar *const write_nsids[] = {
    "putRecord", "createRecord", "deleteRecord", "applyWrites", "uploadBlob", "importRepo", NULL
  };

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  am_sync_result_init (&r);
  g_assert_true (run_sync (&f, FALSE, TRUE, &r, NULL));
  am_sync_result_clear (&r);
  am_sync_result_init (&r);
  g_assert_true (run_sync (&f, TRUE, FALSE, &r, NULL));
  am_sync_result_clear (&r);
  g_free (f.cid);
  f.cid = NULL;
  g_bytes_unref (f.blob);
  f.blob = NULL;
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);

  g_assert_cmpuint (am_fake_server_count (f.server), >, 0);
  for (i = 0; i < am_fake_server_count (f.server); i++)
    {
      const AmFakeRequest *req = am_fake_server_request (f.server, i);
      guint n;

      g_assert_cmpstr (req->method, ==, "GET");
      for (n = 0; write_nsids[n] != NULL; n++)
        g_assert_null (strstr (req->target, write_nsids[n]));
    }
  fixture_teardown (&f, NULL);
}

/* A dry run asks AccountsService for nothing it would have to change: no setter is called. */
static void
test_dry_run_calls_no_setter (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, TRUE);
  g_assert_cmpuint (r.changes->len, >, 0);
  g_assert_cmpuint (account_writes (&f), ==, 0);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

/* A very long name is passed through: AccountsService takes it as it is. */
static void
test_very_long_name_is_passed_through (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *long_name, *name;

  (void) unused;
  fixture_setup (&f, NULL);
  g_free (f.name);
  f.name = g_strnfill (700, 'x');
  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.errors->len, ==, 0);
  long_name = g_strnfill (700, 'x');
  name = live_name (&f);
  g_assert_cmpstr (name, ==, long_name);
  g_free (name);
  g_free (long_name);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

/* A state directory that cannot be written: the lock cannot be made, so the run fails
 * before anything is read or changed. */
static void
test_read_only_state_dir (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GError *error = NULL;

  (void) unused;
  if (geteuid () == 0)
    {
      g_test_skip ("root ignores permissions");
      return;
    }
  fixture_setup (&f, NULL);
  g_mkdir_with_parents (f.paths.state_dir, 0755);
  g_chmod (f.paths.state_dir, 0555);
  am_sync_result_init (&r);
  g_assert_false (run_sync (&f, FALSE, FALSE, &r, &error));
  g_chmod (f.paths.state_dir, 0755);
  g_assert_error (error, AM_ERROR, AM_ERROR_LOCAL_WRITE);
  g_clear_error (&error);
  g_assert_cmpuint (account_writes (&f), ==, 0);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

/* An icon that cannot be read is not rewritten on every run: with the state as it is, the
 * run is a no-op and calls no setter. */
static void
test_unreadable_icon_is_not_rewritten (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  gchar *ip;

  (void) unused;
  if (geteuid () == 0)
    {
      g_test_skip ("root reads unreadable files");
      return;
    }
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);
  ip = icon_path (&f);
  g_assert_cmpint (g_chmod (ip, 0), ==, 0);
  clear_writes (&f);
  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.changes->len, ==, 0);
  g_assert_cmpuint (r.errors->len, ==, 0);
  g_assert_cmpuint (account_writes (&f), ==, 0);
  g_chmod (ip, 0600);
  g_free (ip);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

/* The PDS moves: the DID document names a new PDS, which serves the new avatar, and the
 * sync follows it. */
static void
test_pds_migration_is_followed (gconstpointer unused)
{
  Fixture f = { 0 };
  AmSyncResult r;
  GBytes *got;
  gchar *ip;

  (void) unused;
  fixture_setup (&f, NULL);
  sync_ok (&f, &r, FALSE);
  am_sync_result_clear (&r);

  f.server2 = am_fake_server_new_tls (handle_pds, &f, f.cert, f.key);
  f.base2 = am_fake_server_url (f.server2);
  g_free (f.pds);
  f.pds = g_strdup (f.base2);
  wf_did_cache_clear ();
  set_avatar (&f, make_png (0x2255aaff));

  sync_ok (&f, &r, FALSE);
  g_assert_cmpuint (r.errors->len, ==, 0);
  g_assert_cmpuint (am_fake_server_count (f.server2), >, 0);
  ip = icon_path (&f);
  got = file_bytes (ip);
  g_assert_true (bytes_equal (got, f.blob));
  g_bytes_unref (got);
  g_free (ip);
  am_sync_result_clear (&r);
  fixture_teardown (&f, NULL);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/sync/normalise-name", test_normalise_name);
  g_test_add_func ("/sync/sha256-and-missing", test_sha256_and_missing);
  g_test_add_func ("/sync/prepare-image", test_prepare_image);
  g_test_add_func ("/sync/prepare-image/converts-and-scales", test_prepare_image_converts_and_scales);
  g_test_add_data_func ("/sync/first-sync", NULL, test_first_sync_sets_name_picture_and_face);
  g_test_add_data_func ("/sync/second-sync-is-a-no-op", NULL, test_second_sync_is_a_no_op);
  g_test_add_data_func ("/sync/renamed-handle-is-only-a-label", NULL, test_renamed_handle_is_only_a_label);
  g_test_add_data_func ("/sync/new-avatar-replaces-picture", NULL, test_new_avatar_cid_replaces_picture);
  g_test_add_data_func ("/sync/dry-run-writes-nothing", NULL, test_dry_run_writes_nothing);
  g_test_add_data_func ("/sync/dry-run-calls-no-setter", NULL, test_dry_run_calls_no_setter);
  g_test_add_data_func ("/sync/switching-account-starts-afresh", NULL, test_switching_account_starts_afresh);
  g_test_add_data_func ("/sync/drift-is-corrected", NULL, test_local_name_and_picture_drift_is_corrected);
  g_test_add_data_func ("/sync/icon-and-face-restored", NULL, test_icon_and_face_deleted_are_restored);
  g_test_add_data_func ("/sync/corrupt-state-recovers", NULL, test_corrupt_state_recovers);
  g_test_add_data_func ("/sync/python-state-with-nulls", NULL, test_python_state_with_nulls_is_read);
  g_test_add_data_func ("/sync/removed-avatar-clears-ours", NULL, test_removed_avatar_clears_only_our_picture);
  g_test_add_data_func ("/sync/removed-avatar-keeps-users-picture", NULL,
                        test_removed_avatar_keeps_users_own_picture);
  g_test_add_data_func ("/sync/no-avatar-leaves-picture", NULL, test_no_avatar_ever_leaves_picture_alone);
  g_test_add_data_func ("/sync/deactivated-clears-nothing", NULL, test_deactivated_account_clears_nothing);
  g_test_add_data_func ("/sync/blob-failure-changes-nothing", NULL, test_avatar_blob_fetch_failure_changes_nothing);
  g_test_add_data_func ("/sync/comma-name-idempotent", NULL, test_comma_name_syncs_and_is_idempotent);
  g_test_add_data_func ("/sync/empty-name-keeps-real-name", NULL, test_empty_display_name_leaves_real_name);
  g_test_add_data_func ("/sync/name-refused-picture-syncs", NULL, test_name_refused_picture_still_syncs);
  g_test_add_data_func ("/sync/picture-refused-name-syncs-and-retries", NULL,
                        test_picture_refused_name_still_syncs_and_retries);
  g_test_add_data_func ("/sync/bad-image-does-not-block-name", NULL, test_bad_image_does_not_block_name);
  g_test_add_data_func ("/sync/truncated-image-rejected", NULL, test_truncated_image_rejected);
  g_test_add_data_func ("/sync/no-accountsservice-writes-face", NULL, test_no_accountsservice_writes_face_only);
  g_test_add_data_func ("/sync/face-is-a-directory", NULL, test_face_is_a_directory);
  g_test_add_data_func ("/sync/face-symlink-not-written-through", NULL,
                        test_face_symlink_is_replaced_not_written_through);
  g_test_add_data_func ("/sync/face-backed-up-once", NULL, test_existing_face_is_backed_up_once);
  g_test_add_data_func ("/sync/disk-full-saving-state", NULL, test_disk_full_while_saving_state);
  g_test_add_data_func ("/sync/read-only-home", NULL, test_read_only_home);
  g_test_add_data_func ("/sync/concurrent-sync-backs-off", NULL, test_second_concurrent_sync_backs_off);
  g_test_add_data_func ("/sync/one-way-never-writes", NULL, test_one_way_sync_never_writes);
  g_test_add_data_func ("/sync/very-long-name", NULL, test_very_long_name_is_passed_through);
  g_test_add_data_func ("/sync/read-only-state-dir", NULL, test_read_only_state_dir);
  g_test_add_data_func ("/sync/unreadable-icon-not-rewritten", NULL, test_unreadable_icon_is_not_rewritten);
  g_test_add_data_func ("/sync/pds-migration-followed", NULL, test_pds_migration_is_followed);
  return g_test_run ();
}
