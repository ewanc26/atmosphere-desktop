#include "daemon.h"

#include <string.h>
#include <gio/gio.h>

#include "atproto.h"
#include "links.h"
#include "plugin.h"
#include "search.h"

/* The searcher is not thread-safe, so searches run one at a time on a single worker,
 * and the daemon keeps its own actor cache on the main thread (Python's Daemon used
 * the searcher's cache directly, under the GIL). Plugin rows (plugin.h) are kept the
 * same way, by their at:// URI, in plugin_rows. */

typedef enum
{
  SEARCH_GNOME_IDS,
  SEARCH_KRUNNER_MATCH
} SearchKind;

/* What a query is searched for: accounts (@), a hashtag's posts (#) or starter packs (%). Only
 * accounts are kept as actors and only accounts go to the plugins. */
typedef enum
{
  SCOPE_ACTORS,
  SCOPE_HASHTAG,
  SCOPE_STARTER_PACKS
} SearchScope;

typedef struct
{
  AmDaemon *daemon;
  GDBusMethodInvocation *invocation;  /* owned */
  SearchKind kind;
  gchar *text;                        /* owned: the query, already gated by its prefix */
  gchar *terms;                       /* owned: the terms as typed, gated by the plugins */
  SearchScope scope;
  GPtrArray *actors;                  /* the worker's result */
  GPtrArray *rows;                    /* the plugins' rows (AmPluginRow *) */
  GError *error;                      /* the worker's failure */
} SearchJob;

typedef struct
{
  AmDaemon *daemon;
  gint shown;                         /* the poll's count, or -1 with error */
  gboolean refresh;                   /* a timed refresh, not a poll */
  GError *error;
} PollJob;

struct _AmDaemon
{
  AmSearcher *searcher;
  gchar *web_client;
  AmAtprotoClient *atproto;
  guint poll_seconds;
  guint backoff;
  AmDaemonPollFunc poll;
  gpointer poll_data;
  AmDaemonRefreshFunc refresh;
  gpointer refresh_data;
  guint refresh_seconds;
  AmDaemonOpenFunc open;
  gpointer open_data;
  guint idle_exit_seconds;

  AmPlugins *plugins;                 /* borrowed: the search hook; NULL: none */
  GHashTable *cache;                  /* DID -> a{sv} actor (GVariant, owned); main thread only */
  GHashTable *plugin_rows;            /* at:// URI -> (ss) title and subtitle (GVariant, owned); main thread only */
  GMainContext *context;
  GMainLoop *loop;
  GThreadPool *search_pool;
  GThreadPool *poll_pool;

  GDBusInterfaceInfo *gnome_iface;
  GDBusInterfaceInfo *krunner_iface;
  GDBusConnection *connection;        /* borrowed while the name is owned */
  guint owner_id;
  guint gnome_id;
  guint krunner_id;
  guint idle_source;
  guint poll_source;
  guint refresh_source;
  gboolean quitting;
  gboolean failed;
};

void
am_daemon_log (const gchar *msg)
{
  g_printerr ("atmosphere-desktop daemon: %s\n", msg);
}

guint
am_daemon_retry_delay (guint current)
{
  return MIN (AM_DAEMON_MAX_POLL, current * 2);
}

static GDBusInterfaceInfo *
interface_from_xml (const gchar *xml, const gchar *name, GError **error)
{
  g_autoptr (GDBusNodeInfo) node = g_dbus_node_info_new_for_xml (xml, error);
  GDBusInterfaceInfo *iface;

  if (node == NULL)
    return NULL;
  iface = g_dbus_node_info_lookup_interface (node, name);
  if (iface == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "no %s interface", name);
      return NULL;
    }
  return g_dbus_interface_info_ref (iface);
}

