#pragma once

#include "columns.h"

typedef struct {
    GFile *left;
    GFile *right;
    int divider;
    gboolean active_right;
} FmSavedTab;

typedef struct {
    Column sort_column;
    GtkSortType sort_order;
    gboolean grid;
    int grid_zoom;
} FmFolderView;

enum { FM_GRID_ZOOM_MIN = 50, FM_GRID_ZOOM_DEFAULT = 100, FM_GRID_ZOOM_MAX = 250, FM_GRID_ZOOM_STEP = 25 };

FmSavedTab *fm_saved_tab_new(GFile *left, GFile *right, int divider, gboolean active_right);
GPtrArray *fm_session_load(GKeyFile *settings, guint *active);
void fm_session_save(GKeyFile *settings, GPtrArray *tabs, guint active);
GPtrArray *fm_session_new(void);
void fm_session_sanitize(GKeyFile *settings);

FmFolderView fm_folder_view_default(void);
FmFolderView fm_folder_view_load(GKeyFile *settings, GFile *folder);
void fm_folder_view_save(GKeyFile *settings, GFile *folder, const FmFolderView *view);
