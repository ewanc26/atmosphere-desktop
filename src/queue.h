/* The offline posting queue (issue #18, slice 2): one JSON file per pending post in the
 * state directory's queue/ subdirectory. Files are 0600 in a 0700 directory and replaced
 * atomically, as the draft store is. Nothing is sent by this module on its own: a post leaves
 * only through am_queue_flush, which the user starts. No credential is ever stored here; the
 * session comes from the keyring when the caller sends. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

#define AM_QUEUE_QUEUED "queued"  /* waiting to be sent, or retried after a transient failure */
#define AM_QUEUE_FAILED "failed"  /* the server rejected it: kept for the user, never resent */

typedef struct
{
  gchar *id;           /* a plain token: letters, digits, '-' and '_', up to 64 characters */
  gchar *text;         /* UTF-8 post text, as queued */
  gchar *created;      /* ISO 8601 UTC, set when queued */
  gchar *key;          /* idempotency key, made when queued and never changed: the record key of the post */
  guint attempts;      /* sends tried so far */
  gint64 next_attempt; /* Unix time before which flush does not try the item */
  gchar *status;       /* AM_QUEUE_QUEUED or AM_QUEUE_FAILED */
  gchar *last_error;   /* the message of the last failed attempt, or NULL */
} AmQueueItem;

/* Free with am_queue_item_free. */
void am_queue_item_free (AmQueueItem *item);

/* Send one item: on success set *uri to the post's at:// URI (a new string) and return TRUE.
 * On failure set error. The item's key must be used as the record key, so a retry of the
 * same item asks the server for the same record. */
typedef gboolean (*AmQueueSendFunc) (const AmQueueItem *item, gchar **uri, gpointer user_data, GError **error);

typedef struct
{
  guint sent;          /* posts sent and removed from the queue */
  guint retried;       /* transient failures: left queued with a later next_attempt */
  guint rejected;      /* refused by the server: marked failed, not resent */
  gboolean stopped_auth; /* an authentication failure stopped the run; the rest stay queued */
} AmQueueFlushResult;

/* Queue text for sending, with a new id and idempotency key, status queued and no attempts. */
AmQueueItem *am_queue_add (const gchar *state_dir, const gchar *text, GError **error);

/* Read one item, or NULL with error set. Files readable by group or others, symbolic links and
 * files whose id does not match their name are refused. */
AmQueueItem *am_queue_load (const gchar *state_dir, const gchar *id, GError **error);

/* Every readable item, oldest first (by created, then id). Unreadable files are reported on
 * stderr and skipped. With no queue directory the array is empty. Free with g_ptr_array_unref. */
GPtrArray *am_queue_list (const gchar *state_dir, GError **error);

/* How many items are waiting to be sent (status queued; failed items are not counted). With no queue
 * directory, 0. */
gboolean am_queue_count_waiting (const gchar *state_dir, guint *count, GError **error);

/* Remove an item's file. */
gboolean am_queue_discard (const gchar *state_dir, const gchar *id, GError **error);

/* Seconds to wait before attempt number attempts+1, after attempts failed tries:
 * 60, 120, 240 and so on, capped at six hours. attempts is at least 1. */
gint64 am_queue_backoff_seconds (guint attempts);

/* Send every queued item whose next_attempt is not after now (Unix time), oldest first.
 * A success removes the item. A transient failure (network or temporary) records the error and
 * schedules the next attempt with am_queue_backoff_seconds. An authentication failure records
 * the error and stops the run, leaving the rest queued. Any other failure marks the item
 * failed, so it is not resent. Items marked failed are never sent. Returns FALSE only when the
 * queue itself cannot be read or written, with error set. */
gboolean am_queue_flush (const gchar *state_dir, AmQueueSendFunc send, gpointer user_data, gint64 now,
                         AmQueueFlushResult *result, GError **error);

G_END_DECLS
