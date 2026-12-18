#define _DEFAULT_SOURCE  /* lstat (publish-file) is POSIX, not C11 */
#include "cli.h"

#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <gio/gio.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <json-glib/json-gvariant.h>

#include <wolfram/syntax.h>

#include "accounts.h"
#include "atproto.h"
#include "composer.h"
#include "daemon.h"
#include "draft.h"
#include "post.h"
#include "queue.h"
#include "document.h"
#include "search.h"
#include "session.h"
#include "keyring.h"
#include "links.h"
#include "notify.h"
#include "oauth.h"
#include "plugin.h"
#include "session.h"
#include "sync.h"
#include "version.h"
#include "cli-internal.h"

/* sysexits.h codes, as the Python cli module's EX_* constants. */
enum
{
  EX_USAGE = 64,
  EX_DATAERR = 65,
  EX_NOINPUT = 66,
  EX_UNAVAILABLE = 69,
  EX_CANTCREAT = 73,
  EX_TEMPFAIL = 75,
  EX_NOPERM = 77,
  EX_CONFIG = 78
};

static const gchar *const NOTIFICATION_TYPES[] = {
  "replies", "mentions", "quotes", "likes", "reposts", "follows", "posts", "verification", NULL
};

/* The three URLs and the CA bundle a client is built from. */
typedef struct
{
  gchar *plc_url;
  gchar *resolver_url;   /* NULL: the handle fallback is off */
  gchar *ca_file;        /* NULL: the system trust store */
} Endpoints;

static void
endpoints_clear (Endpoints *e)
{
  g_clear_pointer (&e->plc_url, g_free);
  g_clear_pointer (&e->resolver_url, g_free);
  g_clear_pointer (&e->ca_file, g_free);
}

/* ---- paths and config ------------------------------------------------- */

static gchar *
home_dir (void)
{
  const gchar *home = g_getenv ("HOME");

  return home != NULL && *home != '\0' ? g_strdup (home) : g_strdup (g_get_home_dir ());
}

/* XDG_CONFIG_HOME, read on every call so tests can point it at a scratch directory. */
static gchar *
config_base (void)
{
  const gchar *xdg = g_getenv ("XDG_CONFIG_HOME");

  if (xdg != NULL && *xdg != '\0')
    return g_strdup (xdg);
  {
    gchar *home = home_dir ();
    gchar *base = g_build_filename (home, ".config", NULL);

    g_free (home);
    return base;
  }
}

gchar *
am_cli_config_path (void)
{
  gchar *base = config_base ();
  gchar *path = g_build_filename (base, "atmosphere-desktop", "config.json", NULL);
  gchar *legacy = g_build_filename (base, "atproto-user-sync", "config.json", NULL);
  gchar *chosen;

  /* Renamed from atproto-user-sync: keep using an existing config in place. */
  chosen = (!g_file_test (path, G_FILE_TEST_EXISTS) && g_file_test (legacy, G_FILE_TEST_EXISTS))
    ? g_strdup (legacy) : g_strdup (path);
  g_free (base);
  g_free (path);
  g_free (legacy);
  return chosen;
}

/* Paths.default().state_dir, with the same legacy fallback. */
static gchar *
state_dir_default (void)
{
  const gchar *xdg = g_getenv ("XDG_STATE_HOME");
  gchar *base;
  gchar *state;
  gchar *legacy;
  gchar *chosen;

  if (xdg != NULL && *xdg != '\0')
    base = g_strdup (xdg);
  else
    {
      gchar *home = home_dir ();

      base = g_build_filename (home, ".local", "state", NULL);
      g_free (home);
    }
  state = g_build_filename (base, "atmosphere-desktop", NULL);
  legacy = g_build_filename (base, "atproto-user-sync", NULL);
  chosen = (!g_file_test (state, G_FILE_TEST_EXISTS) && g_file_test (legacy, G_FILE_TEST_EXISTS))
    ? g_strdup (legacy) : g_strdup (state);
  g_free (base);
  g_free (state);
  g_free (legacy);
  return chosen;
}

/* JSON to a{sv}: objects become dictionaries, every value a variant. */
static GVariant *
json_to_dict (JsonNode *node, GError **error)
{
  GVariant *dict;

  if (node == NULL || !JSON_NODE_HOLDS_OBJECT (node))
    return g_variant_new_array (G_VARIANT_TYPE ("{sv}"), NULL, 0);
  dict = json_gvariant_deserialize (node, "a{sv}", error);
  return dict;
}

static gint
compare_names (gconstpointer a, gconstpointer b)
{
  return strcmp (a, b);
}

/* A JSON node with its object keys sorted, as Python's sort_keys=True. */
static JsonNode *
sorted_node (JsonNode *node)
{
  if (JSON_NODE_HOLDS_OBJECT (node))
    {
      JsonObject *src = json_node_get_object (node);
      JsonObject *dst = json_object_new ();
      GList *names = json_object_get_members (src);
      GList *l;
      JsonNode *out = json_node_new (JSON_NODE_OBJECT);

      names = g_list_sort (names, compare_names);
      for (l = names; l != NULL; l = l->next)
        json_object_set_member (dst, l->data, sorted_node (json_object_get_member (src, l->data)));
      g_list_free (names);
      json_node_take_object (out, dst);
      return out;
    }
  if (JSON_NODE_HOLDS_ARRAY (node))
    {
      JsonArray *src = json_node_get_array (node);
      JsonArray *dst = json_array_new ();
      guint i;
      JsonNode *out = json_node_new (JSON_NODE_ARRAY);

      for (i = 0; i < json_array_get_length (src); i++)
        json_array_add_element (dst, sorted_node (json_array_get_element (src, i)));
      json_node_take_array (out, dst);
      return out;
    }
  return json_node_copy (node);
}

/* The config as a{sv}, or an empty dict if there is none (load_config). A file that
 * is not JSON is an error; the caller prints it and exits 1, as Python's SystemExit. */
GVariant *
am_cli_load_config (GError **error)
{
  gchar *path = am_cli_config_path ();
  gchar *text = NULL;
  gsize len = 0;
  GVariant *dict = NULL;

  if (!g_file_test (path, G_FILE_TEST_EXISTS))
    {
      g_free (path);
      return g_variant_new_array (G_VARIANT_TYPE ("{sv}"), NULL, 0);
    }
  if (!g_file_get_contents (path, &text, &len, error))
    {
      g_free (path);
      return NULL;
    }
  {
    JsonParser *parser = json_parser_new ();

    if (!json_parser_load_from_data (parser, text, (gssize) len, error))
      {
        GError *parse = *error;

        *error = g_error_new (AM_ERROR, AM_ERROR_INVALID_INPUT, "%s is not valid JSON: %s", path, parse->message);
        g_error_free (parse);
      }
    else
      dict = json_to_dict (json_parser_get_root (parser), error);
    g_object_unref (parser);
  }
  g_free (text);
  g_free (path);
  return dict;
}

/* Writes the config as indented JSON with sorted keys and a final newline (save_config).
 * The file is replaced atomically with mode 0644. */
gboolean
am_cli_save_config (GVariant *config, GError **error)
{
  gchar *path = am_cli_config_path ();
  gchar *dir = g_path_get_dirname (path);
  JsonNode *node = json_gvariant_serialize (config);
  JsonNode *sorted;
  JsonGenerator *gen;
  gchar *data;
  gsize len;
  gboolean ok;

  if (node == NULL)
    {
      node = json_node_new (JSON_NODE_OBJECT);
      json_node_take_object (node, json_object_new ());
    }
  sorted = sorted_node (node);
  gen = json_generator_new ();
  json_generator_set_pretty (gen, TRUE);
  json_generator_set_indent (gen, 2);
  json_generator_set_root (gen, sorted);
  data = json_generator_to_data (gen, &len);
  data = g_realloc (data, len + 2);
  data[len++] = '\n';
  data[len] = '\0';

  ok = g_mkdir_with_parents (dir, 0755) == 0
    && g_file_set_contents_full (path, data, len, G_FILE_SET_CONTENTS_CONSISTENT, 0644, error);
  if (!ok && error != NULL && *error == NULL)
    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_FAILED, "cannot create %s", dir);

  g_free (data);
  g_object_unref (gen);
  json_node_free (sorted);
  json_node_free (node);
  g_free (dir);
  g_free (path);
  return ok;
}

/* A string setting from the config, or NULL when absent or not a string. New string. */
static gchar *
cfg_string (GVariant *cfg, const gchar *key)
{
  gchar *value = NULL;
  GVariant *v = g_variant_lookup_value (cfg, key, G_VARIANT_TYPE_STRING);

  if (v != NULL)
    {
      value = g_strdup (g_variant_get_string (v, NULL));
      g_variant_unref (v);
    }
  return value;
}

/* The plugins the config enables, loaded from the plugins directory (plugin.h). Loaded
 * once per process: a plugin disabled after a failure stays off until the next start. */
static AmPlugins *
load_plugins (GVariant *cfg)
{
  gchar *dir = am_plugins_default_dir ();
  GStrv enabled = am_plugins_enabled (cfg);
  AmPlugins *plugins = am_plugins_load (dir, (const gchar * const *) enabled, AM_PLUGIN_TIMEOUT_MS);

  g_strfreev (enabled);
  g_free (dir);
  return plugins;
}

/* the Python cli module's pick(): the command line beats the config beats the default. An explicit
 * "" counts as set. New string. */
static gchar *
pick (const gchar *arg, GVariant *cfg, const gchar *key, const gchar *fallback)
{
  if (arg != NULL)
    return g_strdup (arg);
  {
    gchar *value = cfg_string (cfg, key);

    return value != NULL ? value : g_strdup (fallback);
  }
}

static void
make_endpoints (const CliGlobal *g, GVariant *cfg, Endpoints *e)
{
  gchar *plc = pick (g->plc_url, cfg, "plc_url", AM_ATPROTO_DEFAULT_PLC_URL);
  gchar *resolver = pick (g->resolver_url, cfg, "resolver_url", AM_ATPROTO_DEFAULT_RESOLVER_URL);

  e->plc_url = *plc != '\0' ? plc : (g_free (plc), g_strdup (AM_ATPROTO_DEFAULT_PLC_URL));
  /* "" disables the fallback resolver: only HTTPS well-known is used. */
  e->resolver_url = *resolver != '\0' ? resolver : (g_free (resolver), NULL);
  e->ca_file = g_strdup (g->ca_file != NULL && *g->ca_file != '\0' ? g->ca_file : NULL);
  if (e->ca_file == NULL)
    e->ca_file = cfg_string (cfg, "ca_file");
  if (e->ca_file != NULL && *e->ca_file == '\0')
    g_clear_pointer (&e->ca_file, g_free);
}

