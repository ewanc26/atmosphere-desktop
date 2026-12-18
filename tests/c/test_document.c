/*
 * The standard.site document record: its fields, the path and the refusals that stop
 * a record being written. No network: publishing itself is covered by the CLI and the
 * fake PDS tests.
 */
#include <glib.h>

#include "document.h"

#define PUBLISHED "2026-12-18T00:00:00.000Z"

static void
test_record_has_metadata_only (void)
{
  g_autoptr (GVariant) record = NULL;
  const gchar *value = NULL;
  GError *error = NULL;

  record = am_document_record_new ("Hello", "https://blog.example.com", "hello", PUBLISHED, &error);
  g_assert_no_error (error);
  g_assert_nonnull (record);
  g_assert_true (g_variant_lookup (record, "$type", "&s", &value));
  g_assert_cmpstr (value, ==, AM_DOCUMENT_COLLECTION);
  g_assert_true (g_variant_lookup (record, "title", "&s", &value));
  g_assert_cmpstr (value, ==, "Hello");
  g_assert_true (g_variant_lookup (record, "site", "&s", &value));
  g_assert_cmpstr (value, ==, "https://blog.example.com");
  g_assert_true (g_variant_lookup (record, "publishedAt", "&s", &value));
  g_assert_cmpstr (value, ==, PUBLISHED);
  g_assert_true (g_variant_lookup (record, "path", "&s", &value));
  g_assert_cmpstr (value, ==, "/hello");
  /* Only the fields above: no body or content field is ever written. */
  g_assert_cmpuint (g_variant_n_children (record), ==, 5);
}

static void
test_path_is_optional_and_rooted (void)
{
  g_autoptr (GVariant) record = NULL;
  const gchar *value = NULL;
  GError *error = NULL;

  record = am_document_record_new ("No path", "at://did:plc:abcdefghijklmnopqrstuvwx/site.standard.publication/3k",
                                   "", PUBLISHED, &error);
  g_assert_no_error (error);
  g_assert_false (g_variant_lookup (record, "path", "&s", &value));
  g_assert_cmpuint (g_variant_n_children (record), ==, 4);

  g_clear_pointer (&record, g_variant_unref);
  record = am_document_record_new ("Rooted", "https://blog.example.com", "/already", PUBLISHED, &error);
  g_assert_no_error (error);
  g_assert_true (g_variant_lookup (record, "path", "&s", &value));
  g_assert_cmpstr (value, ==, "/already");
}

static void
test_refuses_blank_title_and_bad_site (void)
{
  GError *error = NULL;
  g_autoptr (GVariant) record = NULL;

  record = am_document_record_new ("   ", "https://blog.example.com", NULL, PUBLISHED, &error);
  g_assert_null (record);
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);

  record = am_document_record_new ("T", "http://blog.example.com", NULL, PUBLISHED, &error);
  g_assert_null (record);
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);

  record = am_document_record_new ("T", "", NULL, PUBLISHED, &error);
  g_assert_null (record);
  g_assert_error (error, AM_ERROR, AM_ERROR_INVALID_INPUT);
  g_clear_error (&error);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/document/record-has-metadata-only", test_record_has_metadata_only);
  g_test_add_func ("/document/path-is-optional-and-rooted", test_path_is_optional_and_rooted);
  g_test_add_func ("/document/refuses-blank-title-and-bad-site", test_refuses_blank_title_and_bad_site);
  return g_test_run ();
}
