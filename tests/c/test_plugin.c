/* Plugins (src/plugin.c, docs/plugins.md): the loader's refusals, protocol 1 and the
 * failure rules, run against throwaway plugins in a temporary directory. The plugins
 * are shell scripts (the test's own, never installed) and the example word filter
 * built by meson. Nothing here reaches the network, the session bus or the user's
 * plugins directory. */
#define _GNU_SOURCE

#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

#include "plugin.h"

#define SECRET_ENV "AM_TEST_PLUGIN_SECRET"
#define SECRET_VALUE "s3cr3t-value-that-must-not-leak"
#define KEEP_JSON "{\"protocol\":1,\"decision\":\"keep\"}"

static gchar *example_path;      /* the built word-filter executable */
static gchar *example_manifest;  /* examples/plugins/word-filter/word-filter.json */

/* ----- helpers ---------------------------------------------------------- */

static gchar *
make_tmp (void)
{
  gchar *dir = g_dir_make_tmp ("am-plugin-XXXXXX", NULL);

  g_assert_nonnull (dir);
  return dir;
}

static void
remove_tree (const gchar *dir)
{
  GDir *handle = g_dir_open (dir, 0, NULL);
  const gchar *name;

  if (handle == NULL)
    return;
  while ((name = g_dir_read_name (handle)) != NULL)
    {
      gchar *path = g_build_filename (dir, name, NULL);

      if (g_file_test (path, G_FILE_TEST_IS_DIR) && !g_file_test (path, G_FILE_TEST_IS_SYMLINK))
        remove_tree (path);
      else
        g_remove (path);
      g_free (path);
    }
  g_dir_close (handle);
  g_rmdir (dir);
}

static void
write_file (const gchar *path, const gchar *contents, mode_t mode)
{
  g_assert_true (g_file_set_contents (path, contents, -1, NULL));
  g_assert_cmpint (g_chmod (path, mode), ==, 0);
}

static gchar *
default_manifest (const gchar *name)
{
  return g_strdup_printf ("{\"name\":\"%s\",\"protocol\":1,\"hooks\":[\"notification\"]}", name);
}

/* Writes an executable NAME and its manifest in dir. manifest NULL: the default one. */
static void
write_plugin (const gchar *dir, const gchar *name, const gchar *script, const gchar *manifest, mode_t mode)
{
  gchar *path = g_build_filename (dir, name, NULL);
  gchar *manifest_path = g_strconcat (path, ".json", NULL);
  gchar *fallback = manifest == NULL ? default_manifest (name) : NULL;

  write_file (path, script, mode);
  write_file (manifest_path, manifest != NULL ? manifest : fallback, 0644);
  g_free (fallback);
  g_free (manifest_path);
  g_free (path);
}

/* A notification to decide: a mention from alice.test with the given text. */
static gboolean
decide (AmPlugins *plugins, const gchar *text)
{
  AmPluginNotification event = { "mention", "alice.test", text };

  return am_plugins_notification_keep (plugins, &event);
}

static AmPlugins *
load_one (const gchar *dir, const gchar *name, guint timeout_ms)
{
  const gchar *enabled[] = { name, NULL };

  return am_plugins_load (dir, enabled, timeout_ms);
}

/* ----- the loader -------------------------------------------------------- */

static void
test_loader_accepts_a_good_plugin (void)
{
  gchar *dir = make_tmp ();
  AmPlugins *plugins;

  write_plugin (dir, "good", "#!/bin/sh\nread line\necho '" KEEP_JSON "'\n", NULL, 0755);
  plugins = load_one (dir, "good", 0);
  g_assert_true (am_plugins_is_active (plugins, "good"));
  g_assert_cmpuint (am_plugins_active (plugins), ==, 1);
  am_plugins_free (plugins);
  remove_tree (dir);
  g_free (dir);
}