static AmAtprotoClient *
make_client (const Endpoints *e)
{
  return am_atproto_client_new (e->plc_url, e->resolver_url, e->ca_file);
}

/* The notification cursor and held state belong to one account: forget them. */
static void
forget_notification_state (void)
{
  gchar *dir = state_dir_default ();
  gchar *path = g_build_filename (dir, AM_NOTIFY_STATE_FILE, NULL);

  if (g_file_test (path, G_FILE_TEST_EXISTS))
    {
      AmNotifyCursor *cursor = am_notify_cursor_new (dir, NULL);

      if (cursor != NULL)
        {
          am_notify_cursor_reset (cursor, NULL);
          am_notify_cursor_free (cursor);
        }
    }
  g_free (path);
  g_free (dir);
}

/* A new dictionary with key set to value (which is consumed). */
static GVariant *
cfg_with (GVariant *cfg, const gchar *key, GVariant *value)
{
  GVariantDict dict;
  GVariant *out;

  g_variant_dict_init (&dict, cfg);
  g_variant_dict_insert_value (&dict, key, value);
  out = g_variant_dict_end (&dict);
  return out;
}

static gboolean
linked_did (GVariant *cfg, gchar **did)
{
  *did = cfg_string (cfg, "did");
  if (*did == NULL)
    g_printerr (_("atmosphere-desktop: no account linked; run 'atmosphere-desktop set <did>' first\n"));
  return *did != NULL;
}

static void
links_urls (GVariant *cfg, gchar **web_client)
{
  *web_client = cfg_string (cfg, "web_client");
  if (*web_client == NULL)
    *web_client = g_strdup (AM_LINKS_DEFAULT_WEB_CLIENT);
}

/* ---- errors ------------------------------------------------------------ */

gint
am_cli_exit_code (const GError *error)
{
  if (error == NULL)
    return 0;
  if (g_error_matches (error, AM_ERROR, AM_ERROR_POST))
    return EX_DATAERR;
  if (am_atproto_error_is_temporary (error))
    return EX_TEMPFAIL;
  if (g_error_matches (error, AM_ERROR, AM_ERROR_LOCAL_WRITE)
      || g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_FAILED)
      || error->domain == G_FILE_ERROR || error->domain == G_IO_ERROR)
    return EX_CANTCREAT;
  return EX_UNAVAILABLE;
}

/* Keyring problems: the keyring is locked or missing. Python exits 77 for these. */
static gboolean
is_keyring_error (const GError *error)
{
  return g_error_matches (error, AM_ERROR, AM_ERROR_KEYRING)
    || g_error_matches (error, AM_ERROR, AM_ERROR_UNAVAILABLE);
}

/* Print a command's error and return its exit code, as cli.main's handlers do. */
static gint
report (GError *error)
{
  gint code;

  if (am_atproto_error_is_temporary (error))
    {
      g_printerr (_("atmosphere-desktop: nothing changed, will retry later: %s\n"), error->message);
      code = EX_TEMPFAIL;
    }
  else if (g_error_matches (error, AM_ERROR, AM_ERROR_AUTH) || is_keyring_error (error))
    {
      g_printerr ("atmosphere-desktop: %s\n", error->message);
      code = EX_NOPERM;
    }
  else
    {
      g_printerr ("atmosphere-desktop: %s\n", error->message);
      code = am_cli_exit_code (error);
    }
  g_error_free (error);
  return code;
}

/* ---- commands ----------------------------------------------------------- */

/* Python's actor.strip().lstrip("@"). New string. */
static gchar *
strip_actor (const gchar *text)
{
  gchar *s = g_strstrip (g_strdup (text));
  gchar *p = s;
  gchar *out;

  while (*p == '@')
    p++;
  out = g_strdup (p);
  g_free (s);
  return out;
}

/* The DIDs the app accepts: strict did:plc, or did:web. Other methods are refused even
 * though the generic DID grammar allows them (wolfram.did_is_supported). */
static gboolean
did_supported (const gchar *did)
{
  if (g_str_has_prefix (did, "did:plc:"))
    return wf_syntax_did_plc_is_valid (did);
  if (g_str_has_prefix (did, "did:web:"))
    return wf_syntax_did_is_valid (did);
  return FALSE;
}

static gint
cmd_set (const CliGlobal *g, GVariant **cfg, const gchar *arg)
{
  Endpoints e = { 0 };
  AmAtprotoClient *client;
  AmAtprotoIdentity ident = { 0 };
  GError *error = NULL;
  gchar *actor = strip_actor (arg);
  gchar *old = cfg_string (*cfg, "did");
  gint code = 0;

  make_endpoints (g, *cfg, &e);
  client = make_client (&e);
  if (!g_str_has_prefix (actor, "did:"))
    {
      if (!am_atproto_resolve (client, actor, &ident, &error))
        {
          if (g_error_matches (error, AM_ERROR, AM_ERROR_PROFILE) || g_error_matches (error, AM_ERROR, AM_ERROR_XRPC)
              || g_error_matches (error, AM_ERROR, AM_ERROR_AUTH) || am_atproto_error_is_temporary (error))
            {
              g_printerr (_("atmosphere-desktop: could not resolve the handle '%s' (%s).\n"
                            "Give your account's DID instead (did:plc:... or did:web:...): it needs no "
                            "handle lookup. It is the part after at:// in a link to any of your posts or "
                            "your profile record.\n"), actor, error->message);
              code = am_atproto_error_is_temporary (error) ? EX_TEMPFAIL : EX_USAGE;
              g_error_free (error);
              goto out;
            }
          code = report (error);
          goto out;
        }
    }
  else if (!did_supported (actor))
    {
      g_printerr (_("atmosphere-desktop: '%s' is not a supported DID (did:plc:... or did:web:...)\n"), actor);
      code = EX_USAGE;
      goto out;
    }
  else if (!am_atproto_resolve_did (client, actor, &ident, &error))
    {
      code = report (error);
      goto out;
    }

  if (g_strcmp0 (old, ident.did) != 0)
    forget_notification_state ();
  {
    GVariant *next = cfg_with (*cfg, "did", g_variant_new_string (ident.did));

    if (g->plc_url != NULL)
      next = cfg_with (next, "plc_url", g_variant_new_string (g->plc_url));
    if (g->resolver_url != NULL)
      next = cfg_with (next, "resolver_url", g_variant_new_string (g->resolver_url));
    if (g->ca_file != NULL)
      next = cfg_with (next, "ca_file", g_variant_new_string (g->ca_file));
    g_variant_unref (*cfg);
    *cfg = next;
  }
  if (!am_cli_save_config (*cfg, &error))
    {
      code = report (error);
      goto out;
    }
  if (ident.handle != NULL)
    g_print (_("Linked to %s (@%s). Run 'atmosphere-desktop sync' to apply.\n"), ident.did, ident.handle);
  else
    g_print (_("Linked to %s. Run 'atmosphere-desktop sync' to apply.\n"), ident.did);

out:
  am_atproto_identity_clear (&ident);
  am_atproto_client_free (client);
  endpoints_clear (&e);
  g_free (old);
  g_free (actor);
  return code;
}

/* The exit code the Python cli module's SEVERITY ranks: a lasting problem beats a local write failure,
 * which beats "try again later". Other codes rank 0. */
static gint
severity (gint code)
{
  switch (code)
    {
    case EX_UNAVAILABLE: return 3;
    case EX_CANTCREAT: return 2;
    case EX_TEMPFAIL: return 1;
    default: return 0;
    }
}

/* sync: bring the local account in line with the linked profile (cli.cmd_sync). */
static gint
cmd_sync (const CliGlobal *g, GVariant *cfg, gboolean dry_run, gboolean force)
{
  gchar *did = NULL;
  AmAccounts *accounts = NULL;
  AmSyncPaths *paths;
  AmSyncResult result;
  Endpoints e = { 0 };
  AmAtprotoClient *client;
  GError *error = NULL;
  gint code = 0;
  gchar *label;
  guint i;

  if (!linked_did (cfg, &did))
    return EX_CONFIG;

  accounts = am_accounts_new (&error);
  if (accounts == NULL)
    {
      /* Without AccountsService only ~/.face is updated; any other failure is an error. */
      if (!g_error_matches (error, AM_ERROR, AM_ERROR_UNAVAILABLE))
        {
          g_free (did);
          return report (error);
        }
      g_printerr ("atmosphere-desktop: %s\n", error->message);
      g_clear_error (&error);
    }

  paths = am_sync_paths_default (NULL);
  make_endpoints (g, cfg, &e);
  client = make_client (&e);
  am_sync_result_init (&result);
  if (!am_sync_run (did, client, accounts, paths, dry_run, force, &result, &error))
    {
      code = report (error);
      goto out;
    }

  label = result.handle != NULL ? g_strdup_printf ("@%s", result.handle) : g_strdup (did);
  for (i = 0; i < result.warnings->len; i++)
    g_printerr (_("atmosphere-desktop: warning: %s\n"), (const gchar *) g_ptr_array_index (result.warnings, i));
  if (result.changes->len == 0 && result.errors->len == 0)
    g_print (_("%s: up to date\n"), label);
  for (i = 0; i < result.changes->len; i++)
    g_print (dry_run ? _("%s: would change %s\n") : _("%s: changed %s\n"), label,
             (const gchar *) g_ptr_array_index (result.changes, i));
  for (i = 0; i < result.errors->len; i++)
    {
      const GError *e_i = g_ptr_array_index (result.errors, i);
      gint c = am_cli_exit_code (e_i);

      g_printerr ("atmosphere-desktop: %s\n", e_i->message);
      code = severity (c) > severity (code) ? c : code;
    }
  g_free (label);

out:
  am_sync_result_clear (&result);
  am_atproto_client_free (client);
  endpoints_clear (&e);
  am_sync_paths_free (paths);
  if (accounts != NULL)
    am_accounts_free (accounts);
  g_free (did);
  return code;
}

/* status: the config path, the linked DID and what the last sync recorded (cli.cmd_status). */
static gint
cmd_status (GVariant *cfg)
{
  AmSyncPaths *paths = am_sync_paths_default (NULL);
  GVariant *state = am_sync_load_state (paths, NULL);
  gchar *config = am_cli_config_path ();
  gchar *did = cfg_string (cfg, "did");
  static const gchar *const keys[] = { "handle", "display_name", "avatar_cid", NULL };
  gint i;

  g_print (_("config: %s\n"), config);
  g_print (_("linked DID: %s\n"), did != NULL && *did != '\0' ? did : _("(none)"));
  for (i = 0; keys[i] != NULL; i++)
    {
      gchar *value = am_sync_state_string (state, keys[i]);
      gchar *label = g_strdup (keys[i]);

      g_strdelimit (label, "_", ' ');
      g_print (_("last synced %s: %s\n"), label, value != NULL && *value != '\0' ? value : "-");
      g_free (label);
      g_free (value);
    }
  g_free (did);
  g_free (config);
  g_variant_unref (state);
  am_sync_paths_free (paths);
  return 0;
}