AmDaemon *
am_daemon_new (const AmDaemonConfig *config, GError **error)
{
  AmDaemon *d;

  if (config == NULL || config->searcher == NULL)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT, "the daemon needs a searcher");
      return NULL;
    }
  d = g_new0 (AmDaemon, 1);
  d->searcher = config->searcher;
  d->web_client = g_strdup (config->web_client != NULL ? config->web_client : AM_LINKS_DEFAULT_WEB_CLIENT);
  d->atproto = config->atproto;
  d->poll_seconds = MAX (AM_DAEMON_MIN_POLL, config->poll_seconds);
  d->backoff = d->poll_seconds;
  d->poll = config->poll;
  d->poll_data = config->poll_data;
  d->refresh = config->refresh;
  d->refresh_data = config->refresh_data;
  d->refresh_seconds = config->refresh_seconds != 0 ? config->refresh_seconds : AM_DAEMON_REFRESH_SECONDS;
  d->open = config->open;
  d->open_data = config->open_data;
  d->idle_exit_seconds = config->idle_exit_seconds != 0 ? config->idle_exit_seconds : AM_DAEMON_IDLE_EXIT_SECONDS;
  d->plugins = config->plugins;
  d->cache = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_variant_unref);
  d->plugin_rows = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_variant_unref);
  d->context = g_main_context_new ();
  d->loop = g_main_loop_new (d->context, FALSE);
  d->gnome_iface = interface_from_xml (am_search_gnome_xml (), "org.gnome.Shell.SearchProvider2", error);
  if (d->gnome_iface == NULL)
    {
      am_daemon_free (d);
      return NULL;
    }
  d->krunner_iface = interface_from_xml (am_search_krunner_xml (), "org.kde.krunner1", error);
  if (d->krunner_iface == NULL)
    {
      am_daemon_free (d);
      return NULL;
    }
  return d;
}

void
am_daemon_free (AmDaemon *d)
{
  if (d == NULL)
    return;
  if (d->gnome_iface != NULL)
    g_dbus_interface_info_unref (d->gnome_iface);
  if (d->krunner_iface != NULL)
    g_dbus_interface_info_unref (d->krunner_iface);
  g_hash_table_destroy (d->cache);
  g_hash_table_destroy (d->plugin_rows);
  am_searcher_free (d->searcher);
  g_free (d->web_client);
  if (d->atproto != NULL)
    am_atproto_client_free (d->atproto);
  g_main_loop_unref (d->loop);
  g_main_context_unref (d->context);
  g_free (d);
}

void
am_daemon_quit (AmDaemon *d)
{
  if (d != NULL)
    g_main_loop_quit (d->loop);
}

/* -- sources ---------------------------------------------------------------- */

/* Attach source to the daemon's context, not the default one: the loop runs that context. */
static guint
attach_source (AmDaemon *d, GSource *source, GSourceFunc func)
{
  guint id;

  g_source_set_callback (source, func, d, NULL);
  id = g_source_attach (source, d->context);
  g_source_unref (source);
  return id;
}

static guint
attach_timeout (AmDaemon *d, guint seconds, GSourceFunc func)
{
  return attach_source (d, g_timeout_source_new_seconds (seconds), func);
}

static void
remove_source (AmDaemon *d, guint *id)
{
  GSource *source;

  if (*id == 0)
    return;
  source = g_main_context_find_source_by_id (d->context, *id);
  if (source != NULL)
    g_source_destroy (source);
  *id = 0;
}

/* -- the idle timer and the bus name -------------------------------------- */

static gboolean
idle_quit (gpointer user_data)
{
  AmDaemon *d = user_data;

  d->idle_source = 0;
  g_main_loop_quit (d->loop);
  return G_SOURCE_REMOVE;
}

/* Reset the idle timer used when only search is in use (Daemon._touch). */
static void
touch (AmDaemon *d)
{
  if (d->poll != NULL)
    return;
  remove_source (d, &d->idle_source);
  d->idle_source = attach_timeout (d, d->idle_exit_seconds, idle_quit);
}

static void
fail_service (AmDaemon *d, const gchar *what, GError *error)
{
  gchar *msg = g_strdup_printf ("%s: %s", what, error->message);

  am_daemon_log (msg);
  g_free (msg);
  g_error_free (error);
  d->failed = TRUE;
  g_main_loop_quit (d->loop);
}

static void gnome_method_call (GDBusConnection *connection, const gchar *sender, const gchar *object_path,
                               const gchar *interface_name, const gchar *method_name, GVariant *parameters,
                               GDBusMethodInvocation *invocation, gpointer user_data);
static void krunner_method_call (GDBusConnection *connection, const gchar *sender, const gchar *object_path,
                                 const gchar *interface_name, const gchar *method_name, GVariant *parameters,
                                 GDBusMethodInvocation *invocation, gpointer user_data);

