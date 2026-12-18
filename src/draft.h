/* The local draft store (issue #18, slice 1): one JSON file per draft in the state
 * directory's drafts/ subdirectory. Nothing here leaves the machine, and no credential is
 * ever stored. Directories are 0700, files 0600, and every save replaces the file
 * atomically. Images are referenced by absolute path; the file is not copied. */
#pragma once

#include <glib.h>
#include "am-error.h"

G_BEGIN_DECLS

typedef struct
{
  gchar *path;   /* absolute path of the image file the user chose */
  gchar *alt;    /* alt text, may be NULL */
} AmDraftImage;

typedef struct
{
  gchar *id;          /* a plain token: letters, digits, '-' and '_', up to 64 characters */
  gchar *text;        /* UTF-8, may be empty */
  gchar *created;     /* ISO 8601 UTC, set on the first save */
  gchar *updated;     /* ISO 8601 UTC, set on every save */
  GPtrArray *images;  /* AmDraftImage *, in order */
} AmDraft;

/* A new, empty draft. Free with am_draft_free. */
AmDraft *am_draft_new (void);
void am_draft_free (AmDraft *draft);

/* Append an image reference. path must be absolute; alt may be NULL. */
void am_draft_add_image (AmDraft *draft, const gchar *path, const gchar *alt);

/* Whether id is a plain token: no '/', no '.', nothing outside letters, digits, '-' and '_'. */
gboolean am_draft_id_valid (const gchar *id);

/* Save the draft under state_dir. A draft with no id gets a new one. On success the id,
 * created and updated fields are set on draft. */
gboolean am_draft_save (const gchar *state_dir, AmDraft *draft, GError **error);

/* Read one draft, or NULL with error set. A file readable by group or others, a symlink,
 * or a file whose id does not match its name is refused. */
AmDraft *am_draft_load (const gchar *state_dir, const gchar *id, GError **error);

/* Every readable draft, newest first. A file that cannot be read is reported on stderr and
 * skipped. Files that are not drafts are ignored. With no drafts directory, the array is
 * empty. Free with g_ptr_array_unref. */
GPtrArray *am_draft_list (const gchar *state_dir, GError **error);

/* Delete a draft's file. */
gboolean am_draft_discard (const gchar *state_dir, const gchar *id, GError **error);

/* The draft the composer restores: the newest of drafts (as am_draft_list orders them) whose text is not
 * blank, or NULL. Pure: it reads nothing, so it is tested without a state directory. Borrowed from drafts. */
const AmDraft *am_draft_restore_candidate (const GPtrArray *drafts);

/* The restore candidate read from state_dir, as a new draft (free with am_draft_free). NULL with no
 * candidate, and NULL with error set when the store cannot be read. */
AmDraft *am_draft_restore (const gchar *state_dir, GError **error);

G_END_DECLS
