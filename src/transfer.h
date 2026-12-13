#pragma once

#include <gio/gio.h>

#define FM_ITEM_ATTRIBUTES "standard::name,standard::type,standard::size,standard::symlink-target," \
    "id::file,id::filesystem,etag::value,unix::device,unix::inode,unix::mode,unix::nlink," \
    "time::modified,time::modified-usec,time::modified-nsec,time::created,time::created-nsec," \
    "time::changed,time::changed-usec,time::changed-nsec"

/* Keep the displayed entry's no-follow snapshot with the selected GFile. */
GFile *fm_selected_file(GFile *folder, GFileInfo *entry);
gboolean fm_selection_matches(GFile *selected, GFileInfo *current);
gboolean fm_check_selection(GFile *selected, GError **error);
gboolean fm_valid_name(const char *name);
gboolean fm_rename_selected(GFile *file, const char *display_name, GError **error);

typedef enum { FM_TRANSFER_COPYING, FM_TRANSFER_VERIFYING, FM_TRANSFER_FINISHING } FmTransferPhase;
typedef enum { FM_TRANSFER_FAILED, FM_TRANSFER_DONE } FmTransferOutcome;
typedef enum { FM_TRANSFER_COPY, FM_TRANSFER_MOVE, FM_TRANSFER_COPY_OR_DUPLICATE } FmTransferMode;

typedef void (*FmTransferProgress)(GFile *, FmTransferPhase, goffset, goffset, gpointer);
typedef gboolean (*FmBuildOutput)(int, const char *, gpointer, GError **);

/* DONE can include a sync or cleanup warning in error. */
FmTransferOutcome fm_transfer_file(GFile *file, GFile *folder, FmTransferMode mode, GCancellable *cancellable,
                                   FmTransferProgress progress, gpointer data, GError **error);
FmTransferOutcome fm_transfer_generate(GFile *folder, const char *name, GFileType type, gboolean number_conflicts,
                                       FmBuildOutput build, gpointer data, GCancellable *cancellable,
                                       FmTransferProgress progress, gpointer progress_data, GError **error);
gboolean fm_transfer_has_pending_moves(void);
char *fm_transfer_resume_moves(GCancellable *cancellable);
gboolean fm_delete_permanently(GFile *file, GError **error);
