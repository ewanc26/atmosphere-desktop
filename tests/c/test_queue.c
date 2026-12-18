/*
 * The offline posting queue (queue.c): the round trip, the file modes, the backoff schedule,
 * the rules for authentication and rejected posts (no retry), the idempotency key kept across
 * retries, and discard. Every send is an injected fake, so nothing reaches the network, and every
 * case uses a scratch state directory under the temporary directory.
 */
#define _DEFAULT_SOURCE  /* symlink is POSIX, not C11 */

#include <glib.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include "queue.h"

/* What the fake send does with each call. */
typedef enum
{
  SEND_OK,
  SEND_NETWORK,
  SEND_AUTH,
  SEND_REJECT
} FakeMode;

typedef struct
{
  FakeMode mode;     /* what every call does */
  guint calls;       /* how many sends were attempted */
  GPtrArray *keys;   /* the idempotency key of each attempt, in order (gchar *) */
} Fake;

static gchar *
scratch_root (void)
{
  GError *error = NULL;
  gchar *root = g_dir_make_tmp ("am-queue-XXXXXX", &error);

  g_assert_no_error (error);
  return root;
}

/* Remove a scratch tree. Symbolic links are removed themselves, never followed. */
static void
remove_tree (const gchar *path)
{
  if (g_file_test (path, G_FILE_TEST_IS_DIR) && !g_file_test (path, G_FILE_TEST_IS_SYMLINK))
    {
      GDir *d = g_dir_open (path, 0, NULL);
      const gchar *name;

      if (d != NULL)
        {
          while ((name = g_dir_read_name (d)) != NULL)
            {
              gchar *child = g_build_filename (path, name, NULL);

              remove_tree (child);
              g_free (child);
            }
          g_dir_close (d);
        }
      g_rmdir (path);
    }
  else
    g_unlink (path);
}

static gchar *
queue_dir (const gchar *root)
{
  return g_build_filename (root, "queue", NULL);
}

static gchar *
item_file (const gchar *root, const gchar *id)
{
  gchar *dir = queue_dir (root);
  gchar *name = g_strconcat (id, ".json", NULL);
  gchar *path = g_build_filename (dir, name, NULL);

  g_free (dir);
  g_free (name);
  return path;
}

static guint
mode_of (const gchar *path)
{
  struct stat st;

  g_assert_cmpint (g_stat (path, &st), ==, 0);
  return st.st_mode & 0777;
}

static gboolean
fake_send (const AmQueueItem *item, gchar **uri, gpointer user_data, GError **error)
{
  Fake *f = user_data;

  f->calls++;
  g_ptr_array_add (f->keys, g_strdup (item->key));
  switch (f->mode)
    {
    case SEND_OK:
      *uri = g_strdup_printf ("at://did:plc:fake/app.bsky.feed.post/%s", item->key);
      return TRUE;
    case SEND_NETWORK:
      g_set_error (error, AM_ERROR, AM_ERROR_NETWORK, "offline");
      return FALSE;
    case SEND_AUTH:
      g_set_error (error, AM_ERROR, AM_ERROR_AUTH, "not signed in");
      return FALSE;
    case SEND_REJECT:
      g_set_error (error, AM_ERROR, AM_ERROR_XRPC, "HTTP 400 InvalidRecord");
      return FALSE;
    }
  return FALSE;
}

static Fake *
fake_new (FakeMode mode)
{
  Fake *f = g_new0 (Fake, 1);

  f->mode = mode;
  f->keys = g_ptr_array_new_with_free_func (g_free);
  return f;
}

static void
fake_free (Fake *f)
{
  g_ptr_array_unref (f->keys);
  g_free (f);
}

/* A fixed clock: flush is given its time, so no case waits. */
#define T0 1800000000

