/* Example plugin (docs/plugins.md): drops a notification whose text contains the word
 * "spoiler", in any case, and keeps the rest. Protocol 1: one JSON line in on stdin,
 * one JSON line out on stdout. Built by meson only for the plugin test. */
#include <stdio.h>
#include <string.h>
#include <glib.h>
#include <json-glib/json-glib.h>

#define FILTER_WORD "spoiler"
#define EXAMPLE_LINE_MAX 8192

int
main (void)
{
  gchar line[EXAMPLE_LINE_MAX];
  JsonParser *parser;
  gboolean drop = FALSE;

  if (fgets (line, sizeof line, stdin) == NULL)
    return 1;
  parser = json_parser_new ();
  if (json_parser_load_from_data (parser, line, -1, NULL))
    {
      JsonNode *root = json_parser_get_root (parser);

      if (root != NULL && JSON_NODE_HOLDS_OBJECT (root))
        {
          JsonObject *obj = json_node_get_object (root);

          if (json_object_has_member (obj, "text"))
            {
              JsonNode *text = json_object_get_member (obj, "text");

              if (JSON_NODE_HOLDS_VALUE (text) && json_node_get_value_type (text) == G_TYPE_STRING)
                {
                  gchar *lower = g_ascii_strdown (json_node_get_string (text), -1);

                  drop = strstr (lower, FILTER_WORD) != NULL;
                  g_free (lower);
                }
            }
        }
    }
  g_object_unref (parser);
  printf ("{\"protocol\":1,\"decision\":\"%s\"}\n", drop ? "drop" : "keep");
  return 0;
}