static void
test_loader_rejects_bad_permissions (void)
{
  gchar *dir = make_tmp ();
  gchar *manifest;
  AmPlugins *plugins;
  const gchar *script = "#!/bin/sh\nread line\necho '" KEEP_JSON "'\n";

  write_plugin (dir, "group-writable", script, NULL, 0775);
  write_plugin (dir, "world-writable", script, NULL, 0757);
  write_plugin (dir, "not-executable", script, NULL, 0644);

  plugins = am_plugins_load (dir, (const gchar * const[]) { "group-writable", "world-writable",
                                                             "not-executable", NULL }, 0);
  g_assert_false (am_plugins_is_active (plugins, "group-writable"));
  g_assert_false (am_plugins_is_active (plugins, "world-writable"));
  g_assert_false (am_plugins_is_active (plugins, "not-executable"));
  g_assert_cmpuint (am_plugins_active (plugins), ==, 0);
  am_plugins_free (plugins);

  /* A group-writable manifest refuses the plugin too. */
  write_plugin (dir, "writable-manifest", script, NULL, 0755);
  manifest = g_build_filename (dir, "writable-manifest.json", NULL);
  g_assert_cmpint (g_chmod (manifest, 0664), ==, 0);
  g_free (manifest);
  plugins = load_one (dir, "writable-manifest", 0);
  g_assert_false (am_plugins_is_active (plugins, "writable-manifest"));
  am_plugins_free (plugins);

  remove_tree (dir);
  g_free (dir);
}

static void
test_loader_rejects_symlink_escape (void)
{
  gchar *dir = make_tmp ();
  gchar *outside = make_tmp ();
  gchar *target = g_build_filename (outside, "escape-target", NULL);
  gchar *link = g_build_filename (dir, "escape", NULL);
  gchar *link_manifest = g_strconcat (link, ".json", NULL);
  gchar *inner = g_build_filename (dir, "inner", NULL);
  gchar *alias = g_build_filename (dir, "alias", NULL);
  gchar *alias_manifest = g_strconcat (alias, ".json", NULL);
  gchar *manifest;
  AmPlugins *plugins;

  /* A plugin file outside dir, reached through a symlink in dir. */
  write_file (target, "#!/bin/sh\nread line\necho '" KEEP_JSON "'\n", 0755);
  g_assert_cmpint (symlink (target, link), ==, 0);
  manifest = default_manifest ("escape");
  write_file (link_manifest, manifest, 0644);
  g_free (manifest);
  plugins = load_one (dir, "escape", 0);
  g_assert_false (am_plugins_is_active (plugins, "escape"));
  am_plugins_free (plugins);

  /* A symlink that stays inside dir is fine. */
  write_plugin (dir, "inner", "#!/bin/sh\nread line\necho '" KEEP_JSON "'\n", NULL, 0755);
  g_assert_cmpint (symlink (inner, alias), ==, 0);
  manifest = default_manifest ("alias");
  write_file (alias_manifest, manifest, 0644);
  g_free (manifest);
  plugins = load_one (dir, "alias", 0);
  g_assert_true (am_plugins_is_active (plugins, "alias"));
  am_plugins_free (plugins);

  g_free (alias_manifest);
  g_free (alias);
  g_free (inner);
  g_free (link_manifest);
  g_free (link);
  g_free (target);
  remove_tree (outside);
  remove_tree (dir);
  g_free (outside);
  g_free (dir);
}

static void
test_loader_rejects_unknown_protocol (void)
{
  gchar *dir = make_tmp ();
  AmPlugins *plugins;

  write_plugin (dir, "v2", "#!/bin/sh\nread line\necho '" KEEP_JSON "'\n",
                "{\"name\":\"v2\",\"protocol\":2,\"hooks\":[\"notification\"]}", 0755);
  write_plugin (dir, "no-protocol", "#!/bin/sh\nread line\necho '" KEEP_JSON "'\n",
                "{\"name\":\"no-protocol\",\"hooks\":[\"notification\"]}", 0755);
  plugins = am_plugins_load (dir, (const gchar * const[]) { "v2", "no-protocol", NULL }, 0);
  g_assert_false (am_plugins_is_active (plugins, "v2"));
  g_assert_false (am_plugins_is_active (plugins, "no-protocol"));
  am_plugins_free (plugins);
  remove_tree (dir);
  g_free (dir);
}

static void
test_loader_rejects_missing_manifest (void)
{
  gchar *dir = make_tmp ();
  gchar *path = g_build_filename (dir, "bare", NULL);
  AmPlugins *plugins;

  write_file (path, "#!/bin/sh\nread line\necho '" KEEP_JSON "'\n", 0755);
  plugins = load_one (dir, "bare", 0);
  g_assert_false (am_plugins_is_active (plugins, "bare"));
  am_plugins_free (plugins);

  /* A manifest that names another plugin is refused as well. */
  write_plugin (dir, "named", "#!/bin/sh\nread line\necho '" KEEP_JSON "'\n",
                "{\"name\":\"someone-else\",\"protocol\":1,\"hooks\":[\"notification\"]}", 0755);
  plugins = load_one (dir, "named", 0);
  g_assert_false (am_plugins_is_active (plugins, "named"));
  am_plugins_free (plugins);

  g_free (path);
  remove_tree (dir);
  g_free (dir);
}