static gint
cmd_unlink (GVariant **cfg)
{
  gchar *path = am_cli_config_path ();
  gint code = 0;

  (void) cfg;
  forget_notification_state ();
  /* unlink(missing_ok=True): only a failure to remove is an error. */
  if (g_unlink (path) != 0 && errno != ENOENT)
    {
      g_printerr ("atmosphere-desktop: %s: %s\n", path, g_strerror (errno));
      code = EX_CANTCREAT;
    }
  g_free (path);
  if (code == 0)
    g_print (_("Unlinked. The current name and picture are left as they are.\n"));
  return code;
}

/* Read one line from standard input without its newline, as --password-stdin. */
static gchar *
read_password_line (void)
{
  GString *line = g_string_new (NULL);
  gint c;

  while ((c = getchar ()) != EOF && c != '\n')
    g_string_append_c (line, (gchar) c);
  return g_string_free (line, FALSE);
}

/* An app password typed at a prompt, with echo off when stdin is a terminal. */
static gchar *
prompt_password (const gchar *prompt)
{
  struct termios saved;
  gboolean tty = isatty (STDIN_FILENO);
  gchar *password;

  g_printerr ("%s", prompt);
  if (tty && tcgetattr (STDIN_FILENO, &saved) == 0)
    {
      struct termios quiet = saved;

      quiet.c_lflag &= ~(tcflag_t) ECHO;
      tcsetattr (STDIN_FILENO, TCSANOW, &quiet);
      password = read_password_line ();
      tcsetattr (STDIN_FILENO, TCSANOW, &saved);
      g_printerr ("\n");
    }
  else
    password = read_password_line ();
  return password;
}

static gboolean
open_url_cb (const gchar *url, gpointer user_data, GError **error)
{
  (void) user_data;
  return am_links_open_url (url, error);
}

/* The keyring and the session for the linked account (open_session). */
static AmSession *
open_session (const CliGlobal *g, GVariant *cfg, AmKeyring *store, GError **error)
{
  gchar *did = NULL;
  Endpoints e = { 0 };
  AmAtprotoClient *client;
  AmAtprotoIdentity ident = { 0 };
  gchar *appview;
  AmSession *session = NULL;

  if ((did = cfg_string (cfg, "did")) == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_AUTH, _("no account linked; run 'atmosphere-desktop set <did>' first"));
      return NULL;
    }
  make_endpoints (g, cfg, &e);
  client = make_client (&e);
  appview = cfg_string (cfg, "appview");
  if (appview == NULL)
    appview = g_strdup (AM_SESSION_DEFAULT_APPVIEW);
  if (am_atproto_resolve_did (client, did, &ident, error))
    session = am_session_open (&ident, store, e.plc_url, e.ca_file, appview, error);
  am_atproto_identity_clear (&ident);
  am_atproto_client_free (client);
  endpoints_clear (&e);
  g_free (appview);
  g_free (did);
  return session;
}

static gint
cmd_login (const CliGlobal *g, GVariant *cfg, gboolean app_password, gboolean password_stdin)
{
  gchar *did = NULL;
  Endpoints e = { 0 };
  AmAtprotoClient *client;
  AmAtprotoIdentity ident = { 0 };
  AmKeyring *store;
  GError *error = NULL;
  gchar *appview;
  gint code = 0;

  if (!linked_did (cfg, &did))
    return EX_CONFIG;
  make_endpoints (g, cfg, &e);
  client = make_client (&e);
  appview = cfg_string (cfg, "appview");
  if (appview == NULL)
    appview = g_strdup (AM_SESSION_DEFAULT_APPVIEW);
  if (!am_atproto_resolve_did (client, did, &ident, &error))
    {
      code = report (error);
      goto out;
    }
  store = am_keyring_new (&error);
  if (store == NULL)
    {
      code = report (error);
      goto out;
    }

  if (app_password || password_stdin)
    {
      gchar *password;
      AmSession *session;

      if (password_stdin)
        password = read_password_line ();
      else
        {
          g_printerr (_("Use an app password (Settings > Privacy and security > App passwords), "
                        "not your main password.\n"));
          password = prompt_password (_("App password: "));
        }
      if (password == NULL || *password == '\0')
        {
          g_printerr (_("atmosphere-desktop: no password given\n"));
          code = EX_USAGE;
          g_free (password);
          am_keyring_free (store);
          goto out;
        }
      session = am_session_login (&ident, store, password, e.ca_file, appview, &error);
      g_free (password);
      if (session == NULL)
        {
          code = report (error);
          am_keyring_free (store);
          goto out;
        }
      am_session_free (session);
      g_print (_("Signed in as %s with an app password. It is kept in your desktop keyring.\n"), did);
    }
  else
    {
      AmOAuthSession *session;

      g_printerr (_("Opening your browser to sign in. Approve the request there.\n"));
      session = am_oauth_sign_in (&ident, store, e.plc_url, e.ca_file, appview, open_url_cb, NULL, &error);
      if (session == NULL)
        {
          code = report (error);
          am_keyring_free (store);
          goto out;
        }
      am_oauth_session_free (session);
      g_print (_("Signed in as %s with OAuth. The session is kept in your desktop keyring.\n"), did);
    }
  am_keyring_free (store);

out:
  am_atproto_identity_clear (&ident);
  am_atproto_client_free (client);
  endpoints_clear (&e);
  g_free (appview);
  g_free (did);
  return code;
}

static gint
cmd_logout (const CliGlobal *g, GVariant *cfg)
{
  gchar *did = NULL;
  AmKeyring *store;
  AmSession *session;
  GError *error = NULL;
  gint code = 0;

  if (!linked_did (cfg, &did))
    return EX_CONFIG;
  store = am_keyring_new (&error);
  if (store == NULL)
    {
      code = report (error);
      g_free (did);
      return code;
    }
  session = open_session (g, cfg, store, &error);
  if (session != NULL)
    {
      if (!am_session_logout (session, &error))
        {
          if (!g_error_matches (error, AM_ERROR, AM_ERROR_AUTH))
            {
              code = report (error);
              am_session_free (session);
              am_keyring_free (store);
              g_free (did);
              return code;
            }
          g_clear_error (&error);
          am_keyring_clear (store, did, NULL);
        }
      am_session_free (session);
    }
  else if (g_error_matches (error, AM_ERROR, AM_ERROR_AUTH))
    {
      g_clear_error (&error);
      am_keyring_clear (store, did, NULL);
    }
  else
    {
      code = report (error);
      am_keyring_free (store);
      g_free (did);
      return code;
    }
  am_keyring_free (store);
  forget_notification_state ();
  g_print (_("Signed out; the keyring entry is removed.\n"));
  g_free (did);
  return code;
}

/* Tells the post hook about a post that is published (plugin.h). Read-only: the post stands,
 * whatever a plugin answers. Only "post" is sent: these callers never post a reply or a quote
 * (reply_to is always NULL). */
static void
notify_posted (GVariant *cfg, const gchar *text, const gchar *uri)
{
  AmPlugins *plugins = load_plugins (cfg);
  AmPluginPost post = { "post", text, uri };

  am_plugins_post (plugins, &post);
  am_plugins_free (plugins);
}

/* The composer's publish callback: post through the session, as the window's Post button does. */
typedef struct
{
  AmSession *session;
  AmAtprotoClient *client;
  GVariant *cfg;          /* borrowed: the config, for the post hook */
} ComposeCtx;

/* The queue flush for the window, defined with the queue commands below. */
static gboolean compose_flush (gpointer data, AmQueueFlushResult *result, GError **error);

static gchar *
compose_publish (const gchar *text, GPtrArray *images, gpointer data, GError **error)
{
  ComposeCtx *ctx = data;
  gchar *uri = am_post_publish (ctx->session, ctx->client, text, images, NULL, NULL, error);

  if (uri != NULL)
    notify_posted (ctx->cfg, text, uri);
  return uri;
}

/* The web address shown after posting. If the at:// URI has none, the URI itself is shown. */
static gchar *
compose_web_url (const gchar *uri, gpointer data)
{
  GError *error = NULL;
  gchar *url = am_links_web_url (uri, data, &error);

  if (url == NULL)
    {
      g_error_free (error);
      return g_strdup (uri);
    }
  return url;
}

/* Open the post window with the files and starting text (Python's cmd_compose). The
 * session is opened before the window, so a missing account fails without showing it. */
static gint
cmd_compose (const CliGlobal *g, GVariant *cfg, const gchar *text, const gchar * const *files)
{
  gchar *did = NULL;
  AmKeyring *store;
  AmSession *session;
  AmAtprotoClient *client;
  ComposeCtx ctx;
  AmComposerOptions options = { NULL, NULL, NULL };
  Endpoints e = { 0 };
  gchar *web_client;
  gchar *dir;
  GError *error = NULL;
  gint code;

  if (!linked_did (cfg, &did))
    return EX_NOPERM;
  g_free (did);
  store = am_keyring_new (&error);
  if (store == NULL)
    return report (error);
  session = open_session (g, cfg, store, &error);
  if (session == NULL)
    {
      am_keyring_free (store);
      return report (error);
    }
  make_endpoints (g, cfg, &e);
  client = make_client (&e);
  endpoints_clear (&e);
  links_urls (cfg, &web_client);

  ctx.session = session;
  ctx.client = client;
  ctx.cfg = cfg;
  dir = state_dir_default ();
  options.state_dir = dir;
  options.flush = compose_flush;
  options.flush_data = &ctx;
  code = am_composer_run (compose_publish, &ctx, (const gchar * const *) files, text ? text : "",
                          compose_web_url, web_client, &options, &error);
  if (error != NULL)
    code = report (error);

  g_free (dir);
  g_free (web_client);
  am_atproto_client_free (client);
  am_session_free (session);
  am_keyring_free (store);
  return code;
}

/* The text of a post: the argument, or all of standard input for "-" (cli.cmd_post).
 * Must be UTF-8. New string, or NULL with error set. */
static gchar *
post_text (const gchar *arg, GError **error)
{
  GString *text = g_string_new (NULL);
  gchar buf[4096];
  gsize n;

  if (g_strcmp0 (arg, "-") == 0)
    {
      while ((n = fread (buf, 1, sizeof buf, stdin)) > 0)
        g_string_append_len (text, buf, (gssize) n);
    }
  else if (arg != NULL)
    g_string_append (text, arg);
  if (!g_utf8_validate (text->str, (gssize) text->len, NULL))
    {
      g_string_free (text, TRUE);
      g_set_error (error, AM_ERROR, AM_ERROR_POST, "the text is not valid UTF-8");
      return NULL;
    }
  return g_string_free (text, FALSE);
}

