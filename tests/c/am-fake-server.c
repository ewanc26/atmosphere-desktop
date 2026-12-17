#include "am-fake-server.h"

#include <string.h>
#include <gio/gio.h>

#define HEAD_MAX 16384
#define BODY_MAX (1 << 20)

typedef struct
{
  guint status;
  gchar *headers;
  gchar *body;
} QueuedReply;

struct _AmFakeServer
{
  AmFakeHandler handler;
  gpointer user_data;
  GMainContext *context;
  GMainLoop *loop;
  GThread *thread;
  GSocketService *service;
  GTlsCertificate *tls;  /* NULL: plain HTTP */
  AmFakeRaw raw;         /* AM_FAKE_RAW_NONE: whole responses from the handler or queue */
  guint16 port;
  GMutex mutex;
  GPtrArray *requests;   /* AmFakeRequest * */
  GQueue *queue;         /* QueuedReply * */
};

static void
free_request (gpointer data)
{
  AmFakeRequest *request = data;

  g_free (request->method);
  g_free (request->target);
  g_hash_table_unref (request->headers);
  g_free (request->body);
  g_free (request);
}

static void
free_queued (gpointer data)
{
  QueuedReply *reply = data;

  g_free (reply->headers);
  g_free (reply->body);
  g_free (reply);
}

static const gchar *
reason (guint status)
{
  switch (status)
    {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Status";
    }
}

/* Read until the blank line after the head and the Content-Length body are in. */
static GString *
read_message (GIOStream *connection)
{
  GInputStream *input = g_io_stream_get_input_stream (connection);
  GString *buffer = g_string_new (NULL);
  gchar chunk[4096];
  gsize head_end = 0;
  gsize want = 0;

  if (G_IS_SOCKET_CONNECTION (connection))
    g_socket_set_timeout (g_socket_connection_get_socket (G_SOCKET_CONNECTION (connection)), 5);
  for (;;)
    {
      gchar *blank;
      gssize n;

      if (head_end == 0 && (blank = strstr (buffer->str, "\r\n\r\n")) != NULL)
        {
          const gchar *cl;
          gchar *lower = g_ascii_strdown (buffer->str, (gssize) (blank - buffer->str));

          head_end = (gsize) (blank - buffer->str) + 4;
          cl = strstr (lower, "\r\ncontent-length:");
          want = cl ? (gsize) g_ascii_strtoull (cl + 17, NULL, 10) : 0;
          g_free (lower);
        }
      if (head_end != 0 && buffer->len >= head_end + want)
        break;
      if (buffer->len > HEAD_MAX + BODY_MAX)
        break;
      n = g_input_stream_read (input, chunk, sizeof chunk, NULL, NULL);
      if (n <= 0)
        break;
      g_string_append_len (buffer, chunk, n);
    }
  return buffer;
}

static void
parse_headers (GHashTable *headers, const gchar *block)
{
  gchar **lines = g_strsplit (block, "\r\n", -1);

  for (gchar **line = lines; *line != NULL; line++)
    {
      gchar *colon = strchr (*line, ':');

      if (colon == NULL)
        continue;
      *colon = '\0';
      g_hash_table_replace (headers, g_ascii_strdown (*line, -1), g_strdup (g_strstrip (colon + 1)));
    }
  g_strfreev (lines);
}

static void
send_reply (GIOStream *connection, const AmFakeReply *reply)
{
  GString *out = g_string_new (NULL);
  const gchar *body = reply->body ? reply->body : "";
  gsize body_len = reply->body_len != 0 ? reply->body_len : strlen (body);

  g_string_append_printf (out, "HTTP/1.1 %u %s\r\nContent-Type: application/json\r\n"
                          "Content-Length: %zu\r\nConnection: close\r\n%s\r\n",
                          reply->status, reason (reply->status), body_len,
                          reply->headers ? reply->headers : "");
  g_string_append_len (out, body, (gssize) body_len);
  g_output_stream_write_all (g_io_stream_get_output_stream (connection), out->str, out->len, NULL, NULL, NULL);
  g_string_free (out, TRUE);
}

#define RAW_HEAD "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 100\r\nConnection: close\r\n\r\n"

/* Misbehaving transfers (see am_fake_server_new_raw): the request is read, then the
 * reply is cut short, dripped out one byte at a time, or never sent. Every mode is
 * bounded, so the server thread always returns when the client has gone. */
