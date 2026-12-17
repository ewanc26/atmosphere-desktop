/* Plugins (docs/plugins.md). A plugin is an executable in the plugins directory,
 * with a manifest beside it, enabled by name in the config. It is never loaded into
 * the daemon's process: it runs as a child with an empty environment and speaks one
 * JSON line per event on its stdin and stdout (protocol 1). A plugin can only drop a
 * notification; it never sees a credential, a token, a DID or the session. A plugin
 * that times out, crashes or replies badly is disabled for the session, and the
 * notification it was asked about is kept. */
#pragma once

#include <glib.h>

G_BEGIN_DECLS

#define AM_PLUGIN_PROTOCOL 1
#define AM_PLUGIN_TIMEOUT_MS 2000       /* per event, unless the caller says otherwise */
#define AM_PLUGIN_REPLY_MAX 4096        /* bytes in one reply line */
#define AM_PLUGIN_MANIFEST_MAX 4096     /* bytes in one manifest */
#define AM_PLUGIN_HOOK_NOTIFICATION "notification"

typedef struct _AmPlugins AmPlugins;

/* One notification to decide: the reason (kind), the author's handle and the record
 * text. NULL where the notification has none (a like has no text). */
typedef struct {
  const gchar *kind;
  const gchar *author;
  const gchar *text;
} AmPluginNotification;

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

/* How many plugins are loaded and not disabled. */
guint am_plugins_active (const AmPlugins *plugins);

/* TRUE if name is loaded and not disabled for this session. */
gboolean am_plugins_is_active (const AmPlugins *plugins, const gchar *name);

/* Ask each active plugin that listens to the notification hook whether to keep the
 * notification. FALSE only when a plugin answers "drop". A plugin that fails is disabled
 * and its answer is ignored, so the notification is kept. NULL plugins keep everything. */
gboolean am_plugins_notification_keep (AmPlugins *plugins, const AmPluginNotification *notification);

G_END_DECLS