/* The failures a queued post can be retried after: no network, or a temporary server refusal. */
static gboolean
is_network_failure (const GError *error)
{
  return g_error_matches (error, AM_ERROR, AM_ERROR_NETWORK) || g_error_matches (error, AM_ERROR, AM_ERROR_TEMPORARY);
}

/* A post that failed for network reasons is saved to the queue (queue.c), not lost. Nothing is
 * sent again until the user runs queue flush. Consumes error. */
static gint
queue_after_failure (const gchar *text, GError *error)
{
  gchar *dir = state_dir_default ();
  GError *queue_error = NULL;
  AmQueueItem *item = am_queue_add (dir, text, &queue_error);
  gint code;

  if (item == NULL)
    {
      g_printerr ("atmosphere-desktop: %s\n", queue_error->message);
      g_error_free (queue_error);
      code = report (error);
    }
  else
    {
      g_printerr (_("atmosphere-desktop: %s\nSaved to the queue as %s. Send it with 'atmosphere-desktop queue flush'.\n"),
                  error->message, item->id);
      g_error_free (error);
      code = EX_TEMPFAIL;
      am_queue_item_free (item);
    }
  g_free (dir);
  return code;
}

/* post: publish one post with optional images, as cli.cmd_post. paths, alts and langs are
 * the --image, --alt and --lang values (NULL when none). The account's session is used; the
 * post goes out only on this explicit command. Prints the post's web address. */
static gint
cmd_post (const CliGlobal *g, GVariant *cfg, const gchar *text_arg, gchar **paths, gchar **alts, gchar **langs)
{
  gint n_paths = paths != NULL ? (gint) g_strv_length (paths) : 0;
  gint n_alts = alts != NULL ? (gint) g_strv_length (alts) : 0;
  GPtrArray *images = NULL;
  gchar *text = NULL;
  gchar *did = NULL;
  gchar *web_client = NULL;
  gchar *url = NULL;
  AmKeyring *store = NULL;
  AmSession *session = NULL;
  AmAtprotoClient *client = NULL;
  Endpoints e = { 0 };
  GError *error = NULL;
  gchar *uri;
  gint code = 0;
  gint i;

  text = post_text (text_arg, &error);
  if (text == NULL)
    return report (error);
  if (n_alts > n_paths)
    {
      g_printerr (_("atmosphere-desktop: more --alt texts than --image files\n"));
      g_free (text);
      return EX_USAGE;
    }

  /* Every image is read before anything is sent, so a missing file posts nothing. */
  images = g_ptr_array_new_with_free_func ((GDestroyNotify) am_post_image_free);
  for (i = 0; i < n_paths; i++)
    {
      AmPostImage *image = g_new0 (AmPostImage, 1);
      gchar *contents = NULL;
      gsize len = 0;

      if (!g_file_get_contents (paths[i], &contents, &len, &error))
        {
          g_printerr ("atmosphere-desktop: %s\n", error->message);
          g_clear_error (&error);
          g_free (image);
          code = EX_NOINPUT;
          goto out;
        }
      image->data = g_bytes_new_take (contents, len);
      image->alt = g_strdup (i < n_alts ? alts[i] : "");
      g_ptr_array_add (images, image);
    }

  /* Checked before the keyring is touched, as Python's open_session does. */
  if (!linked_did (cfg, &did))
    {
      code = EX_NOPERM;
      goto out;
    }
  store = am_keyring_new (&error);
  if (store == NULL)
    {
      code = report (error);
      goto out;
    }
  session = open_session (g, cfg, store, &error);
  if (session == NULL)
    {
      code = report (error);
      goto out;
    }

  make_endpoints (g, cfg, &e);
  client = make_client (&e);
  uri = am_post_publish (session, client, text, images, langs, NULL, &error);
  if (uri == NULL)
    {
      /* A text-only post that failed for network reasons is kept in the queue, not lost. */
      if (images->len == 0 && is_network_failure (error))
        code = queue_after_failure (text, error);
      else
        code = report (error);
      goto out;
    }
  notify_posted (cfg, text, uri);
  links_urls (cfg, &web_client);
  url = am_links_web_url (uri, web_client, &error);
  g_free (uri);
  if (url == NULL)
    {
      code = report (error);
      goto out;
    }
  g_print ("%s\n", url);

out:
  g_free (url);
  g_free (web_client);
  g_free (did);
  g_free (text);
  if (images != NULL)
    g_ptr_array_unref (images);
  am_atproto_client_free (client);
  endpoints_clear (&e);
  if (session != NULL)
    am_session_free (session);
  if (store != NULL)
    am_keyring_free (store);
  return code;
}

/* Publish a standard.site document record with metadata only. Without --confirm nothing is
 * written: the metadata is shown and the command says how to publish it. */
static gint
cmd_publish_document (const CliGlobal *g, GVariant *cfg, const gchar *title, const gchar *site, const gchar *path,
                      gboolean confirm)
{
  AmKeyring *store = NULL;
  AmSession *session = NULL;
  GError *error = NULL;
  gchar *did = NULL;
  gchar *uri;
  gint code = 0;

  (void) g;
  if (title == NULL || site == NULL)
    {
      g_printerr (_("atmosphere-desktop: the following arguments are required: %s\n"),
                  title == NULL ? "--title" : "--site");
      return EX_USAGE;
    }
  if (!confirm)
    {
      g_print (_("Title: %s\nSite: %s\nPath: %s\n"), title, site, path != NULL ? path : _("(none)"));
      g_print (_("Nothing was written. Run again with --confirm to publish this document record.\n"));
      return 0;
    }

  /* Checked before the keyring is touched, as Python's open_session does. */
  if (!linked_did (cfg, &did))
    return EX_NOPERM;
  store = am_keyring_new (&error);
  if (store == NULL)
    return report (error);
  session = open_session (g, cfg, store, &error);
  if (session == NULL)
    {
      code = report (error);
      goto out;
    }
  uri = am_document_publish (session, title, site, path, &error);
  if (uri == NULL)
    {
      code = report (error);
      goto out;
    }
  g_print ("%s\n", uri);
  g_free (uri);

out:
  g_free (did);
  if (session != NULL)
    am_session_free (session);
  if (store != NULL)
    am_keyring_free (store);
  return code;
}

/* publish-file: the file manager's action. The file is read here only to take its title (the
 * first heading, else the file name); its body is never sent. The same confirm gate as
 * publish-document applies, so without --confirm nothing is written. Symbolic links and
 * files over 1 MiB are refused. */
#define PUBLISH_FILE_MAX (1024 * 1024)

static gint
cmd_publish_file (const CliGlobal *g, GVariant *cfg, const gchar *file, const gchar *site, const gchar *path,
                  gboolean confirm)
{
  GError *error = NULL;
  struct stat st;
  g_autofree gchar *text = NULL;
  g_autofree gchar *title = NULL;
  gsize len = 0;

  if (g_lstat (file, &st) != 0 || !S_ISREG (st.st_mode))
    {
      g_set_error (&error, AM_ERROR, AM_ERROR_INVALID_INPUT, _("%s is not a regular file"), file);
      return report (error);
    }
  if (st.st_size > PUBLISH_FILE_MAX)
    {
      g_set_error (&error, AM_ERROR, AM_ERROR_INVALID_INPUT, _("%s is larger than 1 MiB"), file);
      return report (error);
    }
  if (!g_file_get_contents (file, &text, &len, &error))
    return report (error);
  title = am_document_title_for_file (text, file, &error);
  if (title == NULL)
    return report (error);
  return cmd_publish_document (g, cfg, title, site, path, confirm);
}

static gint
cmd_open (const CliGlobal *g, GVariant *cfg, const gchar *uri, gboolean print_only)
{
  gchar *web_client;
  gchar *url = NULL;
  GError *error = NULL;
  Endpoints e = { 0 };
  AmAtprotoClient *client;

  /* A standard.site document opens at its canonical address; any failure falls back to
   * the record viewer. */
  make_endpoints (g, cfg, &e);
  client = make_client (&e);
  endpoints_clear (&e);
  url = am_atproto_standard_site_url (client, uri);
  am_atproto_client_free (client);
  links_urls (cfg, &web_client);
  if (url == NULL)
    url = am_links_web_url (uri, web_client, &error);
  g_free (web_client);
  if (url == NULL)
    {
      g_printerr ("atmosphere-desktop: %s\n", error->message);
      g_error_free (error);
      return EX_USAGE;
    }
  if (print_only)
    g_print ("%s\n", url);
  else if (!am_links_open_url (url, &error))
    {
      g_printerr ("atmosphere-desktop: %s\n", error->message);
      g_error_free (error);
      g_free (url);
      return EX_UNAVAILABLE;
    }
  g_free (url);
  return 0;
}

static gboolean
notification_type_ok (const gchar *kind)
{
  gint i;

  for (i = 0; NOTIFICATION_TYPES[i] != NULL; i++)
    if (g_strcmp0 (kind, NOTIFICATION_TYPES[i]) == 0)
      return TRUE;
  return FALSE;
}

static gchar *
types_list (void)
{
  GString *s = g_string_new (NULL);
  gint i;

  for (i = 0; NOTIFICATION_TYPES[i] != NULL; i++)
    g_string_append_printf (s, "%s%s", i ? ", " : "", NOTIFICATION_TYPES[i]);
  return g_string_free (s, FALSE);
}

/* The items a poll shows, copied so they can be printed after it (as Python's shown list). */
typedef struct
{
  GPtrArray *items;
} Collect;

static void
item_free (gpointer p)
{
  AmNotifyItem *item = p;

  am_notify_item_clear (item);
  g_free (item);
}

static gboolean
collect_item (const AmNotifyItem *item, gpointer user_data, GError **error)
{
  Collect *c = user_data;
  AmNotifyItem *copy = g_new0 (AmNotifyItem, 1);

  (void) error;
  copy->summary = g_strdup (item->summary);
  copy->body = g_strdup (item->body);
  copy->url = g_strdup (item->url);
  copy->indexed_at = g_strdup (item->indexed_at);
  copy->reason = g_strdup (item->reason);
  copy->icon_url = g_strdup (item->icon_url);
  g_ptr_array_add (c->items, copy);
  return TRUE;
}

/* A keyring problem during the check means "try again later" (AuthPending). */
static void
as_temporary (GError **error)
{
  GError *e = g_error_new (AM_ERROR, AM_ERROR_TEMPORARY, "%s", (*error)->message);

  g_error_free (*error);
  *error = e;
}

/* The credential store the check opens. Production is the Secret Service (am_keyring_new);
 * the tests replace it with an in-memory store (cli-internal.h). */