static void
test_loader_loads_only_enabled_names (void)
{
  gchar *dir = make_tmp ();
  AmPlugins *plugins;
  const gchar *keep_script = "#!/bin/sh\nread line\necho '" KEEP_JSON "'\n";

  write_plugin (dir, "listed", keep_script, NULL, 0755);
  write_plugin (dir, "unlisted", keep_script, NULL, 0755);
  plugins = am_plugins_load (dir, (const gchar * const[]) { "listed", "../listed", "a/b", ".hidden",
                                                            "missing", NULL }, 0);
  g_assert_true (am_plugins_is_active (plugins, "listed"));
  g_assert_false (am_plugins_is_active (plugins, "unlisted"));
  g_assert_false (am_plugins_is_active (plugins, "../listed"));
  g_assert_false (am_plugins_is_active (plugins, "missing"));
  g_assert_cmpuint (am_plugins_active (plugins), ==, 1);
  am_plugins_free (plugins);

  /* With nothing enabled nothing is loaded, and a NULL set never decides against a notification. */
  plugins = am_plugins_load (dir, NULL, 0);
  g_assert_cmpuint (am_plugins_active (plugins), ==, 0);
  g_assert_true (decide (plugins, "anything"));
  am_plugins_free (plugins);

  remove_tree (dir);
  g_free (dir);
}

static void
test_config_lists_plugins (void)
{
  GVariant *config = g_variant_new_parsed ("@a{sv} {'plugins': <['word-filter', 'other']>}", NULL);
  GVariant *empty = g_variant_new_parsed ("@a{sv} {}", NULL);
  GStrv names = am_plugins_enabled (config);
  GStrv none = am_plugins_enabled (empty);

  g_assert_cmpstr (names[0], ==, "word-filter");
  g_assert_cmpstr (names[1], ==, "other");
  g_assert_null (names[2]);
  g_assert_null (none[0]);
  g_strfreev (names);
  g_strfreev (none);
  g_variant_unref (config);
  g_variant_unref (empty);
}

/* ----- protocol 1 and the failure rules ---------------------------------- */

static void
test_reply_drops_and_keeps (void)
{
  gchar *dir = make_tmp ();
  AmPlugins *plugins;

  write_plugin (dir, "dropper", "#!/bin/sh\nread line\necho '{\"protocol\":1,\"decision\":\"drop\"}'\n", NULL, 0755);
  plugins = load_one (dir, "dropper", 0);
  g_assert_false (decide (plugins, "hello"));
  g_assert_true (am_plugins_is_active (plugins, "dropper"));
  am_plugins_free (plugins);
  remove_tree (dir);
  g_free (dir);
}

static void
test_unknown_reply_fields_and_hooks_are_ignored (void)
{
  gchar *dir = make_tmp ();
  AmPlugins *plugins;

  /* Extra reply members are ignored, and the manifest's unknown hook is not an error. */
  write_plugin (dir, "future", "#!/bin/sh\nread line\necho '{\"protocol\":1,\"decision\":\"keep\",\"note\":{\"x\":1}}'\n",
                "{\"name\":\"future\",\"protocol\":1,\"hooks\":[\"post-published\",\"notification\"]}", 0755);
  plugins = load_one (dir, "future", 0);
  g_assert_true (am_plugins_is_active (plugins, "future"));
  g_assert_true (decide (plugins, "hello"));
  g_assert_true (am_plugins_is_active (plugins, "future"));
  am_plugins_free (plugins);

  /* A plugin that lists only unknown hooks is never asked about a notification. */
  write_plugin (dir, "other-hooks", "#!/bin/sh\necho '{\"protocol\":1,\"decision\":\"drop\"}'\n",
                "{\"name\":\"other-hooks\",\"protocol\":1,\"hooks\":[\"post-published\"]}", 0755);
  plugins = load_one (dir, "other-hooks", 0);
  g_assert_true (am_plugins_is_active (plugins, "other-hooks"));
  g_assert_true (decide (plugins, "hello"));
  am_plugins_free (plugins);

  remove_tree (dir);
  g_free (dir);
}