static void
test_round_trip (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmQueueItem *added;
  AmQueueItem *loaded;
  GPtrArray *items;
  gchar *dir;
  gchar *path;

  added = am_queue_add (root, "hello from the queue, café", &error);
  g_assert_no_error (error);
  g_assert_nonnull (added);
  g_assert_cmpstr (added->status, ==, AM_QUEUE_QUEUED);
  g_assert_cmpuint (added->attempts, ==, 0);
  g_assert_nonnull (added->key);
  g_assert_cmpuint (strlen (added->key), >, 0);

  loaded = am_queue_load (root, added->id, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (loaded->id, ==, added->id);
  g_assert_cmpstr (loaded->text, ==, "hello from the queue, café");
  g_assert_cmpstr (loaded->created, ==, added->created);
  g_assert_cmpstr (loaded->key, ==, added->key);
  g_assert_cmpint (loaded->next_attempt, ==, added->next_attempt);
  g_assert_null (loaded->last_error);
  am_queue_item_free (loaded);

  items = am_queue_list (root, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (items->len, ==, 1);
  g_ptr_array_unref (items);

  dir = queue_dir (root);
  path = item_file (root, added->id);
  g_assert_cmpuint (mode_of (dir), ==, 0700);
  g_assert_cmpuint (mode_of (path), ==, 0600);
  g_free (path);
  g_free (dir);

  am_queue_item_free (added);
  remove_tree (root);
  g_free (root);
}

static void
test_empty_list_has_no_directory (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  GPtrArray *items = am_queue_list (root, &error);

  g_assert_no_error (error);
  g_assert_cmpuint (items->len, ==, 0);
  g_ptr_array_unref (items);
  remove_tree (root);
  g_free (root);
}

static void
test_loose_file_refused (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmQueueItem *added = am_queue_add (root, "private", &error);
  gchar *path;
  AmQueueItem *loaded;

  g_assert_no_error (error);
  path = item_file (root, added->id);
  g_assert_cmpint (g_chmod (path, 0644), ==, 0);
  loaded = am_queue_load (root, added->id, &error);
  g_assert_null (loaded);
  g_assert_error (error, AM_ERROR, AM_ERROR_FAILED);
  g_clear_error (&error);

  g_free (path);
  am_queue_item_free (added);
  remove_tree (root);
  g_free (root);
}

static void
test_discard (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmQueueItem *added = am_queue_add (root, "discard me", &error);
  GPtrArray *items;

  g_assert_no_error (error);
  g_assert_true (am_queue_discard (root, added->id, &error));
  g_assert_no_error (error);
  items = am_queue_list (root, &error);
  g_assert_cmpuint (items->len, ==, 0);
  g_ptr_array_unref (items);
  g_assert_null (am_queue_load (root, added->id, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_FAILED);
  g_clear_error (&error);

  /* Discarding what is not there is an error, not a silent success. */
  g_assert_false (am_queue_discard (root, added->id, &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_FAILED);
  g_clear_error (&error);

  am_queue_item_free (added);
  remove_tree (root);
  g_free (root);
}

static void
test_bad_ids_refused (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;

  g_assert_null (am_queue_load (root, "../etc", &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
  g_assert_false (am_queue_discard (root, "a/b", &error));
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
  remove_tree (root);
  g_free (root);
}

static void
test_backoff_schedule (void)
{
  g_assert_cmpint (am_queue_backoff_seconds (1), ==, 60);
  g_assert_cmpint (am_queue_backoff_seconds (2), ==, 120);
  g_assert_cmpint (am_queue_backoff_seconds (3), ==, 240);
  g_assert_cmpint (am_queue_backoff_seconds (4), ==, 480);
  g_assert_cmpint (am_queue_backoff_seconds (0), ==, 60);
  g_assert_cmpint (am_queue_backoff_seconds (9), ==, 15360);
  /* Capped at six hours (21600 seconds), however many attempts there have been. */
  g_assert_cmpint (am_queue_backoff_seconds (10), ==, 21600);
  g_assert_cmpint (am_queue_backoff_seconds (500), ==, 21600);
}

static void
test_transient_failure_backs_off (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmQueueItem *added = am_queue_add (root, "retry me", &error);
  Fake *f = fake_new (SEND_NETWORK);
  AmQueueFlushResult result;
  AmQueueItem *q;

  g_assert_no_error (error);
  g_assert_true (am_queue_flush (root, fake_send, f, T0, &result, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->calls, ==, 1);
  g_assert_cmpuint (result.retried, ==, 1);
  g_assert_cmpuint (result.sent, ==, 0);
  g_assert_false (result.stopped_auth);

  q = am_queue_load (root, added->id, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (q->status, ==, AM_QUEUE_QUEUED);
  g_assert_cmpuint (q->attempts, ==, 1);
  g_assert_cmpint (q->next_attempt, ==, T0 + 60);
  g_assert_cmpstr (q->last_error, ==, "offline");
  am_queue_item_free (q);

  /* Too early: nothing is sent. */
  g_assert_true (am_queue_flush (root, fake_send, f, T0 + 59, &result, &error));
  g_assert_cmpuint (f->calls, ==, 1);
  g_assert_cmpuint (result.retried, ==, 0);

  /* Due: sent again, the next wait doubles. */
  g_assert_true (am_queue_flush (root, fake_send, f, T0 + 60, &result, &error));
  g_assert_cmpuint (f->calls, ==, 2);
  q = am_queue_load (root, added->id, &error);
  g_assert_cmpuint (q->attempts, ==, 2);
  g_assert_cmpint (q->next_attempt, ==, T0 + 60 + 120);
  am_queue_item_free (q);

  fake_free (f);
  am_queue_item_free (added);
  remove_tree (root);
  g_free (root);
}

static void
test_idempotency_key_reused_across_retries (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmQueueItem *added = am_queue_add (root, "exactly once", &error);
  Fake *f = fake_new (SEND_NETWORK);
  AmQueueFlushResult result;
  guint i;

  g_assert_no_error (error);
  for (i = 0; i < 3; i++)
    g_assert_true (am_queue_flush (root, fake_send, f, T0 + (gint64) i * 100000, &result, &error));

  g_assert_cmpuint (f->calls, ==, 3);
  for (i = 0; i < f->keys->len; i++)
    g_assert_cmpstr (g_ptr_array_index (f->keys, i), ==, added->key);

  fake_free (f);
  am_queue_item_free (added);
  remove_tree (root);
  g_free (root);
}

static void
test_success_removes_item (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmQueueItem *added = am_queue_add (root, "send me", &error);
  Fake *f = fake_new (SEND_OK);
  AmQueueFlushResult result;
  GPtrArray *items;

  g_assert_no_error (error);
  g_assert_true (am_queue_flush (root, fake_send, f, T0, &result, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (result.sent, ==, 1);
  g_assert_cmpuint (f->calls, ==, 1);
  g_assert_cmpstr (g_ptr_array_index (f->keys, 0), ==, added->key);
  items = am_queue_list (root, &error);
  g_assert_cmpuint (items->len, ==, 0);
  g_ptr_array_unref (items);

  /* A later flush has nothing to send. */
  g_assert_true (am_queue_flush (root, fake_send, f, T0 + 1000000, &result, &error));
  g_assert_cmpuint (f->calls, ==, 1);

  fake_free (f);
  am_queue_item_free (added);
  remove_tree (root);
  g_free (root);
}

static void
test_auth_failure_stops_without_retry (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmQueueItem *first = am_queue_add (root, "first", &error);
  AmQueueItem *second = am_queue_add (root, "second", &error);
  Fake *f = fake_new (SEND_AUTH);
  AmQueueFlushResult result;
  AmQueueItem *q;

  g_assert_no_error (error);
  g_assert_true (am_queue_flush (root, fake_send, f, T0, &result, &error));
  g_assert_no_error (error);
  g_assert_true (result.stopped_auth);
  g_assert_cmpuint (result.retried, ==, 0);
  g_assert_cmpuint (result.rejected, ==, 0);
  /* The run stops at the first authentication failure: the second post is not tried. */
  g_assert_cmpuint (f->calls, ==, 1);

  /* The item stays queued, with the error recorded and no backoff scheduled. */
  q = am_queue_load (root, first->id, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (q->status, ==, AM_QUEUE_QUEUED);
  g_assert_cmpuint (q->attempts, ==, 1);
  g_assert_cmpstr (q->last_error, ==, "not signed in");
  g_assert_cmpint (q->next_attempt, ==, first->next_attempt);
  am_queue_item_free (q);

  /* A flush that the user starts later tries again, once per run, and stops at the same failure. */
  g_assert_true (am_queue_flush (root, fake_send, f, T0 + 10000000, &result, &error));
  g_assert_cmpuint (f->calls, ==, 2);
  g_assert_true (result.stopped_auth);

  fake_free (f);
  am_queue_item_free (first);
  am_queue_item_free (second);
  remove_tree (root);
  g_free (root);
}

static void
test_rejected_post_is_not_resent (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmQueueItem *added = am_queue_add (root, "refused", &error);
  Fake *f = fake_new (SEND_REJECT);
  AmQueueFlushResult result;
  AmQueueItem *q;
  GPtrArray *items;

  g_assert_no_error (error);
  g_assert_true (am_queue_flush (root, fake_send, f, T0, &result, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (result.rejected, ==, 1);
  g_assert_cmpuint (result.retried, ==, 0);
  g_assert_false (result.stopped_auth);

  q = am_queue_load (root, added->id, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (q->status, ==, AM_QUEUE_FAILED);
  g_assert_cmpstr (q->last_error, ==, "HTTP 400 InvalidRecord");
  am_queue_item_free (q);

  /* Far in the future, a flush does not send it again, and it stays visible in the list. */
  g_assert_true (am_queue_flush (root, fake_send, f, T0 + 100000000, &result, &error));
  g_assert_cmpuint (f->calls, ==, 1);
  g_assert_cmpuint (result.rejected, ==, 0);
  items = am_queue_list (root, &error);
  g_assert_cmpuint (items->len, ==, 1);
  g_ptr_array_unref (items);

  fake_free (f);
  am_queue_item_free (added);
  remove_tree (root);
  g_free (root);
}

static void
test_order_is_oldest_first (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  AmQueueItem *a = am_queue_add (root, "a", &error);
  AmQueueItem *b;
  GPtrArray *items;

  g_assert_no_error (error);
  /* Created times have whole-second resolution: wait so the order is by time, not by id. */
  g_usleep (1100000);
  b = am_queue_add (root, "b", &error);
  g_assert_no_error (error);

  items = am_queue_list (root, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (items->len, ==, 2);
  g_assert_cmpstr (((AmQueueItem *) g_ptr_array_index (items, 0))->text, ==, "a");
  g_assert_cmpstr (((AmQueueItem *) g_ptr_array_index (items, 1))->text, ==, "b");
  g_ptr_array_unref (items);

  am_queue_item_free (a);
  am_queue_item_free (b);
  remove_tree (root);
  g_free (root);
}

/* The count the composer shows: queued items only, so a refused post is not counted as waiting. */
static void
test_count_waiting (void)
{
  gchar *root = scratch_root ();
  GError *error = NULL;
  guint count = 99;
  AmQueueItem *added;
  Fake *f;
  AmQueueFlushResult result;

  g_assert_true (am_queue_count_waiting (root, &count, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (count, ==, 0);

  added = am_queue_add (root, "one", &error);
  g_assert_no_error (error);
  am_queue_item_free (added);
  added = am_queue_add (root, "two", &error);
  g_assert_no_error (error);
  am_queue_item_free (added);
  g_assert_true (am_queue_count_waiting (root, &count, &error));
  g_assert_cmpuint (count, ==, 2);

  /* Both refused: they are marked failed, so nothing is waiting. */
  f = fake_new (SEND_REJECT);
  g_assert_true (am_queue_flush (root, fake_send, f, T0, &result, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (result.rejected, ==, 2);
  g_assert_true (am_queue_count_waiting (root, &count, &error));
  g_assert_cmpuint (count, ==, 0);
  fake_free (f);

  remove_tree (root);
  g_free (root);
}


int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/queue/round-trip", test_round_trip);
  g_test_add_func ("/queue/empty-list", test_empty_list_has_no_directory);
  g_test_add_func ("/queue/loose-file-refused", test_loose_file_refused);
  g_test_add_func ("/queue/discard", test_discard);
  g_test_add_func ("/queue/bad-ids", test_bad_ids_refused);
  g_test_add_func ("/queue/backoff", test_backoff_schedule);
  g_test_add_func ("/queue/transient-backoff", test_transient_failure_backs_off);
  g_test_add_func ("/queue/idempotency-key", test_idempotency_key_reused_across_retries);
  g_test_add_func ("/queue/success", test_success_removes_item);
  g_test_add_func ("/queue/auth-stops", test_auth_failure_stops_without_retry);
  g_test_add_func ("/queue/rejected", test_rejected_post_is_not_resent);
  g_test_add_func ("/queue/order", test_order_is_oldest_first);
  g_test_add_func ("/queue/count-waiting", test_count_waiting);
  return g_test_run ();
}