static void
on_bus_acquired (GDBusConnection *connection, const gchar *name, gpointer user_data)
{
  (void) name;
  static const GDBusInterfaceVTable gnome_vtable = { .method_call = gnome_method_call };
  static const GDBusInterfaceVTable krunner_vtable = { .method_call = krunner_method_call };
  AmDaemon *d = user_data;
  GError *error = NULL;

  d->connection = connection;
  d->gnome_id = g_dbus_connection_register_object (connection, AM_DAEMON_GNOME_PATH, d->gnome_iface,
                                                   &gnome_vtable, d, NULL, &error);
  if (d->gnome_id == 0)
    {
      fail_service (d, "could not export the search provider", error);
      return;
    }
  d->krunner_id = g_dbus_connection_register_object (connection, AM_DAEMON_KRUNNER_PATH, d->krunner_iface,
                                                     &krunner_vtable, d, NULL, &error);
  if (d->krunner_id == 0)
    fail_service (d, "could not export KRunner", error);
}

static void
on_name_lost (GDBusConnection *connection, const gchar *name, gpointer user_data)
{
  (void) connection;
  (void) name;
  AmDaemon *d = user_data;
  gchar *msg;

  if (d->quitting)
    return;
  msg = g_strdup_printf ("could not own %s (already running?)", AM_DAEMON_BUS_NAME);
  am_daemon_log (msg);
  g_free (msg);
  g_main_loop_quit (d->loop);
}

/* -- worker threads ------------------------------------------------------ */

/* Runs on the search worker. The result comes back to the main context. */
static gboolean search_done (gpointer data);

/* The starter packs of a % search as result rows (AmPluginRow): the pack's name as the title
 * (its at:// URI if it has none), its creator's handle as the subtitle, and its at:// URI, which
 * opens in the web client. */
static GPtrArray *
pack_rows (GPtrArray *packs)
{
  GPtrArray *rows = g_ptr_array_new_with_free_func (am_plugin_row_free);

  for (guint i = 0; packs != NULL && i < packs->len; i++)
    {
      GVariant *pack = g_ptr_array_index (packs, i);
      const gchar *uri = NULL, *handle = NULL, *name = NULL;
      AmPluginRow *row;

      if (!g_variant_lookup (pack, "uri", "&s", &uri) || !g_variant_lookup (pack, "handle", "&s", &handle))
        continue;
      g_variant_lookup (pack, "name", "&s", &name);
      row = g_new0 (AmPluginRow, 1);
      row->title = g_strdup (name != NULL && *name != '\0' ? name : uri);
      row->subtitle = g_strconcat ("@", handle, NULL);
      row->uri = g_strdup (uri);
      g_ptr_array_add (rows, row);
    }
  return rows;
}

/* The posts of a hashtag search as result rows (AmPluginRow): the post's text as the title,
 * its author's handle as the subtitle, and its at:// URI, which opens in the web client. */
static GPtrArray *
post_rows (GPtrArray *posts)
{
  GPtrArray *rows = g_ptr_array_new_with_free_func (am_plugin_row_free);

  for (guint i = 0; posts != NULL && i < posts->len; i++)
    {
      GVariant *post = g_ptr_array_index (posts, i);
      const gchar *uri = NULL, *handle = NULL, *text = NULL;
      AmPluginRow *row;

      if (!g_variant_lookup (post, "uri", "&s", &uri) || !g_variant_lookup (post, "handle", "&s", &handle))
        continue;
      g_variant_lookup (post, "text", "&s", &text);
      row = g_new0 (AmPluginRow, 1);
      row->title = g_strdup (text != NULL && *text != '\0' ? text : uri);
      row->subtitle = g_strconcat ("@", handle, NULL);
      row->uri = g_strdup (uri);
      g_ptr_array_add (rows, row);
    }
  return rows;
}

static void
search_worker (gpointer data, gpointer user_data)
{
  SearchJob *job = data;
  AmDaemon *d = user_data;

  if (job->scope == SCOPE_HASHTAG)
    {
      g_autoptr (GPtrArray) posts = am_searcher_search_posts (d->searcher, job->text, &job->error);

      job->rows = post_rows (posts);
    }
  else if (job->scope == SCOPE_STARTER_PACKS)
    {
      g_autoptr (GPtrArray) packs = am_searcher_search_starter_packs (d->searcher, job->text, &job->error);

      job->rows = pack_rows (packs);
    }
  else
    {
      job->actors = am_searcher_search (d->searcher, job->text, &job->error);
      job->rows = am_plugins_search (d->plugins, job->terms);
    }
  g_main_context_invoke_full (d->context, G_PRIORITY_DEFAULT, search_done, job, NULL);
}