CheckKeyringOpenFunc cli_check_keyring_open = am_keyring_new;

/* One check: poll now, showing what is new, without holding anything back (the Python cli module's
 * notification_poller with no Do Not Disturb). */
gint
cmd_notifications_check (const CliGlobal *g, GVariant *cfg)
{
  AmKeyring *store;
  AmSession *session;
  AmNotifyCursor *cursor;
  AmNotifyAccounts *accounts;
  AmPlugins *plugins;
  GError *error = NULL;
  gchar *dir = state_dir_default ();
  gchar *did = cfg_string (cfg, "did");
  gchar *web_client;
  GStrv muted;
  Collect shown = { g_ptr_array_new_with_free_func (item_free) };
  gint n = -1;
  gint code = 0;
  guint i;

  if (did == NULL)
    {
      g_set_error (&error, AM_ERROR, AM_ERROR_AUTH, _("no account linked; run 'atmosphere-desktop set <did>' first"));
      code = report (error);
      goto done;
    }
  store = cli_check_keyring_open (&error);
  if (store == NULL)
    {
      as_temporary (&error);
      code = report (error);
      goto done;
    }
  session = open_session (g, cfg, store, &error);
  if (session == NULL)
    {
      if (is_keyring_error (error))
        as_temporary (&error);
      am_keyring_free (store);
      code = report (error);
      goto done;
    }
  cursor = am_notify_cursor_new (dir, &error);
  if (cursor == NULL)
    {
      am_session_free (session);
      am_keyring_free (store);
      code = report (error);
      goto done;
    }
  links_urls (cfg, &web_client);
  muted = am_notify_muted_reasons (cfg);
  /* A one-shot process: its own lists, fetched by this poll (the sign-in point here). */
  accounts = am_notify_accounts_new ();
  plugins = load_plugins (cfg);
  am_notify_cursor_set_plugins (cursor, plugins);
  n = am_notify_poll (session, cursor, web_client, collect_item, &shown, (const gchar *const *) muted,
                      accounts, FALSE, FALSE, did, &error);
  am_notify_cursor_set_plugins (cursor, NULL);
  am_plugins_free (plugins);
  am_notify_accounts_free (accounts);
  g_strfreev (muted);
  g_free (web_client);
  am_notify_cursor_free (cursor);
  am_session_free (session);
  am_keyring_free (store);
  if (n < 0)
    {
      code = report (error);
      goto done;
    }

  for (i = 0; i < shown.items->len; i++)
    {
      AmNotifyItem *item = g_ptr_array_index (shown.items, i);
      gboolean has_body = item->body != NULL && *item->body != '\0';

      g_print ("%s%s%s", item->summary, has_body ? ": " : "", has_body ? item->body : "");
      if (item->url != NULL)
        g_print ("\n  %s", item->url);
      g_print ("\n");
    }
  if (n == 0)
    g_print (_("No new notifications.\n"));

done:
  g_ptr_array_unref (shown.items);
  g_free (did);
  g_free (dir);
  return code;
}

/* Quiet hours as HH:MM, for the status report. */
static gchar *
format_clock (gint seconds)
{
  return g_strdup_printf ("%02d:%02d", seconds / 3600, (seconds / 60) % 60);
}

static gint
cmd_notifications_status (GVariant *cfg)
{
  GVariant *types = g_variant_lookup_value (cfg, "notification_types", G_VARIANT_TYPE_VARDICT);
  gboolean on = FALSE;
  gint start = 0;
  gint end = 0;
  gboolean quiet;
  gchar *drop;
  guint i;
  GVariant *on_v = g_variant_lookup_value (cfg, "notifications", G_VARIANT_TYPE_BOOLEAN);
  GVariant *held = g_variant_lookup_value (cfg, "held_notifications", G_VARIANT_TYPE_STRING);

  if (on_v != NULL)
    {
      on = g_variant_get_boolean (on_v);
      g_variant_unref (on_v);
    }
  g_print (_("notifications: %s\n"), on ? _("on") : _("off"));
  for (i = 0; NOTIFICATION_TYPES[i] != NULL; i++)
    {
      gboolean enabled = TRUE;
      GVariant *value = types != NULL ? g_variant_lookup_value (types, NOTIFICATION_TYPES[i], G_VARIANT_TYPE_BOOLEAN) : NULL;

      if (value != NULL)
        {
          enabled = g_variant_get_boolean (value);
          g_variant_unref (value);
        }
      g_print (_("  %s: %s\n"), NOTIFICATION_TYPES[i], enabled ? _("on") : _("off"));
    }
  quiet = am_notify_quiet_hours (cfg, &start, &end);
  if (quiet)
    {
      gchar *a = format_clock (start);
      gchar *b = format_clock (end);

      g_print (_("quiet hours: %s\xe2\x80\x93%s (local time)\n"), a, b);
      g_free (a);
      g_free (b);
    }
  else
    g_print (_("quiet hours: off\n"));
  drop = held != NULL ? g_strdup (g_variant_get_string (held, NULL)) : NULL;
  g_print (_("held during quiet hours and Do Not Disturb: %s\n"),
           drop != NULL && g_strcmp0 (drop, "drop") == 0 ? _("dropped") : _("summarised afterwards"));
  g_free (drop);
  if (held != NULL)
    g_variant_unref (held);
  if (types != NULL)
    g_variant_unref (types);
  return 0;
}

/* enable or disable one notification type, saved in the config. */
static gint
cmd_notifications_type (GVariant **cfg, const gchar *action, const gchar *kind)
{
  GVariant *old = g_variant_lookup_value (*cfg, "notification_types", G_VARIANT_TYPE_VARDICT);
  GVariantDict dict;
  GVariant *types;
  GVariant *next;
  GError *error = NULL;

  g_variant_dict_init (&dict, old);
  g_variant_dict_insert_value (&dict, kind, g_variant_new_boolean (g_strcmp0 (action, "enable") == 0));
  types = g_variant_dict_end (&dict);
  next = cfg_with (*cfg, "notification_types", types);
  g_variant_unref (*cfg);
  *cfg = next;
  if (old != NULL)
    g_variant_unref (old);
  if (!am_cli_save_config (*cfg, &error))
    return report (error);
  g_print (g_strcmp0 (action, "enable") == 0 ? _("Notifications for %s enabled.\n") : _("Notifications for %s disabled.\n"), kind);
  return 0;
}

static gint
cmd_notifications (const CliGlobal *g, GVariant **cfg, const gchar *action, const gchar *kind)
{
  if (g_strcmp0 (action, "enable") == 0 || g_strcmp0 (action, "disable") == 0)
    {
      if (kind == NULL || !notification_type_ok (kind))
        {
          gchar *choices = types_list ();

          g_printerr (_("atmosphere-desktop: %s needs a notification type: %s\n"), action, choices);
          g_free (choices);
          return EX_USAGE;
        }
      return cmd_notifications_type (cfg, action, kind);
    }
  if (kind != NULL)
    {
      g_printerr (_("atmosphere-desktop: 'notifications %s' takes no type\n"), action);
      return EX_USAGE;
    }
  if (g_strcmp0 (action, "on") == 0 || g_strcmp0 (action, "off") == 0)
    {
      GError *error = NULL;
      GVariant *next;

      if (g_strcmp0 (action, "on") == 0)
        {
          AmKeyring *store = am_keyring_new (&error);
          AmSession *session;

          if (store == NULL)
            return report (error);
          session = open_session (g, *cfg, store, &error);
          if (session == NULL)
            {
              gint code = report (error);

              am_keyring_free (store);
              return code;
            }
          am_session_free (session);
          am_keyring_free (store);
        }
      next = cfg_with (*cfg, "notifications", g_variant_new_boolean (g_strcmp0 (action, "on") == 0));
      g_variant_unref (*cfg);
      *cfg = next;
      if (!am_cli_save_config (*cfg, &error))
        return report (error);
      g_print (g_strcmp0 (action, "on") == 0
               ? _("Desktop notifications on. Run 'make enable' (or restart the daemon) to apply.\n")
               : _("Desktop notifications off. The daemon stops polling when it next restarts.\n"));
      return 0;
    }
  if (g_strcmp0 (action, "status") == 0)
    return cmd_notifications_status (*cfg);
  return cmd_notifications_check (g, *cfg);
}

/* ---- drafts ---------------------------------------------------------------- */

/* The first line of a draft's text, for the list. New string. */
static gchar *
draft_preview (const gchar *text)
{
  const gchar *nl = strchr (text, '\n');

  return nl != NULL ? g_strndup (text, (gsize) (nl - text)) : g_strdup (text);
}

/* drafts list | show ID | discard ID | save [--text T]: the local draft store (draft.c). Nothing
 * here leaves the machine. */
static gint
cmd_drafts (const gchar *action, const gchar *id, const gchar *text_arg)
{
  gchar *dir = state_dir_default ();
  GError *error = NULL;
  gint code = 0;

  if (g_strcmp0 (action, "list") == 0)
    {
      GPtrArray *drafts = am_draft_list (dir, &error);
      guint i;

      if (drafts == NULL)
        {
          code = report (error);
          goto out;
        }
      for (i = 0; i < drafts->len; i++)
        {
          const AmDraft *d = g_ptr_array_index (drafts, i);
          gchar *preview = draft_preview (d->text);

          g_print ("%s\t%s\t%s\n", d->id, d->updated, preview);
          g_free (preview);
        }
      g_ptr_array_unref (drafts);
    }
  else if (g_strcmp0 (action, "show") == 0)
    {
      AmDraft *d = am_draft_load (dir, id, &error);
      guint i;

      if (d == NULL)
        {
          code = report (error);
          goto out;
        }
      g_print (_("id: %s\ncreated: %s\nupdated: %s\n"), d->id, d->created, d->updated);
      for (i = 0; i < d->images->len; i++)
        {
          const AmDraftImage *img = g_ptr_array_index (d->images, i);

          g_print (_("image: %s\n"), img->path);
          if (img->alt != NULL && *img->alt != '\0')
            g_print (_("alt: %s\n"), img->alt);
        }
      g_print ("\n%s\n", d->text);
      am_draft_free (d);
    }
  else if (g_strcmp0 (action, "discard") == 0)
    {
      if (!am_draft_discard (dir, id, &error))
        code = report (error);
      else
        g_print (_("Discarded draft %s.\n"), id);
    }
  else
    {
      /* save: the text from --text, or all of standard input (as post - does). */
      gchar *text = text_arg != NULL ? g_strdup (text_arg) : post_text ("-", &error);
      AmDraft *d;

      if (text == NULL)
        {
          code = report (error);
          goto out;
        }
      d = am_draft_new ();
      d->text = text;
      if (!am_draft_save (dir, d, &error))
        code = report (error);
      else
        g_print (_("Saved draft %s.\n"), d->id);
      am_draft_free (d);
    }

out:
  g_free (dir);
  return code;
}