static void
serve_raw (GIOStream *connection, AmFakeRaw mode)
{
  GOutputStream *out = g_io_stream_get_output_stream (connection);
  GString *message = read_message (connection);
  gint i;

  g_string_free (message, TRUE);
  if (mode == AM_FAKE_RAW_TRUNCATED)
    {
      /* Promises 100 bytes, sends 10, then closes. */
      g_output_stream_write_all (out, RAW_HEAD "{\"partial\"", strlen (RAW_HEAD "{\"partial\""), NULL, NULL, NULL);
    }
  else if (mode == AM_FAKE_RAW_DRIP)
    {
      /* One byte every 100 ms, for at most 3 s, until the client gives up. */
      g_output_stream_write_all (out, RAW_HEAD, strlen (RAW_HEAD), NULL, NULL, NULL);
      for (i = 0; i < 30; i++)
        {
          g_usleep (100 * 1000);
          if (!g_output_stream_write_all (out, "x", 1, NULL, NULL, NULL))
            break;
        }
    }
  else if (mode == AM_FAKE_RAW_HANG)
    {
      /* Nothing is sent. Reads until the client closes, or 3 s pass. */
      gchar chunk[256];
      gint64 until = g_get_monotonic_time () + 3 * G_TIME_SPAN_SECOND;

      if (G_IS_SOCKET_CONNECTION (connection))
        g_socket_set_timeout (g_socket_connection_get_socket (G_SOCKET_CONNECTION (connection)), 1);
      while (g_get_monotonic_time () < until &&
             g_input_stream_read (g_io_stream_get_input_stream (connection), chunk, sizeof chunk, NULL, NULL) > 0)
        ;
    }
}

static gboolean
on_incoming (GSocketService *service, GSocketConnection *connection, GObject *source, gpointer user_data)
{
  AmFakeServer *server = user_data;
  GIOStream *stream = G_IO_STREAM (connection);
  GString *message;
  AmFakeRequest *request = g_new0 (AmFakeRequest, 1);
  AmFakeReply reply = { 200, NULL, NULL, 0 };
  const gchar *blank;
  gchar *line_end;
  gchar **parts;

  (void) service;
  (void) source;
  if (server->raw != AM_FAKE_RAW_NONE)
    {
      serve_raw (stream, server->raw);
      g_free (request);
      return TRUE;
    }
  if (server->tls != NULL)
    {
      GError *tls_error = NULL;
      GIOStream *tls = g_tls_server_connection_new (stream, server->tls, &tls_error);

      if (tls == NULL || !g_tls_connection_handshake (G_TLS_CONNECTION (tls), NULL, &tls_error))
        {
          g_clear_error (&tls_error);
          g_clear_object (&tls);
          g_free (request);
          return TRUE;
        }
      stream = tls;
    }
  message = read_message (stream);
  blank = strstr (message->str, "\r\n\r\n");
  line_end = strstr (message->str, "\r\n");
  if (blank == NULL || line_end == NULL)
    {
      /* No request came in (the client went away during the handshake): nothing is in
       * the request record yet, so only its memory is freed. */
      g_free (request);
      g_string_free (message, TRUE);
      return TRUE;
    }

  gchar *request_line = g_strndup (message->str, line_end - message->str);
  gchar *header_block = g_strndup (line_end + 2, blank - (line_end + 2));

  request->headers = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  parts = g_strsplit (request_line, " ", 3);
  request->method = g_strdup (parts[0] ? parts[0] : "");
  request->target = g_strdup (parts[0] && parts[1] ? parts[1] : "");
  g_strfreev (parts);
  g_free (request_line);
  parse_headers (request->headers, header_block);
  g_free (header_block);
  request->body_len = message->len - ((blank + 4) - message->str);
  /* Binary bodies can hold NUL bytes, so copy the bytes rather than a C string. */
  request->body = g_malloc0 (request->body_len + 1);
  memcpy (request->body, blank + 4, request->body_len);

  g_mutex_lock (&server->mutex);
  g_ptr_array_add (server->requests, request);
  if (server->handler == NULL)
    {
      QueuedReply *queued = g_queue_pop_head (server->queue);

      if (queued != NULL)
        {
          reply.status = queued->status;
          reply.headers = g_strdup (queued->headers);
          reply.body = g_strdup (queued->body);
          free_queued (queued);
        }
      else
        reply.body = g_strdup ("{}");
    }
  g_mutex_unlock (&server->mutex);

  if (server->handler != NULL)
    server->handler (request, &reply, server->user_data);

  send_reply (stream, &reply);
  if (stream != G_IO_STREAM (connection))
    {
      g_io_stream_close (stream, NULL, NULL);
      g_object_unref (stream);
    }
  g_free (reply.headers);
  g_free (reply.body);
  g_string_free (message, TRUE);
  return TRUE;
}

static gboolean
quit_loop (gpointer loop)
{
  g_main_loop_quit (loop);
  return G_SOURCE_REMOVE;
}

static gpointer
run_loop (gpointer data)
{
  AmFakeServer *server = data;

  g_main_context_push_thread_default (server->context);
  g_main_loop_run (server->loop);
  g_main_context_pop_thread_default (server->context);
  return NULL;
}