/* -- replies --------------------------------------------------------------- */

static void
return_failed (GDBusMethodInvocation *invocation, const gchar *message)
{
  g_dbus_method_invocation_return_dbus_error (invocation, "org.freedesktop.DBus.Error.Failed", message);
}

/* Keep every actor the search returned, as Python's Searcher.cache does. */
static void
remember_actors (AmDaemon *d, GPtrArray *actors)
{
  if (actors == NULL)
    return;
  for (guint i = 0; i < actors->len; i++)
    {
      GVariant *actor = g_ptr_array_index (actors, i);
      const gchar *did = NULL;

      if (g_variant_lookup (actor, "did", "&s", &did))
        g_hash_table_replace (d->cache, g_strdup (did), g_variant_ref (actor));
    }
}

static GVariant *
actor_text_or_empty (gchar *text)
{
  GVariant *value;

  value = g_variant_new_string (text != NULL ? text : "");
  g_free (text);
  return value;
}

/* Keep the plugin rows by URI, so GetResultMetas can name them, as the actors are kept. */
static void
remember_rows (AmDaemon *d, GPtrArray *rows)
{
  if (rows == NULL)
    return;
  for (guint i = 0; i < rows->len; i++)
    {
      AmPluginRow *row = g_ptr_array_index (rows, i);

      g_hash_table_replace (d->plugin_rows, g_strdup (row->uri),
                            g_variant_ref_sink (g_variant_new ("(ss)", row->title, row->subtitle)));
    }
}

/* The search finished on the main context: cache the actors, then answer the call. The
 * plugin rows come after the built-in ones. */
static gboolean
search_done (gpointer data)
{
  SearchJob *job = data;
  AmDaemon *d = job->daemon;

  if (job->error != NULL)
    {
      return_failed (job->invocation, job->error->message);
    }
  else
    {
      GVariantBuilder builder;
      guint n = job->actors != NULL ? job->actors->len : 0;

      remember_actors (d, job->actors);
      remember_rows (d, job->rows);
      if (job->kind == SEARCH_GNOME_IDS)
        {
          g_variant_builder_init (&builder, G_VARIANT_TYPE ("as"));
          for (guint i = 0; i < n; i++)
            {
              const gchar *did = NULL;

              if (g_variant_lookup (g_ptr_array_index (job->actors, i), "did", "&s", &did))
                g_variant_builder_add (&builder, "s", did);
            }
          for (guint i = 0; job->rows != NULL && i < job->rows->len; i++)
            g_variant_builder_add (&builder, "s", ((AmPluginRow *) g_ptr_array_index (job->rows, i))->uri);
          g_dbus_method_invocation_return_value (job->invocation,
                                                 g_variant_new ("(@as)", g_variant_builder_end (&builder)));
        }
      else
        {
          /* KRunner: (did, title, icon, type, relevance, {subtext}), the rows as Python builds them */
          g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(sssida{sv})"));
          for (guint i = 0; i < n; i++)
            {
              GVariant *actor = g_ptr_array_index (job->actors, i);
              const gchar *did = NULL;
              GVariantBuilder extra;
              GVariant *dict;
              gchar *title, *subtitle;

              if (!g_variant_lookup (actor, "did", "&s", &did))
                continue;
              title = am_search_actor_title (actor);
              subtitle = am_search_actor_subtitle (actor);
              g_variant_builder_init (&extra, G_VARIANT_TYPE_VARDICT);
              g_variant_builder_add (&extra, "{sv}", "subtext", g_variant_new_string (subtitle != NULL ? subtitle : ""));
              dict = g_variant_builder_end (&extra);
              g_variant_builder_add_value (&builder,
                                           g_variant_new ("(sssid@a{sv})", did, title != NULL ? title : "", "im-user",
                                                          (gint32) 30, 0.9 - (gdouble) i * 0.05, dict));
              g_free (title);
              g_free (subtitle);
            }
          for (guint i = 0; job->rows != NULL && i < job->rows->len; i++)
            {
              AmPluginRow *row = g_ptr_array_index (job->rows, i);
              GVariantBuilder extra;

              g_variant_builder_init (&extra, G_VARIANT_TYPE_VARDICT);
              g_variant_builder_add (&extra, "{sv}", "subtext", g_variant_new_string (row->subtitle));
              g_variant_builder_add_value (&builder,
                                           g_variant_new ("(sssid@a{sv})", row->uri, row->title, "text-x-generic",
                                                          (gint32) 30, 0.5 - (gdouble) i * 0.05,
                                                          g_variant_builder_end (&extra)));
            }
          g_dbus_method_invocation_return_value (job->invocation,
                                                 g_variant_new ("(@a(sssida{sv}))", g_variant_builder_end (&builder)));
        }
    }
  g_object_unref (job->invocation);
  if (job->actors != NULL)
    g_ptr_array_unref (job->actors);
  if (job->rows != NULL)
    g_ptr_array_unref (job->rows);
  g_clear_error (&job->error);
  g_free (job->text);
  g_free (job->terms);
  g_free (job);
  return G_SOURCE_REMOVE;
}