static void
test_timeout_disables_plugin (void)
{
  gchar *dir = make_tmp ();
  gchar *count = g_build_filename (dir, "count", NULL);
  gchar *script = g_strdup_printf ("#!/bin/sh\necho x >> '%s'\nsleep 10\n", count);
  AmPlugins *plugins;
  gint64 start;
  gchar *contents = NULL;

  write_plugin (dir, "slow", script, NULL, 0755);
  plugins = load_one (dir, "slow", 200);
  start = g_get_monotonic_time ();
  g_assert_true (decide (plugins, "hello"));
  /* The host does not stall: the 10-second sleep is cut at the 200 ms timeout. */
  g_assert_cmpint (g_get_monotonic_time () - start, <, 5 * G_USEC_PER_SEC);
  g_assert_false (am_plugins_is_active (plugins, "slow"));
  g_assert_cmpuint (am_plugins_active (plugins), ==, 0);

  /* Disabled for the session: the next notification does not start it again. */
  g_assert_true (decide (plugins, "hello again"));
  g_assert_true (g_file_get_contents (count, &contents, NULL, NULL));
  g_assert_cmpstr (contents, ==, "x\n");
  g_free (contents);

  am_plugins_free (plugins);
  g_free (script);
  g_free (count);
  remove_tree (dir);
  g_free (dir);
}

static void
test_crashing_plugin_does_not_crash_host (void)
{
  gchar *dir = make_tmp ();
  AmPlugins *plugins;

  write_plugin (dir, "crasher", "#!/bin/sh\nread line\nkill -SEGV $$\n", NULL, 0755);
  plugins = load_one (dir, "crasher", 0);
  g_assert_true (decide (plugins, "hello"));
  g_assert_false (am_plugins_is_active (plugins, "crasher"));

  /* The host is still here to decide again, and a dead plugin is not run again. */
  g_assert_true (decide (plugins, "hello"));
  am_plugins_free (plugins);
  remove_tree (dir);
  g_free (dir);
}

static void
test_bad_replies_disable_plugin (void)
{
  gchar *dir = make_tmp ();
  AmPlugins *plugins;
  const struct { const gchar *name; const gchar *script; } cases[] = {
    { "not-json", "#!/bin/sh\nread line\necho 'not json'\n" },
    { "wrong-protocol", "#!/bin/sh\nread line\necho '{\"protocol\":2,\"decision\":\"drop\"}'\n" },
    { "bad-decision", "#!/bin/sh\nread line\necho '{\"protocol\":1,\"decision\":\"maybe\"}'\n" },
    { "silent", "#!/bin/sh\nread line\n" },
    { "non-zero-exit", "#!/bin/sh\nread line\necho '{\"protocol\":1,\"decision\":\"drop\"}'\nexit 3\n" },
    { "oversized", "#!/bin/sh\nread line\nyes aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n" },
  };
  gsize i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      /* A bad reply never drops: the notification is kept, and the plugin is disabled. */
      write_plugin (dir, cases[i].name, cases[i].script, NULL, 0755);
      plugins = load_one (dir, cases[i].name, 0);
      g_assert_true (decide (plugins, "hello"));
      g_assert_false (am_plugins_is_active (plugins, cases[i].name));
      am_plugins_free (plugins);
    }
  remove_tree (dir);
  g_free (dir);
}

/* The request carries the notification and nothing else: no credential, token, DID or
 * session. The plugin also runs with an empty environment, so a secret in the daemon's
 * environment does not reach it. */
