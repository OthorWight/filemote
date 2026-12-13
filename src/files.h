#pragma once

#include <gtk/gtk.h>

#include "archive-ops.h"

#define FM_FILE_ATTRIBUTES \
    FM_ITEM_ATTRIBUTES ",standard::display-name," \
    "standard::content-type,standard::symbolic-icon,standard::is-hidden," \
    "standard::is-symlink,standard::allocated-size,access::can-delete," \
    "time::created-usec,time::access,time::access-usec," \
    "owner::user,owner::group,unix::uid,unix::gid"

typedef enum {
    FM_NEW_FOLDER,
    FM_NEW_FILE,
    FM_RENAME,
    FM_COPY,
    FM_COPY_OR_DUPLICATE,
    FM_MOVE,
    FM_TRASH,
    FM_DELETE,
    FM_COMPRESS,
    FM_EXTRACT
} FmOperationKind;

typedef void (*FmOperationProgress)(guint, guint, GFile *, FmTransferPhase, goffset, goffset, gpointer);

typedef struct {
    FmOperationKind kind;
    GFile *folder;
    GPtrArray *files;
    char *name;
    FmArchiveFormat archive_format;
    FmExtractionBudget extraction;
    FmOperationProgress progress;
    gpointer progress_data;
} FmOperation;

typedef struct {
    guint completed;
    guint warnings, cancelled;
    GPtrArray *failed;
    char *message;
} FmOperationResult;

typedef enum {
    FM_PREVIEW_FILE,
    FM_PREVIEW_ARCHIVE,
    FM_PREVIEW_FOLDER
} FmPreviewKind;

typedef struct {
    FmPreviewKind kind;
    gboolean show_hidden;
} FmPreviewOptions;

typedef struct {
    GdkPixbuf *image;
    char *text;
    GPtrArray *paths;
    gboolean truncated;
    gboolean video;
} FmPreview;

GPtrArray *fm_list_files(GFile *folder, GCancellable *cancellable, GError **error);
GFileInfo *fm_entry_info(GFileInfo *row);
char *fm_location_label(GFile *file);
char *fm_file_type(GFileInfo *info);
char *fm_modified_label(GFileInfo *info, const char *format);
char *fm_fold_text(const char *text);
/* Both matchers expect a folded query. Only fm_matches() folds the text. */
gboolean fm_matches_folded(const char *text, const char *query);
gboolean fm_matches(const char *text, const char *query);
GHashTable *fm_network_mount_paths(void);

gboolean fm_operation_affects_folder(const FmOperation *operation, GFile *folder);
void fm_operation_free(FmOperation *operation);
guint fm_operation_count(const FmOperation *operation);
void fm_operation_result_free(FmOperationResult *result);
void fm_operation_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable);

void fm_preview_free(FmPreview *preview);
void fm_preview_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable);
