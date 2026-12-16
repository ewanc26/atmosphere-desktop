#include <glib.h>
#include "sync.h"
#include "am-test-util.h"

static void
test_stubs (void)
{
  GError *error = NULL;
  AmSyncPaths paths = {0};
  AmSyncResult result = {0};

  g_assert_null (am_sync_paths_default (&error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  am_sync_paths_free (NULL);
  g_assert_null (am_sync_paths_state_file (&paths));
  g_assert_null (am_sync_paths_avatar_file (&paths));
  g_assert_null (am_sync_paths_lock_file (&paths));
  g_assert_null (am_sync_paths_face (&paths));
  g_assert_null (am_sync_paths_face_icon (&paths));
  am_sync_result_clear (&result);
  g_assert_null (am_sync_sha256 (NULL, 0));
  g_assert_null (am_sync_file_sha256 ("/tmp/face", &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_sync_atomic_write ("/tmp/face", NULL, 0, 0644, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_sync_load_state (&paths, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_sync_save_state (&paths, NULL, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_null (am_sync_normalise_name ("Alice"));
  g_assert_null (am_sync_prepare_image (NULL, 0, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
  g_assert_false (am_sync_run ("did:plc:x", NULL, NULL, &paths, TRUE, FALSE, &result, &error));
  AM_ASSERT_NOT_IMPLEMENTED (error);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/sync/stubs-not-implemented", test_stubs);
  return g_test_run ();
}