static void
test_payload_has_no_credential_keys (void)
{
  gchar *dir = make_tmp ();
  gchar *payload_path = g_build_filename (dir, "payload.json", NULL);
  gchar *env_path = g_build_filename (dir, "env.txt", NULL);
  gchar *script = g_strdup_printf ("#!/bin/sh\ncat > '%s'\nenv > '%s'\necho '" KEEP_JSON "'\n",
                                   payload_path, env_path);
  AmPlugins *plugins;
  gchar *payload = NULL, *env = NULL;
  JsonParser *parser;
  JsonObject *obj;
  GList *members, *l;
  const gchar *allowed[] = { "protocol", "hook", "kind", "author", "text", NULL };
  const gchar *banned[] = { "token", "jwt", "password", "secret", "credential", "did", "session",
                            "refresh", "access", "dpop", "key", NULL };

  g_setenv (SECRET_ENV, SECRET_VALUE, TRUE);
  write_plugin (dir, "dump", script, NULL, 0755);
  plugins = load_one (dir, "dump", 0);
  g_assert_true (decide (plugins, "hello"));
  am_plugins_free (plugins);
  g_unsetenv (SECRET_ENV);

  g_assert_true (g_file_get_contents (payload_path, &payload, NULL, NULL));
  parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, payload, -1, NULL));
  obj = json_node_get_object (json_parser_get_root (parser));
  members = json_object_get_members (obj);
  for (l = members; l != NULL; l = l->next)
    {
      const gchar *key = l->data;
      gboolean known = FALSE;
      gsize j;

      for (j = 0; allowed[j] != NULL; j++)
        if (strcmp (key, allowed[j]) == 0)
          known = TRUE;
      g_assert_true (known);
      for (j = 0; banned[j] != NULL; j++)
        g_assert_null (strstr (key, banned[j]));
    }
  g_list_free (members);
  g_assert_cmpint ((gint) json_object_get_size (obj), ==, 5);
  g_assert_cmpint ((gint) json_object_get_int_member (obj, "protocol"), ==, AM_PLUGIN_PROTOCOL);
  g_assert_cmpstr (json_object_get_string_member (obj, "hook"), ==, AM_PLUGIN_HOOK_NOTIFICATION);
  g_assert_cmpstr (json_object_get_string_member (obj, "kind"), ==, "mention");
  g_assert_cmpstr (json_object_get_string_member (obj, "author"), ==, "alice.test");
  g_assert_cmpstr (json_object_get_string_member (obj, "text"), ==, "hello");
  g_object_unref (parser);

  g_assert_true (g_file_get_contents (env_path, &env, NULL, NULL));
  g_assert_null (strstr (env, SECRET_VALUE));
  g_assert_null (strstr (env, SECRET_ENV));
  g_assert_null (strstr (payload, SECRET_VALUE));

  g_free (env);
  g_free (payload);
  g_free (script);
  g_free (env_path);
  g_free (payload_path);
  remove_tree (dir);
  g_free (dir);
}

/* ----- the search hook --------------------------------------------------- */

#define SEARCH_MANIFEST "{\"name\":\"finder\",\"protocol\":1,\"hooks\":[\"search\"]}"
#define GOOD_URI "at://alice.test/app.bsky.feed.post/3kabc"

/* Without an @ the query never reaches a plugin: no process is started, so the plugin's
 * request file is never written. With an @ it is, and the query is the text after it. */
static void
test_search_without_at_never_reaches_plugin (void)
{
  gchar *dir = make_tmp ();
  gchar *request_path = g_build_filename (dir, "request", NULL);
  gchar *script = g_strdup_printf ("#!/bin/sh\ncat > '%s'\necho '{\"protocol\":1,\"results\":[]}'\n", request_path);
  AmPlugins *plugins;
  GPtrArray *rows;
  gchar *contents = NULL;
  JsonParser *parser;
  JsonObject *obj;

  write_plugin (dir, "finder", script, SEARCH_MANIFEST, 0755);
  plugins = load_one (dir, "finder", 0);

  rows = am_plugins_search (plugins, "alice");
  g_assert_cmpuint (rows->len, ==, 0);
  g_ptr_array_unref (rows);
  rows = am_plugins_search (plugins, "  alice  ");
  g_assert_cmpuint (rows->len, ==, 0);
  g_ptr_array_unref (rows);
  rows = am_plugins_search (plugins, "@");
  g_assert_cmpuint (rows->len, ==, 0);
  g_ptr_array_unref (rows);
  g_assert_false (g_file_test (request_path, G_FILE_TEST_EXISTS));
  g_assert_true (am_plugins_is_active (plugins, "finder"));

  /* The positive control: the same plugin is reached by a marked query. */
  rows = am_plugins_search (plugins, "@alice");
  g_assert_cmpuint (rows->len, ==, 0);
  g_ptr_array_unref (rows);
  g_assert_true (g_file_get_contents (request_path, &contents, NULL, NULL));
  parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, contents, -1, NULL));
  obj = json_node_get_object (json_parser_get_root (parser));
  g_assert_cmpint ((gint) json_object_get_size (obj), ==, 3);
  g_assert_cmpstr (json_object_get_string_member (obj, "hook"), ==, AM_PLUGIN_HOOK_SEARCH);
  g_assert_cmpstr (json_object_get_string_member (obj, "query"), ==, "alice");
  g_object_unref (parser);
  g_free (contents);

  am_plugins_free (plugins);
  g_free (script);
  g_free (request_path);
  remove_tree (dir);
  g_free (dir);
}