/* text is the query after its prefix (already gated); terms are the words as typed, for
 * the plugins, which gate them the same way. Both are taken. */
static void
start_search (AmDaemon *d, GDBusMethodInvocation *invocation, SearchKind kind, gchar *text, gchar *terms,
              SearchScope scope)
{
  SearchJob *job = g_new0 (SearchJob, 1);

  job->daemon = d;
  job->invocation = g_object_ref (invocation);
  job->kind = kind;
  job->text = text;
  job->terms = terms;
  job->scope = scope;
  g_thread_pool_push (d->search_pool, job, NULL);
}

/* -- notifications poll ----------------------------------------------------- */

static gboolean poll_tick (gpointer user_data);
static gboolean refresh_tick (gpointer user_data);

static gboolean
poll_done (gpointer data)
{
  PollJob *job = data;
  AmDaemon *d = job->daemon;
  guint delay = d->poll_seconds;
  gchar *msg;

  if (job->error == NULL)
    {
      if (job->shown > 0)
        {
          msg = g_strdup_printf ("%d new notification(s)", job->shown);
          am_daemon_log (msg);
          g_free (msg);
        }
      d->backoff = d->poll_seconds;
    }
  else if (am_atproto_error_is_temporary (job->error))
    {
      d->backoff = am_daemon_retry_delay (d->backoff);
      delay = d->backoff;
      msg = g_strdup_printf ("will retry in %us: %s", delay, job->error->message);
      am_daemon_log (msg);
      g_free (msg);
    }
  else
    {
      delay = AM_DAEMON_MAX_POLL;
      msg = g_strdup_printf ("notifications: %s", job->error->message);
      am_daemon_log (msg);
      g_free (msg);
    }
  g_clear_error (&job->error);
  g_free (job);
  if (!d->quitting)
    d->poll_source = attach_timeout (d, delay, poll_tick);
  return G_SOURCE_REMOVE;
}

/* A timed refresh has finished. Its failure is logged and changes nothing else: the
 * session stays, and the lists the poll uses stay as they were. */
static gboolean
refresh_done (gpointer data)
{
  PollJob *job = data;
  AmDaemon *d = job->daemon;
  gchar *msg;

  if (job->error != NULL)
    {
      msg = g_strdup_printf ("mute and block lists not refreshed, keeping the last good ones: %s",
                             job->error->message);
      am_daemon_log (msg);
      g_free (msg);
    }
  g_clear_error (&job->error);
  g_free (job);
  if (!d->quitting)
    d->refresh_source = attach_timeout (d, d->refresh_seconds, refresh_tick);
  return G_SOURCE_REMOVE;
}

static void
poll_worker (gpointer data, gpointer user_data)
{
  PollJob *job = data;
  AmDaemon *d = user_data;

  if (job->refresh)
    {
      if (!d->refresh (d->refresh_data, &job->error) && job->error == NULL)
        g_set_error (&job->error, AM_ERROR, AM_ERROR_FAILED, "refresh failed");
      g_main_context_invoke_full (d->context, G_PRIORITY_DEFAULT, refresh_done, job, NULL);
      return;
    }
  job->shown = d->poll (d->poll_data, &job->error);
  g_main_context_invoke_full (d->context, G_PRIORITY_DEFAULT, poll_done, job, NULL);
}

