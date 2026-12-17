/* Plugins (docs/plugins.md). A plugin is an executable in the plugins directory,
 * with a manifest beside it, enabled by name in the config. It is never loaded into
 * the daemon's process: it runs as a child with an empty environment and speaks one
 * JSON line per event on its stdin and stdout (protocol 1). Three hooks: a plugin may
 * drop a notification, add search result rows for an @ query, or be told of a post
 * after it is published (read-only). A plugin never sees a credential, a token or the
 * session. A plugin that times out, crashes or replies badly is disabled for the
 * session; the notification or post it was asked about is unaffected. */
#pragma once

#include <glib.h>

G_BEGIN_DECLS

#define AM_PLUGIN_PROTOCOL 1
#define AM_PLUGIN_TIMEOUT_MS 2000       /* per event, unless the caller says otherwise */
#define AM_PLUGIN_REPLY_MAX 4096        /* bytes in one reply line */
#define AM_PLUGIN_MANIFEST_MAX 4096     /* bytes in one manifest */
#define AM_PLUGIN_HOOK_NOTIFICATION "notification"
#define AM_PLUGIN_HOOK_SEARCH "search"
#define AM_PLUGIN_HOOK_POST "post"

typedef struct _AmPlugins AmPlugins;

/* One notification to decide: the reason (kind), the author's handle and the record
 * text. NULL where the notification has none (a like has no text). */
typedef struct {
  const gchar *kind;
  const gchar *author;
  const gchar *text;
} AmPluginNotification;

/* One post that was published: its kind ("post", or "reply" when a reply is posted), its
 * text and its at:// URI. Only these are sent. */
typedef struct {
  const gchar *kind;
  const gchar *text;
  const gchar *uri;
} AmPluginPost;

/* One result row a search plugin adds: a title, a subtitle ("" if none) and a valid at:// URI. */
typedef struct {
  gchar *title;
  gchar *subtitle;
  gchar *uri;
} AmPluginRow;

void am_plugin_row_free (gpointer row);

/* The plugins directory: XDG_DATA_HOME/atmosphere-desktop/plugins. New string. */
gchar *am_plugins_default_dir (void);

/* The names listed under "plugins" in the config (an array of strings), NULL-terminated;
 * free with g_strfreev. Only these are ever loaded. */
GStrv am_plugins_enabled (GVariant *config);

/* Load the enabled plugins from dir. Each name needs an executable dir/NAME and a
 * manifest dir/NAME.json that names the plugin, has "protocol": 1 and lists its hooks
 * (unknown hooks are ignored). A plugin is refused, with a logged message, if the name
 * is not a plain file name, the file is missing, a symlink leaves dir, the file is not
 * executable or is group- or world-writable, or the manifest is bad. Never fails: a
 * refused plugin is simply not loaded. */
AmPlugins *am_plugins_load (const gchar *dir, const gchar * const *enabled, guint timeout_ms);
void am_plugins_free (AmPlugins *plugins);

/* A plugin name is a plain file name (letters, digits, '-', '_' and '.', not starting with
 * '.', and no ".." anywhere): no path, so no '/' and no '..'. */
gboolean am_plugin_name_valid (const gchar *name);

/* TRUE if dir holds both NAME and NAME.json (a name that is not valid is never found). This
 * only looks: it does not run the plugin or read its manifest. */
gboolean am_plugins_has (const gchar *dir, const gchar *name);

/* One plugin in the plugins directory, read without running it (am_plugins_inspect). */
typedef struct {
  gchar *file;      /* the file name, NAME: what enable and disable take */
  gchar *name;      /* the manifest's "name", or the file name when it cannot be read */
  gint protocol;    /* the manifest's "protocol", or -1 when missing or not an integer */
  gchar *hooks;     /* the known hooks it lists, comma-separated; "" for none */
  gchar *refusal;   /* why the loader would refuse it, or NULL when it would load */
} AmPluginInfo;

void am_plugin_info_free (gpointer info);

/* Every NAME.json in dir, sorted by name, with what the loader would make of it. Nothing
 * is executed: the executable is only checked for its permissions and links. New array
 * (free with g_ptr_array_unref); empty if dir cannot be read. */
GPtrArray *am_plugins_inspect (const gchar *dir);

/* How many plugins are loaded and not disabled. */
guint am_plugins_active (AmPlugins *plugins);

/* TRUE if name is loaded and not disabled for this session. */
gboolean am_plugins_is_active (AmPlugins *plugins, const gchar *name);

/* Ask each active plugin that listens to the search hook for rows to add to a search. terms
 * is what the user typed. Only the text marked with @ is sent (am_search_query_from): with no
 * @ no plugin is run. Rows are kept in config order, at most AM_SEARCH_LIMIT in all, with a
 * row whose URI is invalid (wf_syntax_aturi_parse) dropped. Returns a new array of AmPluginRow
 * (free with g_ptr_array_unref); empty for NULL plugins. A failing plugin is disabled. */
GPtrArray *am_plugins_search (AmPlugins *plugins, const gchar *terms);

/* Tell each active plugin that listens to the post hook about a post that was published. The
 * post is already published and cannot be changed or cancelled: the reply only sets a status
 * ("ok" or "error"), which is logged. A failing plugin is disabled. */
void am_plugins_post (AmPlugins *plugins, const AmPluginPost *post);

/* Ask each active plugin that listens to the notification hook whether to keep the
 * notification. FALSE only when a plugin answers "drop". A plugin that fails is disabled
 * and its answer is ignored, so the notification is kept. NULL plugins keep everything. */
gboolean am_plugins_notification_keep (AmPlugins *plugins, const AmPluginNotification *notification);

G_END_DECLS