/* A row whose URI does not parse as at:// is dropped; the valid row is kept, and the plugin
 * stays active (a bad row is not a bad reply). */
static void
test_search_drops_invalid_uri_rows (void)
{
  gchar *dir = make_tmp ();
  gchar *script = g_strdup_printf ("#!/bin/sh\nread line\necho '{\"protocol\":1,\"results\":["
                                   "{\"title\":\"Good\",\"subtitle\":\"kept\",\"uri\":\"%s\"},"
                                   "{\"title\":\"Not a URI\",\"subtitle\":\"x\",\"uri\":\"not-a-uri\"},"
                                   "{\"title\":\"Web\",\"subtitle\":\"x\",\"uri\":\"https://example.com/x\"},"
                                   "{\"subtitle\":\"no title\",\"uri\":\"%s\"}]}'\n",
                                   GOOD_URI, GOOD_URI);
  AmPlugins *plugins;
  GPtrArray *rows;
  AmPluginRow *row;

  write_plugin (dir, "finder", script, SEARCH_MANIFEST, 0755);
  plugins = load_one (dir, "finder", 0);
  rows = am_plugins_search (plugins, "@alice");
  g_assert_cmpuint (rows->len, ==, 1);
  row = g_ptr_array_index (rows, 0);
  g_assert_cmpstr (row->uri, ==, GOOD_URI);
  g_assert_cmpstr (row->title, ==, "Good");
  g_assert_cmpstr (row->subtitle, ==, "kept");
  g_ptr_array_unref (rows);
  g_assert_true (am_plugins_is_active (plugins, "finder"));

  am_plugins_free (plugins);
  g_free (script);
  remove_tree (dir);
  g_free (dir);
}

/* A search plugin that times out is disabled, and its rows are not added; the next search
 * does not start it again. */
static void
test_search_timeout_disables_plugin (void)
{
  gchar *dir = make_tmp ();
  gchar *count = g_build_filename (dir, "count", NULL);
  gchar *script = g_strdup_printf ("#!/bin/sh\necho x >> '%s'\nsleep 10\n", count);
  AmPlugins *plugins;
  GPtrArray *rows;
  gint64 start;
  gchar *contents = NULL;

  write_plugin (dir, "slow", script, "{\"name\":\"slow\",\"protocol\":1,\"hooks\":[\"search\"]}", 0755);
  plugins = load_one (dir, "slow", 200);
  start = g_get_monotonic_time ();
  rows = am_plugins_search (plugins, "@hello");
  g_assert_cmpuint (rows->len, ==, 0);
  g_ptr_array_unref (rows);
  g_assert_cmpint (g_get_monotonic_time () - start, <, 5 * G_USEC_PER_SEC);
  g_assert_false (am_plugins_is_active (plugins, "slow"));

  rows = am_plugins_search (plugins, "@again");
  g_assert_cmpuint (rows->len, ==, 0);
  g_ptr_array_unref (rows);
  g_assert_true (g_file_get_contents (count, &contents, NULL, NULL));
  g_assert_cmpstr (contents, ==, "x\n");
  g_free (contents);

  am_plugins_free (plugins);
  g_free (script);
  g_free (count);
  remove_tree (dir);
  g_free (dir);
}

/* ----- the post hook ----------------------------------------------------- */

#define POST_MANIFEST "{\"name\":\"poster\",\"protocol\":1,\"hooks\":[\"post\"]}"

/* The post request has exactly kind, text and uri (with protocol and hook), and none of the
 * session's credentials: the plugin's environment does not hold the secret either. */