/* ---- the offline queue ---------------------------------------------------- */

/* The session and client a flush sends through. */
typedef struct
{
  AmSession *session;
  AmAtprotoClient *client;
} QueueSender;

/* am_queue_flush's send: the item's text, under its idempotency key as the record key. */
static gboolean
queue_send (const AmQueueItem *item, gchar **uri, gpointer user_data, GError **error)
{
  QueueSender *s = user_data;

  *uri = am_post_publish_keyed (s->session, s->client, item->text, NULL, item->key, error);
  return *uri != NULL;
}

/* The composer's flush button: am_queue_flush through the window's session, as queue flush does. */
static gboolean
compose_flush (gpointer data, AmQueueFlushResult *result, GError **error)
{
  ComposeCtx *ctx = data;
  QueueSender sender = { ctx->session, ctx->client };
  gchar *dir = state_dir_default ();
  gboolean ok = am_queue_flush (dir, queue_send, &sender, g_get_real_time () / G_USEC_PER_SEC, result, error);

  g_free (dir);
  return ok;
}

/* queue flush: send every queued post now, oldest first, through the account's session. This is
 * the only path that sends a queued post. Nothing is sent when the queue has nothing waiting, so
 * the keyring is not touched. */
static gint
cmd_queue_flush (const CliGlobal *g, GVariant *cfg, const gchar *dir)
{
  AmQueueFlushResult result;
  QueueSender sender = { NULL, NULL };
  AmKeyring *store = NULL;
  Endpoints e = { 0 };
  GError *error = NULL;
  gchar *did = NULL;
  gint64 now;
  guint waiting = 0;
  gint code = 0;

  if (!am_queue_count_waiting (dir, &waiting, &error))
    return report (error);
  if (waiting == 0)
    {
      g_print (_("Nothing is waiting in the queue.\n"));
      return 0;
    }

  /* Checked before the keyring is touched, as post does. */
  if (!linked_did (cfg, &did))
    {
      g_free (did);
      return EX_NOPERM;
    }
  g_free (did);
  store = am_keyring_new (&error);
  if (store == NULL)
    return report (error);
  sender.session = open_session (g, cfg, store, &error);
  if (sender.session == NULL)
    {
      code = report (error);
      goto out;
    }
  make_endpoints (g, cfg, &e);
  sender.client = make_client (&e);

  now = g_get_real_time () / G_USEC_PER_SEC;
  if (!am_queue_flush (dir, queue_send, &sender, now, &result, &error))
    {
      code = report (error);
      goto out;
    }
  g_print (_("Sent %u, kept %u for a later retry, refused %u.\n"), result.sent, result.retried, result.rejected);
  if (result.stopped_auth)
    {
      g_printerr (_("atmosphere-desktop: stopped at an authentication failure; the rest stay queued. "
                    "Sign in again, then run 'atmosphere-desktop queue flush'.\n"));
      code = EX_NOPERM;
    }

out:
  am_atproto_client_free (sender.client);
  endpoints_clear (&e);
  if (sender.session != NULL)
    am_session_free (sender.session);
  if (store != NULL)
    am_keyring_free (store);
  return code;
}

/* queue list | flush | discard ID: the offline queue (queue.c). Only flush sends anything. */
static gint
cmd_queue (const CliGlobal *g, GVariant *cfg, const gchar *action, const gchar *id)
{
  gchar *dir = state_dir_default ();
  GError *error = NULL;
  gint code = 0;

  if (g_strcmp0 (action, "list") == 0)
    {
      GPtrArray *items = am_queue_list (dir, &error);
      guint i;

      if (items == NULL)
        {
          code = report (error);
          goto out;
        }
      for (i = 0; i < items->len; i++)
        {
          const AmQueueItem *q = g_ptr_array_index (items, i);
          gchar *preview = draft_preview (q->text);

          g_print ("%s\t%s\t%u\t%" G_GINT64_FORMAT "\t%s\n", q->id, q->status, q->attempts, q->next_attempt, preview);
          if (q->last_error != NULL)
            g_print (_("  last error: %s\n"), q->last_error);
          g_free (preview);
        }
      g_ptr_array_unref (items);
    }
  else if (g_strcmp0 (action, "discard") == 0)
    {
      if (!am_queue_discard (dir, id, &error))
        code = report (error);
      else
        g_print (_("Discarded queued post %s.\n"), id);
    }
  else
    code = cmd_queue_flush (g, cfg, dir);

out:
  g_free (dir);
  return code;
}

/* ---- the daemon ----------------------------------------------------------- */

void
poller_drop_session (Poller *p)
{
  g_clear_pointer (&p->session, am_session_free);
  g_clear_pointer (&p->session_did, g_free);
}

static gboolean
show_item (const AmNotifyItem *item, gpointer user_data, GError **error)
{
  return am_notifier_show (user_data, item, error);
}

/* One poll, on the daemon's worker thread. Returns how many were shown, or -1 with error
 * set; the daemon retries after a temporary error (am_daemon_retry_delay). */
/* The timed refresh of the mute and block lists (daemon.c). With no session there is
 * nothing to refresh: the next poll opens one and fetches. A failure never drops the
 * session. */
static gboolean
daemon_refresh (gpointer user_data, GError **error)
{
  Poller *p = user_data;

  if (p->session == NULL || p->accounts == NULL)
    return TRUE;
  return am_notify_accounts_refresh (p->accounts, p->session, g_get_monotonic_time (), error);
}

gint
daemon_poll (gpointer user_data, GError **error)
{
  Poller *p = user_data;
  GError *load_error = NULL;
  GError *sign_in_error = NULL;
  GVariant *fresh = am_cli_load_config (&load_error);
  GVariant *cfg;
  gchar *did;
  gchar *web_client;
  GStrv muted;
  gboolean hold;
  gboolean drop;
  gint n;
  GError *local = NULL;

  if (fresh != NULL)
    {
      g_variant_unref (p->cfg);
      p->cfg = fresh;
    }
  g_clear_error (&load_error);
  cfg = p->cfg;

  did = cfg_string (cfg, "did");
  if (did == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_AUTH, _("no account linked; run 'atmosphere-desktop set <did>' first"));
      return -1;
    }
  if (p->session != NULL && g_strcmp0 (p->session_did, did) != 0)
    {
      /* Another account: its lists must not filter this one's notifications. */
      poller_drop_session (p);
      am_notify_accounts_reset (p->accounts);
    }
  if (p->session == NULL)
    {
      if (p->store == NULL)
        p->store = am_keyring_new (&local);
      if (p->store != NULL)
        p->session = open_session (&p->g, cfg, p->store, &local);
      if (p->session == NULL)
        {
          /* A locked or missing keyring is retried later (AuthPending). */
          if (local != NULL && is_keyring_error (local))
            as_temporary (&local);
          g_free (did);
          g_propagate_error (error, local);
          return -1;
        }
      p->session_did = g_strdup (did);
      /* Sign-in: the mute and block lists load as the session opens, before the first
       * poll. A failure keeps the last good lists (none, so the poll fails closed and
       * retries). The session is kept either way. */
      if (!am_notify_accounts_refresh (p->accounts, p->session, g_get_monotonic_time (), &sign_in_error))
        {
          gchar *msg = g_strdup_printf ("mute and block lists not loaded: %s", sign_in_error->message);

          am_daemon_log (msg);
          g_free (msg);
          g_clear_error (&sign_in_error);
        }
    }

  links_urls (cfg, &web_client);
  /* Quiet hours or Do Not Disturb hold what is new, and the notifier is always there here. */
  hold = am_notify_in_quiet_hours (cfg, NULL)
    || (p->dnd != NULL ? p->dnd (p->notifier, p->dnd_data) : am_notifier_do_not_disturb (p->notifier));
  {
    GVariant *held = g_variant_lookup_value (cfg, "held_notifications", G_VARIANT_TYPE_STRING);

    drop = held != NULL && g_strcmp0 (g_variant_get_string (held, NULL), "drop") == 0;
    if (held != NULL)
      g_variant_unref (held);
  }
  muted = am_notify_muted_reasons (cfg);
  n = am_notify_poll (p->session, p->cursor, web_client, show_item, p->notifier,
                      (const gchar *const *) muted, p->accounts, hold, drop, did, &local);
  g_strfreev (muted);
  g_free (web_client);
  g_free (did);
  if (n < 0)
    {
      if (g_error_matches (local, AM_ERROR, AM_ERROR_AUTH))
        poller_drop_session (p);
      g_propagate_error (error, local);
      return -1;
    }
  return n;
}

static guint
cfg_poll_seconds (GVariant *cfg)
{
  GVariant *v = g_variant_lookup_value (cfg, "poll_seconds", NULL);
  gint64 seconds = 120;

  if (v != NULL)
    {
      if (g_variant_is_of_type (v, G_VARIANT_TYPE_INT64))
        seconds = g_variant_get_int64 (v);
      else if (g_variant_is_of_type (v, G_VARIANT_TYPE_INT32))
        seconds = g_variant_get_int32 (v);
      g_variant_unref (v);
    }
  /* int(cfg.get("poll_seconds") or 120): zero means the default. */
  if (seconds <= 0)
    seconds = 120;
  return seconds > G_MAXUINT ? G_MAXUINT : (guint) seconds;
}

/* The daemon: the search provider and KRunner, and notifications when they are on
 * (the Python cli module's cmd_daemon). */