static AmFakeServer *
fake_server_new (AmFakeHandler handler, gpointer user_data, GTlsCertificate *tls)
{
  AmFakeServer *server = g_new0 (AmFakeServer, 1);
  GInetAddress *loopback = g_inet_address_new_loopback (G_SOCKET_FAMILY_IPV4);
  GSocketAddress *bind_address = g_inet_socket_address_new (loopback, 0);
  GSocketAddress *effective = NULL;
  GError *error = NULL;

  g_object_unref (loopback);
  server->handler = handler;
  server->user_data = user_data;
  server->tls = tls;
  server->requests = g_ptr_array_new_with_free_func (free_request);
  server->queue = g_queue_new ();
  g_mutex_init (&server->mutex);
  server->context = g_main_context_new ();
  server->loop = g_main_loop_new (server->context, FALSE);

  g_main_context_push_thread_default (server->context);
  server->service = g_socket_service_new ();
  g_signal_connect (server->service, "incoming", G_CALLBACK (on_incoming), server);
  if (!g_socket_listener_add_address (G_SOCKET_LISTENER (server->service), bind_address,
                                      G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL,
                                      &effective, &error))
    g_error ("fake server: %s", error->message);
  g_socket_service_start (server->service);
  server->port = g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (effective));
  g_main_context_pop_thread_default (server->context);
  g_object_unref (bind_address);
  g_object_unref (effective);

  server->thread = g_thread_new ("am-fake-server", run_loop, server);
  return server;
}

void
am_fake_server_free (AmFakeServer *server)
{
  if (server == NULL)
    return;

  g_main_context_invoke (server->context, quit_loop, server->loop);
  g_thread_join (server->thread);
  g_socket_listener_close (G_SOCKET_LISTENER (server->service));
  g_object_unref (server->service);
  g_clear_object (&server->tls);
  g_main_loop_unref (server->loop);
  g_main_context_unref (server->context);
  g_queue_free_full (server->queue, free_queued);
  g_ptr_array_unref (server->requests);
  g_mutex_clear (&server->mutex);
  g_free (server);
}

AmFakeServer *
am_fake_server_new_raw (AmFakeRaw mode)
{
  AmFakeServer *server = fake_server_new (NULL, NULL, NULL);

  server->raw = mode;
  return server;
}

AmFakeServer *
am_fake_server_new (AmFakeHandler handler, gpointer user_data)
{
  return fake_server_new (handler, user_data, NULL);
}

AmFakeServer *
am_fake_server_new_tls (AmFakeHandler handler, gpointer user_data, const gchar *cert_file, const gchar *key_file)
{
  GError *error = NULL;
  GTlsCertificate *cert = g_tls_certificate_new_from_files (cert_file, key_file, &error);

  if (cert == NULL)
    g_error ("fake server certificate: %s", error->message);
  return fake_server_new (handler, user_data, cert);
}

gchar *
am_fake_server_url (const AmFakeServer *server)
{
  return g_strdup_printf ("%s://127.0.0.1:%u", server->tls != NULL ? "https" : "http", server->port);
}

guint16
am_fake_server_port (const AmFakeServer *server)
{
  return server->port;
}

void
am_fake_server_queue (AmFakeServer *server, guint status, const gchar *headers, const gchar *body)
{
  QueuedReply *reply = g_new0 (QueuedReply, 1);

  reply->status = status;
  reply->headers = g_strdup (headers);
  reply->body = g_strdup (body);
  g_mutex_lock (&server->mutex);
  g_queue_push_tail (server->queue, reply);
  g_mutex_unlock (&server->mutex);
}

guint
am_fake_server_count (AmFakeServer *server)
{
  guint count;

  g_mutex_lock (&server->mutex);
  count = server->requests->len;
  g_mutex_unlock (&server->mutex);
  return count;
}

const AmFakeRequest *
am_fake_server_request (AmFakeServer *server, guint index)
{
  const AmFakeRequest *request;

  g_mutex_lock (&server->mutex);
  request = g_ptr_array_index (server->requests, index);
  g_mutex_unlock (&server->mutex);
  return request;
}

gchar *
am_fake_raw_exchange (guint16 port, const gchar *raw_request, GError **error)
{
  GSocketClient *client = g_socket_client_new ();
  GSocketConnection *connection;
  GString *response = g_string_new (NULL);
  gchar chunk[1024];
  gssize n;

  connection = g_socket_client_connect_to_host (client, "127.0.0.1", port, NULL, error);
  g_object_unref (client);
  if (connection == NULL)
    {
      g_string_free (response, TRUE);
      return NULL;
    }
  g_output_stream_write_all (g_io_stream_get_output_stream (G_IO_STREAM (connection)),
                             raw_request, strlen (raw_request), NULL, NULL, error);
  while ((n = g_input_stream_read (g_io_stream_get_input_stream (G_IO_STREAM (connection)),
                                  chunk, sizeof chunk, NULL, error)) > 0)
    g_string_append_len (response, chunk, n);
  g_io_stream_close (G_IO_STREAM (connection), NULL, NULL);
  g_object_unref (connection);
  return g_string_free (response, FALSE);
}