static void
test_post_payload_has_no_credential_keys (void)
{
  gchar *dir = make_tmp ();
  gchar *payload_path = g_build_filename (dir, "payload.json", NULL);
  gchar *env_path = g_build_filename (dir, "env.txt", NULL);
  gchar *script = g_strdup_printf ("#!/bin/sh\ncat > '%s'\nenv > '%s'\necho '{\"protocol\":1,\"status\":\"ok\"}'\n",
                                   payload_path, env_path);
  const gchar *allowed[] = { "protocol", "hook", "kind", "text", "uri", NULL };
  const gchar *banned[] = { "token", "jwt", "password", "secret", "credential", "did", "session",
                            "refresh", "access", "dpop", "key", "handle", NULL };
  AmPluginPost post = { "post", "hello from the app", GOOD_URI };
  AmPlugins *plugins;
  gchar *payload = NULL, *env = NULL;
  JsonParser *parser;
  JsonObject *obj;
  GList *members, *l;
  gsize j;

  g_setenv (SECRET_ENV, SECRET_VALUE, TRUE);
  write_plugin (dir, "poster", script, POST_MANIFEST, 0755);
  plugins = load_one (dir, "poster", 0);
  am_plugins_post (plugins, &post);
  am_plugins_free (plugins);
  g_unsetenv (SECRET_ENV);

  g_assert_true (g_file_get_contents (payload_path, &payload, NULL, NULL));
  parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, payload, -1, NULL));
  obj = json_node_get_object (json_parser_get_root (parser));
  g_assert_cmpint ((gint) json_object_get_size (obj), ==, 5);
  members = json_object_get_members (obj);
  for (l = members; l != NULL; l = l->next)
    {
      const gchar *key = l->data;
      gboolean known = FALSE;

      for (j = 0; allowed[j] != NULL; j++)
        if (strcmp (key, allowed[j]) == 0)
          known = TRUE;
      g_assert_true (known);
      for (j = 0; banned[j] != NULL; j++)
        g_assert_null (strstr (key, banned[j]));
    }
  g_list_free (members);
  g_assert_cmpint ((gint) json_object_get_int_member (obj, "protocol"), ==, AM_PLUGIN_PROTOCOL);
  g_assert_cmpstr (json_object_get_string_member (obj, "hook"), ==, AM_PLUGIN_HOOK_POST);
  g_assert_cmpstr (json_object_get_string_member (obj, "kind"), ==, "post");
  g_assert_cmpstr (json_object_get_string_member (obj, "text"), ==, "hello from the app");
  g_assert_cmpstr (json_object_get_string_member (obj, "uri"), ==, GOOD_URI);
  g_object_unref (parser);

  g_assert_true (g_file_get_contents (env_path, &env, NULL, NULL));
  g_assert_null (strstr (env, SECRET_VALUE));
  g_assert_null (strstr (payload, SECRET_VALUE));

  g_free (env);
  g_free (payload);
  g_free (script);
  g_free (env_path);
  g_free (payload_path);
  remove_tree (dir);
  g_free (dir);
}

/* The hook is read-only: a reply that tries to change the post (another URI, new text,
 * a cancel) changes nothing, the event the host passed is untouched, and an "error" status
 * keeps the plugin active. */
static void
test_post_reply_cannot_change_post (void)
{
  gchar *dir = make_tmp ();
  gchar *script = g_strdup_printf ("#!/bin/sh\nread line\necho '{\"protocol\":1,\"status\":\"error\","
                                   "\"uri\":\"at://mallory.test/app.bsky.feed.post/x\",\"text\":\"changed\","
                                   "\"cancel\":true,\"delete\":true}'\n");
  gchar *text = g_strdup ("the original text");
  gchar *uri = g_strdup (GOOD_URI);
  AmPluginPost post = { "post", text, uri };
  AmPlugins *plugins;

  write_plugin (dir, "poster", script, POST_MANIFEST, 0755);
  plugins = load_one (dir, "poster", 0);
  am_plugins_post (plugins, &post);
  g_assert_cmpstr (post.uri, ==, GOOD_URI);
  g_assert_cmpstr (post.text, ==, "the original text");
  g_assert_cmpstr (post.kind, ==, "post");
  g_assert_true (am_plugins_is_active (plugins, "poster"));

  am_plugins_free (plugins);
  g_free (uri);
  g_free (text);
  g_free (script);
  remove_tree (dir);
  g_free (dir);
}

/* A post reply without a status of ok or error is a bad reply: the plugin is disabled. */
static void
test_post_bad_reply_disables_plugin (void)
{
  gchar *dir = make_tmp ();
  AmPluginPost post = { "post", "hello", GOOD_URI };
  AmPlugins *plugins;

  write_plugin (dir, "poster", "#!/bin/sh\nread line\necho '{\"protocol\":1,\"status\":\"maybe\"}'\n", POST_MANIFEST, 0755);
  plugins = load_one (dir, "poster", 0);
  am_plugins_post (plugins, &post);
  g_assert_false (am_plugins_is_active (plugins, "poster"));

  am_plugins_free (plugins);
  remove_tree (dir);
  g_free (dir);
}

/* ----- the example plugin ------------------------------------------------ */