static gint
cmd_daemon (const CliGlobal *g, GVariant *cfg)
{
  Poller *p = g_new0 (Poller, 1);
  AmDaemonConfig dc = { 0 };
  Endpoints e = { 0 };
  gchar *search_url;
  gchar *web_client;
  GError *error = NULL;
  AmDaemon *daemon;
  gint code;
  GVariant *on;

  p->g.plc_url = g_strdup (g->plc_url);
  p->g.resolver_url = g_strdup (g->resolver_url);
  p->g.ca_file = g_strdup (g->ca_file);
  p->state_dir = state_dir_default ();
  make_endpoints (g, cfg, &e);
  dc.atproto = make_client (&e);
  search_url = cfg_string (cfg, "search_url");
  if (search_url == NULL)
    search_url = g_strdup (AM_SEARCH_DEFAULT_URL);
  dc.searcher = am_searcher_new (search_url, e.ca_file);
  endpoints_clear (&e);
  g_free (search_url);
  links_urls (cfg, &web_client);
  dc.web_client = web_client;
  dc.poll_seconds = cfg_poll_seconds (cfg);
  /* Loaded for search as well as for notifications, so it is never loaded twice. */
  p->plugins = load_plugins (cfg);
  dc.plugins = p->plugins;

  on = g_variant_lookup_value (cfg, "notifications", G_VARIANT_TYPE_BOOLEAN);
  if (on != NULL && g_variant_get_boolean (on))
    {
      /* Notifications on, but no server or no state: search still works. */
      p->notifier = am_notifier_new (open_url_cb, NULL, AM_NOTIFY_APP_NAME, &error);
      if (p->notifier == NULL)
        {
          g_printerr (_("atmosphere-desktop: notifications are on but unavailable: %s\n"), error->message);
          g_clear_error (&error);
        }
      else
        {
          p->cursor = am_notify_cursor_new (p->state_dir, &error);
          if (p->cursor == NULL)
            {
              g_printerr (_("atmosphere-desktop: notifications are on but unavailable: %s\n"), error->message);
              g_clear_error (&error);
              g_clear_pointer (&p->notifier, am_notifier_free);
            }
          else
            {
              p->accounts = am_notify_accounts_new ();
              am_notify_cursor_set_plugins (p->cursor, p->plugins);
              p->cfg = g_variant_ref (cfg);
              dc.poll = daemon_poll;
              dc.poll_data = p;
              dc.refresh = daemon_refresh;
              dc.refresh_data = p;
              dc.refresh_seconds = AM_NOTIFY_ACCOUNTS_REFRESH_SECONDS;
            }
        }
    }
  if (on != NULL)
    g_variant_unref (on);

  daemon = am_daemon_new (&dc, &error);
  if (daemon == NULL)
    {
      code = report (error);
      am_searcher_free (dc.searcher);
      g_free (web_client);
      goto cleanup;
    }
  code = am_daemon_run (daemon, &error);
  if (error != NULL)
    code = report (error);
  am_daemon_free (daemon);
  g_free (web_client);

cleanup:
  poller_drop_session (p);
  g_clear_pointer (&p->store, am_keyring_free);
  g_clear_pointer (&p->notifier, am_notifier_free);
  if (p->cursor != NULL)
    am_notify_cursor_set_plugins (p->cursor, NULL);
  g_clear_pointer (&p->plugins, am_plugins_free);
  g_clear_pointer (&p->cursor, am_notify_cursor_free);
  g_clear_pointer (&p->accounts, am_notify_accounts_free);
  if (p->cfg != NULL)
    g_variant_unref (p->cfg);
  g_free (p->g.plc_url);
  g_free (p->g.resolver_url);
  g_free (p->g.ca_file);
  g_free (p->state_dir);
  g_free (p);
  return code;
}

/* ---- argument parsing -------------------------------------------------- */

/* plugin list, enable NAME, disable NAME. These only read the plugins directory and edit the
 * "plugins" list in the config: no plugin is run here. Names only; a change applies after the
 * daemon restarts (docs/plugins.md). */
static gint
plugin_list (const gchar *dir, const gchar * const *enabled)
{
  g_autoptr (GPtrArray) infos = am_plugins_inspect (dir);
  guint i;

  if (infos->len == 0)
    g_print (_("No plugins in %s.\n"), dir);
  for (i = 0; i < infos->len; i++)
    {
      const AmPluginInfo *info = infos->pdata[i];
      gchar *protocol = info->protocol >= 0 ? g_strdup_printf ("%d", info->protocol) : g_strdup ("-");

      g_print (_("%s  manifest: %s  protocol: %s  hooks: %s  enabled: %s"),
               info->file, info->name, protocol, info->hooks[0] != '\0' ? info->hooks : "-",
               g_strv_contains (enabled, info->file) ? _("yes") : _("no"));
      if (info->refusal != NULL)
        g_print (_("  refused: %s"), info->refusal);
      g_print ("\n");
      g_free (protocol);
    }
  return 0;
}

static gint
plugin_set (GVariant **cfg, const gchar *dir, const gchar *action, const gchar *name)
{
  g_auto (GStrv) enabled = am_plugins_enabled (*cfg);
  gboolean listed = g_strv_contains ((const gchar * const *) enabled, name);
  gboolean enable = g_strcmp0 (action, "enable") == 0;
  GPtrArray *names = g_ptr_array_new ();
  GVariant *value;
  GVariant *next;
  GError *error = NULL;
  guint i;

  if (!am_plugin_name_valid (name))
    {
      g_printerr (_("atmosphere-desktop plugin %s: error: %s is not a plugin name (a plain file name, no path)\n"),
                  action, name);
      g_ptr_array_unref (names);
      return 2;
    }
  if (enable && !am_plugins_has (dir, name))
    {
      g_printerr (_("atmosphere-desktop plugin enable: error: no plugin named %s in %s\n"), name, dir);
      g_ptr_array_unref (names);
      return 1;
    }
  if (enable == listed)
    {
      g_print (enable ? _("Plugin %s is already enabled.\n") : _("Plugin %s is already disabled.\n"), name);
      g_ptr_array_unref (names);
      return 0;
    }

  for (i = 0; enabled[i] != NULL; i++)
    if (enable || g_strcmp0 (enabled[i], name) != 0)
      g_ptr_array_add (names, enabled[i]);
  if (enable)
    g_ptr_array_add (names, (gpointer) name);
  g_ptr_array_add (names, NULL);
  value = g_variant_new_strv ((const gchar * const *) names->pdata, -1);
  g_ptr_array_unref (names);

  next = cfg_with (*cfg, "plugins", value);
  g_variant_unref (*cfg);
  *cfg = next;
  if (!am_cli_save_config (*cfg, &error))
    return report (error);
  g_print (enable
           ? _("Plugin %s enabled. Restart the daemon for this to take effect: "
               "systemctl --user restart atmosphere-desktop-daemon.service\n")
           : _("Plugin %s disabled. Restart the daemon for this to take effect: "
               "systemctl --user restart atmosphere-desktop-daemon.service\n"),
           name);
  return 0;
}

static gint
cmd_plugin (GVariant **cfg, const gchar *action, const gchar *name)
{
  g_autofree gchar *dir = am_plugins_default_dir ();

  if (g_strcmp0 (action, "list") == 0)
    {
      g_auto (GStrv) enabled = am_plugins_enabled (*cfg);

      return plugin_list (dir, (const gchar * const *) enabled);
    }
  return plugin_set (cfg, dir, action, name);
}

static void
print_usage (FILE *out)
{
  fprintf (out, _("usage: atmosphere-desktop [--plc-url PLC_URL] [--resolver-url RESOLVER_URL] "
                  "[--ca-file CA_FILE] COMMAND ...\n"
                  "commands: set, sync, status, unlink, login, logout, post, compose, open, drafts, queue, notifications, plugin, daemon\n"));
}

/* Parse a subcommand's own options, leaving its positional arguments in argv. params is the
 * usage text for them (NULL: none). Errors are argparse-style: printed, with exit 2 (returned
 * FALSE). */
static gboolean
parse_sub (const gchar *name, GOptionEntry *entries, const gchar *params, gint *argc, gchar ***argv)
{
  GOptionContext *ctx = g_option_context_new (params);
  GError *error = NULL;
  gboolean ok;

  g_option_context_add_main_entries (ctx, entries, NULL);
  ok = g_option_context_parse (ctx, argc, argv, &error);
  if (!ok)
    {
      g_printerr (_("atmosphere-desktop %s: error: %s\n"), name, error->message);
      g_error_free (error);
    }
  g_option_context_free (ctx);
  return ok;
}

static gint
usage_error (const gchar *message)
{
  print_usage (stderr);
  g_printerr (_("atmosphere-desktop: error: %s\n"), message);
  return 2;
}

/* Run one subcommand that is in C. Positional arguments are argv[1..] after its own
 * options were taken out. */