static gboolean
poll_tick (gpointer user_data)
{
  AmDaemon *d = user_data;
  PollJob *job;

  d->poll_source = 0;
  if (d->quitting)
    return G_SOURCE_REMOVE;
  job = g_new0 (PollJob, 1);
  job->daemon = d;
  g_thread_pool_push (d->poll_pool, job, NULL);
  return G_SOURCE_REMOVE;
}

static gboolean
refresh_tick (gpointer user_data)
{
  AmDaemon *d = user_data;
  PollJob *job;

  d->refresh_source = 0;
  if (d->quitting)
    return G_SOURCE_REMOVE;
  job = g_new0 (PollJob, 1);
  job->daemon = d;
  job->refresh = TRUE;
  g_thread_pool_push (d->poll_pool, job, NULL);
  return G_SOURCE_REMOVE;
}

static gboolean
start_notifications (gpointer user_data)
{
  AmDaemon *d = user_data;

  if (d->quitting)
    return G_SOURCE_REMOVE;
  d->backoff = d->poll_seconds;
  return poll_tick (d);
}

/* -- open ----------------------------------------------------------------- */

static gboolean
open_link (AmDaemon *d, const gchar *url, GError **error)
{
  if (d->open != NULL)
    return d->open (url, d->open_data, error);
  return am_links_open_url (url, error);
}

static gboolean
open_profile (AmDaemon *d, const gchar *actor, GError **error)
{
  g_autofree gchar *url = am_links_profile_url (actor, d->web_client, error);

  if (url == NULL)
    return FALSE;
  return open_link (d, url, error);
}

/* Opens a result: a plugin row's at:// URI opens its record's web page, anything else is
 * an actor's DID and opens its profile. */
static gboolean
open_result (AmDaemon *d, const gchar *id, GError **error)
{
  g_autofree gchar *url = NULL;

  if (!g_str_has_prefix (id, "at://"))
    return open_profile (d, id, error);
  if (d->atproto != NULL)
    url = am_atproto_standard_site_url (d->atproto, id);
  if (url == NULL)
    url = am_links_web_url (id, d->web_client, error);
  if (url == NULL)
    return FALSE;
  return open_link (d, url, error);
}

/* The web client without trailing slashes, for the search page (rstrip('/')). */
static gchar *
web_base (AmDaemon *d)
{
  gchar *base = g_strdup (d->web_client);
  gsize len = strlen (base);

  while (len > 0 && base[len - 1] == '/')
    base[--len] = '\0';
  return base;
}

/* The last argument of a method is the search terms (Python's args[-1]). */
static gchar **
last_strv (GVariant *params)
{
  g_autoptr (GVariant) last = g_variant_get_child_value (params, g_variant_n_children (params) - 1);
  gchar **strv = NULL;

  g_variant_get (last, "^as", &strv);
  return strv;
}

/* -- GNOME Shell SearchProvider2 -------------------------------------------- */

