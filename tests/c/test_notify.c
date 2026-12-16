#include <glib.h>
#include "notify.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;
  AmNotifyItem item = {0};

  am_notify_item_clear (&item);
  g_assert_null (am_notify_cursor_new ("/tmp", &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  am_notify_cursor_free (NULL);
  g_assert_null (am_notify_cursor_load (NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_notify_cursor_save (NULL, "2026-01-01T00:00:00.000Z", FALSE, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_notify_cursor_bind (NULL, "did:plc:x", &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_notify_cursor_reset (NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_notify_describe (NULL, "https://bsky.app", &item, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_notify_summary_item (NULL, "https://bsky.app", &item, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_cmpuint (am_notify_urgency_for ("mention"), ==, 0);
  g_assert_false (am_notify_is_muted (NULL, "like"));
  g_assert_false (am_notify_in_quiet_hours (NULL, NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_notify_desktop_dnd (FALSE, NULL, NULL));
  g_assert_cmpint (am_notify_poll (NULL, NULL, "https://bsky.app", FALSE, &error), ==, 0);
  AM_ASSERT_NOT_IMPLEMENTED (error);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/notify/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