static gint
run_command (const CliGlobal *g, GVariant **cfg, const gchar *cmd, gint argc, gchar **argv)
{
  gboolean app_password = FALSE;
  gboolean password_stdin = FALSE;
  gboolean print_only = FALSE;
  GOptionEntry none[] = { G_OPTION_ENTRY_NULL };
  GOptionEntry login_entries[] = {
    { "app-password", 0, 0, G_OPTION_ARG_NONE, &app_password, "sign in with an app password instead of OAuth", NULL },
    { "password-stdin", 0, 0, G_OPTION_ARG_NONE, &password_stdin,
      "read an app password from standard input (implies --app-password)", NULL },
    G_OPTION_ENTRY_NULL
  };
  GOptionEntry open_entries[] = {
    { "print", 0, 0, G_OPTION_ARG_NONE, &print_only, "print the web address instead of opening it", NULL },
    G_OPTION_ENTRY_NULL
  };
  gchar *compose_text = NULL;
  GOptionEntry compose_entries[] = {
    { "text", 0, 0, G_OPTION_ARG_STRING, &compose_text, "starting text", "TEXT" },
    G_OPTION_ENTRY_NULL
  };
  gchar *draft_text = NULL;
  GOptionEntry draft_entries[] = {
    { "text", 0, 0, G_OPTION_ARG_STRING, &draft_text, "the draft's text, for save (default: standard input)", "TEXT" },
    G_OPTION_ENTRY_NULL
  };
  gchar *doc_title = NULL;
  gchar *doc_site = NULL;
  gchar *doc_path = NULL;
  gboolean doc_confirm = FALSE;
  GOptionEntry publish_entries[] = {
    { "title", 0, 0, G_OPTION_ARG_STRING, &doc_title, "the document title", "TEXT" },
    { "site", 0, 0, G_OPTION_ARG_STRING, &doc_site, "the publication (at://) or site (https://) address", "URI" },
    { "path", 0, 0, G_OPTION_ARG_STRING, &doc_path, "the path under the site, e.g. hello", "PATH" },
    { "confirm", 0, 0, G_OPTION_ARG_NONE, &doc_confirm, "write the record; without it, only the metadata is shown", NULL },
    G_OPTION_ENTRY_NULL
  };
  gchar **post_images = NULL;
  gchar **post_alts = NULL;
  gchar **post_langs = NULL;
  GOptionEntry post_entries[] = {
    { "image", 'i', 0, G_OPTION_ARG_FILENAME_ARRAY, &post_images, "attach an image (up to 4)", "FILE" },
    { "alt", 'a', 0, G_OPTION_ARG_STRING_ARRAY, &post_alts, "alt text for each --image, in order", "TEXT" },
    { "lang", 0, 0, G_OPTION_ARG_STRING_ARRAY, &post_langs, "language tag, e.g. en-GB (default: from the locale)",
      "TAG" },
    G_OPTION_ENTRY_NULL
  };
  gboolean dry_run = FALSE;
  gboolean force = FALSE;
  GOptionEntry sync_entries[] = {
    { "dry-run", 'n', 0, G_OPTION_ARG_NONE, &dry_run, "show what would change", NULL },
    { "force", 'f', 0, G_OPTION_ARG_NONE, &force, "rewrite even if nothing changed", NULL },
    G_OPTION_ENTRY_NULL
  };
  gint n = argc;
  gchar **av = argv;
  gint npos;
  gchar *message;

  if (g_strcmp0 (cmd, "login") == 0)
    {
      if (!parse_sub (cmd, login_entries, NULL, &n, &av))
        return 2;
    }
  else if (g_strcmp0 (cmd, "open") == 0)
    {
      if (!parse_sub (cmd, open_entries, NULL, &n, &av))
        return 2;
    }
  else if (g_strcmp0 (cmd, "compose") == 0)
    {
      if (!parse_sub (cmd, compose_entries, "[FILES...]", &n, &av))
        return 2;
    }
  else if (g_strcmp0 (cmd, "sync") == 0)
    {
      if (!parse_sub (cmd, sync_entries, NULL, &n, &av))
        return 2;
    }
  else if (g_strcmp0 (cmd, "post") == 0)
    {
      if (!parse_sub (cmd, post_entries, "[TEXT]", &n, &av))
        return 2;
    }
  else if (g_strcmp0 (cmd, "publish-document") == 0)
    {
      if (!parse_sub (cmd, publish_entries, "", &n, &av))
        return 2;
    }
  else if (g_strcmp0 (cmd, "publish-file") == 0)
    {
      if (!parse_sub (cmd, publish_entries, "FILE", &n, &av))
        return 2;
    }
  else if (g_strcmp0 (cmd, "drafts") == 0)
    {
      if (!parse_sub (cmd, draft_entries, "list|show|discard|save ...", &n, &av))
        return 2;
    }
  else if (g_strcmp0 (cmd, "queue") == 0)
    {
      if (!parse_sub (cmd, none, "list|flush|discard ...", &n, &av))
        return 2;
    }
  else if (!parse_sub (cmd, none, NULL, &n, &av))
    return 2;

  npos = n - 1;
  if (g_strcmp0 (cmd, "queue") == 0)
    {
      gint rc;

      if (npos < 1)
        rc = usage_error (_("the following arguments are required: action"));
      else if (g_strcmp0 (av[1], "list") == 0 || g_strcmp0 (av[1], "flush") == 0)
        rc = npos != 1 ? usage_error (_("unrecognized arguments")) : cmd_queue (g, *cfg, av[1], NULL);
      else if (g_strcmp0 (av[1], "discard") == 0)
        rc = npos < 2 ? usage_error (_("the following arguments are required: id"))
             : npos > 2 ? usage_error (_("unrecognized arguments"))
             : cmd_queue (g, *cfg, av[1], av[2]);
      else
        rc = usage_error (_("argument action: invalid choice (choose from list, flush, discard)"));
      return rc;
    }
  if (g_strcmp0 (cmd, "drafts") == 0)
    {
      static const gchar *const actions[] = { "list", "show", "discard", "save", NULL };
      gboolean valid = FALSE;
      gint want;
      gint i;
      gint rc;

      for (i = 0; actions[i] != NULL; i++)
        valid = valid || (npos >= 1 && g_strcmp0 (av[1], actions[i]) == 0);
      if (npos < 1)
        rc = usage_error (_("the following arguments are required: action"));
      else if (!valid)
        rc = usage_error (_("argument action: invalid choice (choose from list, show, discard, save)"));
      else
        {
          want = g_strcmp0 (av[1], "show") == 0 || g_strcmp0 (av[1], "discard") == 0 ? 2 : 1;
          if (npos < want)
            rc = usage_error (_("the following arguments are required: id"));
          else if (npos > want)
            rc = usage_error (_("unrecognized arguments"));
          else if (draft_text != NULL && g_strcmp0 (av[1], "save") != 0)
            rc = usage_error (_("--text is only for drafts save"));
          else
            rc = cmd_drafts (av[1], npos == 2 ? av[2] : NULL, draft_text);
        }
      g_free (draft_text);
      return rc;
    }
  if (g_strcmp0 (cmd, "publish-document") == 0)
    {
      if (npos != 0)
        return usage_error (_("unrecognized arguments"));
      return cmd_publish_document (g, *cfg, doc_title, doc_site, doc_path, doc_confirm);
    }
  if (g_strcmp0 (cmd, "publish-file") == 0)
    {
      if (npos != 1)
        return usage_error (npos < 1 ? _("the following arguments are required: file") : _("unrecognized arguments"));
      if (doc_title != NULL)
        return usage_error (_("--title is not used by publish-file: the title comes from the file"));
      return cmd_publish_file (g, *cfg, av[1], doc_site, doc_path, doc_confirm);
    }
  if (g_strcmp0 (cmd, "post") == 0)
    {
      gint rc;

      if (npos > 1)
        {
          g_strfreev (post_images);
          g_strfreev (post_alts);
          g_strfreev (post_langs);
          return usage_error (_("unrecognized arguments"));
        }
      rc = cmd_post (g, *cfg, npos == 1 ? av[1] : NULL, post_images, post_alts, post_langs);
      g_strfreev (post_images);
      g_strfreev (post_alts);
      g_strfreev (post_langs);
      return rc;
    }
  if (g_strcmp0 (cmd, "set") == 0)
    {
      if (npos != 1)
        return usage_error (npos < 1 ? _("the following arguments are required: did") : _("unrecognized arguments"));
      return cmd_set (g, cfg, av[1]);
    }
  if (g_strcmp0 (cmd, "open") == 0)
    {
      if (npos != 1)
        return usage_error (npos < 1 ? _("the following arguments are required: uri") : _("unrecognized arguments"));
      return cmd_open (g, *cfg, av[1], print_only);
    }
  if (g_strcmp0 (cmd, "compose") == 0)
    {
      gint rc = cmd_compose (g, *cfg, compose_text, (const gchar * const *) &av[1]);

      g_free (compose_text);
      return rc;
    }
  if (g_strcmp0 (cmd, "notifications") == 0)
    {
      static const gchar *const actions[] = { "on", "off", "check", "status", "enable", "disable", NULL };
      gboolean valid = FALSE;
      gint i;

      if (npos < 1 || npos > 2)
        return usage_error (npos < 1 ? _("the following arguments are required: action") : _("unrecognized arguments"));
      for (i = 0; actions[i] != NULL; i++)
        valid = valid || g_strcmp0 (av[1], actions[i]) == 0;
      if (!valid)
        return usage_error (_("argument action: invalid choice (choose from on, off, check, status, enable, disable)"));
      return cmd_notifications (g, cfg, av[1], npos == 2 ? av[2] : NULL);
    }
  if (g_strcmp0 (cmd, "plugin") == 0)
    {
      gboolean list = npos >= 1 && g_strcmp0 (av[1], "list") == 0;

      if (npos < 1)
        return usage_error (_("the following arguments are required: action"));
      if (!list && g_strcmp0 (av[1], "enable") != 0 && g_strcmp0 (av[1], "disable") != 0)
        return usage_error (_("argument action: invalid choice (choose from list, enable, disable)"));
      if (list && npos != 1)
        return usage_error (_("unrecognized arguments"));
      if (!list && npos != 2)
        return usage_error (_("the following arguments are required: name"));
      return cmd_plugin (cfg, av[1], list ? NULL : av[2]);
    }
  if (npos != 0)
    return usage_error (_("unrecognized arguments"));
  if (g_strcmp0 (cmd, "sync") == 0)
    return cmd_sync (g, *cfg, dry_run, force);
  if (g_strcmp0 (cmd, "status") == 0)
    return cmd_status (*cfg);
  if (g_strcmp0 (cmd, "daemon") == 0)
    return cmd_daemon (g, *cfg);
  if (g_strcmp0 (cmd, "unlink") == 0)
    return cmd_unlink (cfg);
  if (g_strcmp0 (cmd, "login") == 0)
    return cmd_login (g, *cfg, app_password, password_stdin);
  if (g_strcmp0 (cmd, "logout") == 0)
    return cmd_logout (g, *cfg);
  message = g_strdup_printf ("invalid choice: '%s'", cmd);
  print_usage (stderr);
  g_printerr (_("atmosphere-desktop: error: %s\n"), message);
  g_free (message);
  return 2;
}

gint
am_cli_main (gint argc, gchar **argv)
{
  CliGlobal g = { NULL, NULL, NULL };
  gboolean version = FALSE;
  gboolean help = FALSE;
  GOptionContext *ctx;
  GOptionEntry entries[] = {
    { "plc-url", 0, 0, G_OPTION_ARG_STRING, &g.plc_url, "PLC directory (default https://plc.directory)", "URL" },
    { "resolver-url", 0, 0, G_OPTION_ARG_STRING, &g.resolver_url,
      "fallback handle resolver for DNS-only handles (\"\" to disable)", "URL" },
    { "ca-file", 0, 0, G_OPTION_ARG_STRING, &g.ca_file, "extra CA bundle to trust, e.g. for a test network", "FILE" },
    { "help", 'h', 0, G_OPTION_ARG_NONE, &help, "show this help and exit", NULL },
    { "version", 0, 0, G_OPTION_ARG_NONE, &version, "show the version and exit", NULL },
    G_OPTION_ENTRY_NULL
  };
  GError *error = NULL;
  GVariant *cfg;
  gint code;

  /* Global options come before the command, as in argparse: strict POSIX stops at it. */
  ctx = g_option_context_new ("COMMAND [ARGS]");
  g_option_context_set_strict_posix (ctx, TRUE);
  g_option_context_set_help_enabled (ctx, FALSE);
  g_option_context_add_main_entries (ctx, entries, NULL);
  if (!g_option_context_parse (ctx, &argc, &argv, &error))
    {
      g_option_context_free (ctx);
      code = usage_error (error->message);
      g_error_free (error);
      goto out;
    }
  g_option_context_free (ctx);

  if (help)
    {
      print_usage (stdout);
      g_print (_("\n AT Protocol (Bluesky) on the Linux desktop: account sync, notifications, posting,\n"
                 " at:// links and account search.\n"));
      code = 0;
      goto out;
    }
  if (version)
    {
      g_print ("atmosphere-desktop %s\n", AM_VERSION);
      code = 0;
      goto out;
    }
  if (argc < 2)
    {
      code = usage_error (_("the following arguments are required: command"));
      goto out;
    }

  cfg = am_cli_load_config (&error);
  if (cfg == NULL)
    {
      g_printerr ("atmosphere-desktop: %s\n", error->message);
      g_error_free (error);
      code = 1;
      goto out;
    }
  code = run_command (&g, &cfg, argv[1], argc - 1, argv + 1);
  g_variant_unref (cfg);

out:
  g_free (g.plc_url);
  g_free (g.resolver_url);
  g_free (g.ca_file);
  return code;
}
