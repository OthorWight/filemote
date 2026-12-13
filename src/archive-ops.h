#pragma once

#include "transfer.h"

typedef enum {
    FM_ARCHIVE_ZIP,
    FM_ARCHIVE_TAR_GZIP
} FmArchiveFormat;

enum { FM_PREVIEW_LIMIT = 1000, FM_PREVIEW_NAME_BYTES = 1024 * 1024 };

#define FM_EXTRACT_BYTE_LIMIT (G_GUINT64_CONSTANT(4) << 30)
#define FM_EXTRACT_ENTRY_LIMIT 100000

/* Zero-initialize once per selection. Only the extraction worker updates it. */
typedef struct {
    guint64 entries, output_bytes, verified_bytes;
    gboolean approved;
    gboolean (*confirm)(GFile *, const char *, GCancellable *, gpointer);
    gpointer data;
} FmExtractionBudget;

gboolean fm_archive_can_extract(const char *name);
const char *fm_archive_extension(FmArchiveFormat format);
GPtrArray *fm_archive_list_paths(GFile *file, GCancellable *cancellable, gboolean *truncated, GError **error);

FmTransferOutcome fm_archive_compress(GPtrArray *files, GFile *folder, const char *name,
                                       FmArchiveFormat format, GCancellable *cancellable,
                                       FmTransferProgress progress, gpointer data, GError **error);
FmTransferOutcome fm_archive_extract(GFile *file, GFile *folder, FmExtractionBudget *budget, GCancellable *cancellable,
                                      FmTransferProgress progress, gpointer data, GError **error);