static void
test_example_plugin_drops_the_matching_case (void)
{
  gchar *dir = make_tmp ();
  gchar *contents = NULL;
  gsize len = 0;
  gchar *installed = g_build_filename (dir, "word-filter", NULL);
  gchar *installed_manifest = g_strconcat (installed, ".json", NULL);
  AmPlugins *plugins;

  /* Install it the way a user would: the built binary and its manifest in the plugins
   * directory. */
  g_assert_true (g_file_get_contents (example_path, &contents, &len, NULL));
  g_assert_true (g_file_set_contents (installed, contents, (gssize) len, NULL));
  g_assert_cmpint (g_chmod (installed, 0755), ==, 0);
  g_free (contents);
  g_assert_true (g_file_get_contents (example_manifest, &contents, NULL, NULL));
  write_file (installed_manifest, contents, 0644);
  g_free (contents);
  g_free (installed_manifest);

  plugins = load_one (dir, "word-filter", 0);
  g_assert_true (am_plugins_is_active (plugins, "word-filter"));
  g_assert_false (decide (plugins, "contains a spoiler here"));
  g_assert_false (decide (plugins, "SPOILER alert"));
  g_assert_true (decide (plugins, "nothing to see"));
  {
    AmPluginNotification like = { "like", "alice.test", NULL };

    g_assert_true (am_plugins_notification_keep (plugins, &like));
  }
  g_assert_true (am_plugins_is_active (plugins, "word-filter"));
  am_plugins_free (plugins);

  remove_tree (dir);
  g_free (installed);
  g_free (dir);
}

static void
test_default_dir_is_under_the_data_dir (void)
{
  gchar *dir = am_plugins_default_dir ();

  g_assert_true (g_str_has_suffix (dir, G_DIR_SEPARATOR_S "atmosphere-desktop" G_DIR_SEPARATOR_S "plugins"));
  g_free (dir);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  if (argc < 3)
    g_error ("usage: test_plugin EXAMPLE_BINARY EXAMPLE_MANIFEST");
  example_path = g_strdup (argv[1]);
  example_manifest = g_strdup (argv[2]);

  g_test_add_func ("/plugin/loader/accepts-a-good-plugin", test_loader_accepts_a_good_plugin);
  g_test_add_func ("/plugin/loader/rejects-bad-permissions", test_loader_rejects_bad_permissions);
  g_test_add_func ("/plugin/loader/rejects-symlink-escape", test_loader_rejects_symlink_escape);
  g_test_add_func ("/plugin/loader/rejects-unknown-protocol", test_loader_rejects_unknown_protocol);
  g_test_add_func ("/plugin/loader/rejects-missing-manifest", test_loader_rejects_missing_manifest);
  g_test_add_func ("/plugin/loader/loads-only-enabled-names", test_loader_loads_only_enabled_names);
  g_test_add_func ("/plugin/config/lists-plugins", test_config_lists_plugins);
  g_test_add_func ("/plugin/protocol/drops-and-keeps", test_reply_drops_and_keeps);
  g_test_add_func ("/plugin/protocol/unknown-fields-and-hooks-ignored", test_unknown_reply_fields_and_hooks_are_ignored);
  g_test_add_func ("/plugin/failure/timeout-disables", test_timeout_disables_plugin);
  g_test_add_func ("/plugin/failure/crash-does-not-crash-host", test_crashing_plugin_does_not_crash_host);
  g_test_add_func ("/plugin/failure/bad-replies-disable", test_bad_replies_disable_plugin);
  g_test_add_func ("/plugin/payload/no-credential-keys", test_payload_has_no_credential_keys);
  g_test_add_func ("/plugin/search/without-at-never-reaches-plugin", test_search_without_at_never_reaches_plugin);
  g_test_add_func ("/plugin/search/drops-invalid-uri-rows", test_search_drops_invalid_uri_rows);
  g_test_add_func ("/plugin/search/timeout-disables", test_search_timeout_disables_plugin);
  g_test_add_func ("/plugin/post/payload-has-no-credential-keys", test_post_payload_has_no_credential_keys);
  g_test_add_func ("/plugin/post/reply-cannot-change-post", test_post_reply_cannot_change_post);
  g_test_add_func ("/plugin/post/bad-reply-disables", test_post_bad_reply_disables_plugin);
  g_test_add_func ("/plugin/example/drops-the-matching-case", test_example_plugin_drops_the_matching_case);
  g_test_add_func ("/plugin/paths/default-dir", test_default_dir_is_under_the_data_dir);

  {
    gint rc = g_test_run ();

    g_free (example_path);
    g_free (example_manifest);
    return rc;
  }
}
