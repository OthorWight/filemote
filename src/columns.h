#pragma once

#include "files.h"

typedef enum {
    COL_NAME, COL_SIZE, COL_TYPE, COL_MODIFIED, COL_EXTENSION, COL_CREATED,
    COL_ACCESSED, COL_CHANGED, COL_ALLOCATED, COL_MIME, COL_OWNER, COL_GROUP,
    COL_PERMISSIONS, COL_PATH, COL_LINK_TARGET, COL_INODE, COL_HARD_LINKS,
    COL_COUNT, COL_GRID
} Column;

typedef struct {
    const char *id;
    const char *title;
    int width;
} FmColumnSpec;

typedef struct {
    Column order[COL_COUNT];
    guint visible;
} FmColumnLayout;

extern const FmColumnSpec fm_column_specs[COL_COUNT];

FmColumnLayout fm_columns_default(void);
guint fm_columns_visible(const FmColumnLayout *layout, gboolean compact);
void fm_columns_load(FmColumnLayout *layout, GKeyFile *settings);
void fm_columns_save(const FmColumnLayout *layout, GKeyFile *settings);
void fm_columns_index_file(GFileInfo *info);
int fm_column_compare(gconstpointer left, gconstpointer right, gpointer data);
char *fm_column_text(Column column, GFileInfo *info, GFile *folder);

GtkPopover *fm_columns_picker(const FmColumnLayout *layout, gboolean compact,
                             void (*apply)(const FmColumnLayout *, gpointer), gpointer data);