static void
gnome_method_call (GDBusConnection *connection, const gchar *sender, const gchar *object_path,
                   const gchar *interface_name, const gchar *method_name, GVariant *parameters,
                   GDBusMethodInvocation *invocation, gpointer user_data)
{
  (void) connection;
  (void) sender;
  (void) object_path;
  (void) interface_name;
  AmDaemon *d = user_data;

  touch (d);
  if (g_strcmp0 (method_name, "GetInitialResultSet") == 0 || g_strcmp0 (method_name, "GetSubsearchResultSet") == 0)
    {
      g_auto (GStrv) terms = last_strv (parameters);
      g_autofree gchar *text = am_search_query_from_strv ((const gchar * const *) terms);
      g_autofree gchar *tag = text == NULL ? am_search_hashtag_query_from_strv ((const gchar * const *) terms) : NULL;
      g_autofree gchar *pack = text == NULL && tag == NULL
                                   ? am_search_starter_pack_query_from_strv ((const gchar * const *) terms)
                                   : NULL;

      if (text != NULL)
        start_search (d, invocation, SEARCH_GNOME_IDS, g_steal_pointer (&text),
                      terms != NULL ? g_strjoinv (" ", terms) : g_strdup (""), SCOPE_ACTORS);
      else if (tag != NULL)
        start_search (d, invocation, SEARCH_GNOME_IDS, g_steal_pointer (&tag), g_strdup (""), SCOPE_HASHTAG);
      else if (pack != NULL)
        start_search (d, invocation, SEARCH_GNOME_IDS, g_steal_pointer (&pack), g_strdup (""), SCOPE_STARTER_PACKS);
      else
        g_dbus_method_invocation_return_value (invocation, g_variant_new ("(@as)", g_variant_new_strv (NULL, 0)));
    }
  else if (g_strcmp0 (method_name, "GetResultMetas") == 0)
    {
      g_auto (GStrv) dids = NULL;
      GVariantBuilder metas;

      g_variant_get (parameters, "(^as)", &dids);
      g_variant_builder_init (&metas, G_VARIANT_TYPE ("aa{sv}"));
      for (gchar **did = dids; did != NULL && *did != NULL; did++)
        {
          GVariant *actor = g_hash_table_lookup (d->cache, *did);
          GVariantBuilder meta;

          if (g_str_has_prefix (*did, "at://"))
            {
              GVariant *row = g_hash_table_lookup (d->plugin_rows, *did);
              const gchar *title = NULL, *subtitle = NULL;

              if (row == NULL)
                continue;
              g_variant_get (row, "(&s&s)", &title, &subtitle);
              g_variant_builder_init (&meta, G_VARIANT_TYPE_VARDICT);
              g_variant_builder_add (&meta, "{sv}", "id", g_variant_new_string (*did));
              g_variant_builder_add (&meta, "{sv}", "name", g_variant_new_string (title));
              g_variant_builder_add (&meta, "{sv}", "description", g_variant_new_string (subtitle));
              g_variant_builder_add_value (&metas, g_variant_builder_end (&meta));
              continue;
            }
          if (actor == NULL)
            continue;
          g_variant_builder_init (&meta, G_VARIANT_TYPE_VARDICT);
          g_variant_builder_add (&meta, "{sv}", "id", g_variant_new_string (*did));
          g_variant_builder_add (&meta, "{sv}", "name", actor_text_or_empty (am_search_actor_title (actor)));
          g_variant_builder_add (&meta, "{sv}", "description", actor_text_or_empty (am_search_actor_subtitle (actor)));
          g_variant_builder_add_value (&metas, g_variant_builder_end (&meta));
        }
      g_dbus_method_invocation_return_value (invocation, g_variant_new ("(@aa{sv})", g_variant_builder_end (&metas)));
    }
  else if (g_strcmp0 (method_name, "ActivateResult") == 0)
    {
      const gchar *did = NULL;
      GError *error = NULL;

      g_variant_get_child (parameters, 0, "&s", &did);
      if (open_result (d, did, &error))
        g_dbus_method_invocation_return_value (invocation, NULL);
      else
        {
          return_failed (invocation, error->message);
          g_error_free (error);
        }
    }
  else if (g_strcmp0 (method_name, "LaunchSearch") == 0)
    {
      g_auto (GStrv) terms = NULL;
      g_autofree gchar *text = NULL;
      GError *error = NULL;

      g_variant_get_child (parameters, 0, "^as", &terms);
      text = am_search_query_from_strv ((const gchar * const *) terms);
      if (text != NULL)
        {
          g_autofree gchar *base = web_base (d);
          g_autofree gchar *escaped = g_uri_escape_string (text, NULL, FALSE);
          g_autofree gchar *url = g_strdup_printf ("%s/search?q=%s", base, escaped);

          if (!open_link (d, url, &error))
            {
              return_failed (invocation, error->message);
              g_error_free (error);
              return;
            }
        }
      g_dbus_method_invocation_return_value (invocation, NULL);
    }
  else
    g_dbus_method_invocation_return_dbus_error (invocation, "org.freedesktop.DBus.Error.UnknownMethod", method_name);
}

/* -- KRunner ---------------------------------------------------------------- */

