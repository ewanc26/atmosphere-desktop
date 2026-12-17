/* A small HTTP/1.1 fake for the C tests, built on GSocketService (the plan's
 * replacement for Python's http.server). It listens on 127.0.0.1 on a port the
 * kernel picks, records every request, and answers from a queue or a handler.
 * It is never a real PDS, PLC or browser. */
#pragma once

#include <glib.h>

typedef struct
{
  gchar *method;
  gchar *target;        /* path and query, as sent */
  GHashTable *headers;  /* lower-case name -> value */
  gchar *body;          /* a NUL-terminated copy */
  gsize body_len;
} AmFakeRequest;

typedef struct
{
  guint status;
  gchar *headers;       /* extra "Name: value\r\n" lines; owned, may be NULL */
  gchar *body;          /* owned, may be NULL */
  gsize body_len;       /* bytes in body for binary data; 0 means strlen(body) */
} AmFakeReply;

/* Fills reply for request. Both are owned by the server; use g_strdup. */
typedef void (*AmFakeHandler) (const AmFakeRequest *request, AmFakeReply *reply, gpointer user_data);

typedef struct _AmFakeServer AmFakeServer;

/* handler may be NULL: then the queued replies are used, and 200 "{}" once they run out. */
AmFakeServer *am_fake_server_new (AmFakeHandler handler, gpointer user_data);
/* A server that misbehaves at the socket, for the transport's failure paths. The
 * request is read first. AM_FAKE_RAW_TRUNCATED promises 100 body bytes and sends 10,
 * AM_FAKE_RAW_DRIP sends the head and then one byte every 100 ms (for at most 3 s),
 * AM_FAKE_RAW_HANG sends nothing until the client closes (at most 3 s). No requests
 * are recorded. */
typedef enum
{
  AM_FAKE_RAW_NONE,
  AM_FAKE_RAW_TRUNCATED,
  AM_FAKE_RAW_DRIP,
  AM_FAKE_RAW_HANG
} AmFakeRaw;

AmFakeServer *am_fake_server_new_raw (AmFakeRaw mode);
/* The same over TLS, with a PEM certificate and key (both made for the test; never a
 * real certificate). am_fake_server_url then gives an https:// address. */
AmFakeServer *am_fake_server_new_tls (AmFakeHandler handler, gpointer user_data, const gchar *cert_file, const gchar *key_file);
void am_fake_server_free (AmFakeServer *server);

/* http://127.0.0.1:PORT (https:// for a TLS server), a new string. */
gchar *am_fake_server_url (const AmFakeServer *server);
guint16 am_fake_server_port (const AmFakeServer *server);

/* Queue one reply for the next request (used when there is no handler). */
void am_fake_server_queue (AmFakeServer *server, guint status, const gchar *headers, const gchar *body);

/* The recorded requests, in arrival order. Borrowed; valid until the server is freed. */
guint am_fake_server_count (AmFakeServer *server);
const AmFakeRequest *am_fake_server_request (AmFakeServer *server, guint index);

/* Send raw bytes to 127.0.0.1:port and return the whole response, or NULL on error.
 * Synchronous: the caller's thread must not be the server's (the server has its own). */
gchar *am_fake_raw_exchange (guint16 port, const gchar *raw_request, GError **error);