static void
krunner_method_call (GDBusConnection *connection, const gchar *sender, const gchar *object_path,
                     const gchar *interface_name, const gchar *method_name, GVariant *parameters,
                     GDBusMethodInvocation *invocation, gpointer user_data)
{
  (void) connection;
  (void) sender;
  (void) object_path;
  (void) interface_name;
  (void) connection;
  (void) sender;
  (void) object_path;
  (void) interface_name;
  AmDaemon *d = user_data;

  touch (d);
  if (g_strcmp0 (method_name, "Actions") == 0)
    {
      GVariantBuilder actions;

      g_variant_builder_init (&actions, G_VARIANT_TYPE ("a(sss)"));
      g_dbus_method_invocation_return_value (invocation, g_variant_new ("(@a(sss))", g_variant_builder_end (&actions)));
    }
  else if (g_strcmp0 (method_name, "Match") == 0)
    {
      const gchar *query = NULL;
      g_autofree gchar *text = NULL;

      g_variant_get (parameters, "(&s)", &query);
      text = am_search_query_from (query);
      if (text != NULL)
        start_search (d, invocation, SEARCH_KRUNNER_MATCH, g_steal_pointer (&text), g_strdup (query), SCOPE_ACTORS);
      else if ((text = am_search_hashtag_query_from (query)) != NULL)
        start_search (d, invocation, SEARCH_KRUNNER_MATCH, g_steal_pointer (&text), g_strdup (query), SCOPE_HASHTAG);
      else if ((text = am_search_starter_pack_query_from (query)) != NULL)
        start_search (d, invocation, SEARCH_KRUNNER_MATCH, g_steal_pointer (&text), g_strdup (query),
                      SCOPE_STARTER_PACKS);
      else
        {
          GVariantBuilder rows;

          g_variant_builder_init (&rows, G_VARIANT_TYPE ("a(sssida{sv})"));
          g_dbus_method_invocation_return_value (invocation, g_variant_new ("(@a(sssida{sv}))", g_variant_builder_end (&rows)));
        }
    }
  else if (g_strcmp0 (method_name, "Run") == 0)
    {
      const gchar *did = NULL;
      const gchar *action = NULL;
      GError *error = NULL;

      g_variant_get (parameters, "(&s&s)", &did, &action);
      if (open_result (d, did, &error))
        g_dbus_method_invocation_return_value (invocation, NULL);
      else
        {
          return_failed (invocation, error->message);
          g_error_free (error);
        }
    }
  else
    g_dbus_method_invocation_return_dbus_error (invocation, "org.freedesktop.DBus.Error.UnknownMethod", method_name);
}

/* -- the main loop --------------------------------------------------------- */

/* Stop the workers, wait for the ones running, and run the replies they queued. */
static void
shutdown_service (AmDaemon *d)
{
  d->quitting = TRUE;
  remove_source (d, &d->idle_source);
  remove_source (d, &d->poll_source);
  remove_source (d, &d->refresh_source);
  if (d->connection != NULL)
    {
      if (d->gnome_id != 0)
        g_dbus_connection_unregister_object (d->connection, d->gnome_id);
      if (d->krunner_id != 0)
        g_dbus_connection_unregister_object (d->connection, d->krunner_id);
      d->gnome_id = d->krunner_id = 0;
    }
  if (d->owner_id != 0)
    g_bus_unown_name (d->owner_id);
  d->owner_id = 0;
  d->connection = NULL;
  if (d->search_pool != NULL)
    g_thread_pool_free (d->search_pool, FALSE, TRUE);
  d->search_pool = NULL;
  if (d->poll_pool != NULL)
    g_thread_pool_free (d->poll_pool, FALSE, TRUE);
  d->poll_pool = NULL;
  while (g_main_context_iteration (d->context, FALSE))
    ;
}

gint
am_daemon_run (AmDaemon *d, GError **error)
{
  g_main_context_push_thread_default (d->context);
  d->search_pool = g_thread_pool_new (search_worker, d, 1, FALSE, NULL);
  if (d->poll != NULL)
    d->poll_pool = g_thread_pool_new (poll_worker, d, 1, FALSE, NULL);
  d->owner_id = g_bus_own_name (G_BUS_TYPE_SESSION, AM_DAEMON_BUS_NAME, G_BUS_NAME_OWNER_FLAGS_NONE,
                                on_bus_acquired, NULL, on_name_lost, d, NULL);
  if (d->poll != NULL)
    {
      attach_source (d, g_idle_source_new (), start_notifications);
      if (d->refresh != NULL)
        d->refresh_source = attach_timeout (d, d->refresh_seconds, refresh_tick);
    }
  else
    touch (d);
  g_main_loop_run (d->loop);
  shutdown_service (d);
  g_main_context_pop_thread_default (d->context);
  if (d->failed)
    {
      g_set_error (error, AM_ERROR, AM_ERROR_FAILED, "the daemon could not export its interfaces");
      return 1;
    }
  return 0;
}
