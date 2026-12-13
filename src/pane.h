#pragma once

#include "session.h"

typedef struct _FmPane FmPane;

typedef struct {
    void (*focused)(FmPane *, gpointer);
    void (*changed)(FmPane *, gpointer);
    void (*open)(FmPane *, GFile *, gpointer);
    void (*menu)(FmPane *, GtkWidget *, const GdkRectangle *, GFileInfo *, gpointer);
    gboolean (*can_receive)(gpointer);
    gboolean (*receive)(FmPane *, GPtrArray *, GFile *, FmTransferMode, gpointer);
    void (*report)(const char *, gpointer);
    void (*columns_changed)(FmPane *, const FmColumnLayout *, gpointer);
    FmFolderView (*folder_view)(GFile *, gpointer);
    void (*folder_view_changed)(FmPane *, GFile *, const FmFolderView *, gpointer);
    gpointer data;
} FmPaneCallbacks;

FmPane *fm_pane_new(GFile *initial, gboolean hidden, const FmPaneCallbacks *callbacks);
GtkWidget *fm_pane_widget(FmPane *pane);
GFile *fm_pane_location(FmPane *pane);
gboolean fm_pane_is_unavailable(FmPane *pane);
GFile *fm_pane_requested_location(FmPane *pane);
GFile *fm_pane_saved_location(FmPane *pane);
GFile *fm_pane_drop_folder(FmPane *pane, const char **filesystem);
void fm_pane_set_active(FmPane *pane, gboolean active);
void fm_pane_focus(FmPane *pane);
void fm_pane_focus_files(FmPane *pane);
gboolean fm_pane_type_select(FmPane *pane, GtkWidget *focus, guint key, GdkModifierType modifiers);

void fm_pane_go(FmPane *pane, GFile *location);
void fm_pane_back(FmPane *pane);
void fm_pane_forward(FmPane *pane);
void fm_pane_up(FmPane *pane);
void fm_pane_refresh(FmPane *pane);
gboolean fm_pane_mount_removed(FmPane *pane, GFile *root);
gboolean fm_pane_can_back(FmPane *pane);
gboolean fm_pane_can_forward(FmPane *pane);
void fm_pane_edit_location(FmPane *pane);
void fm_pane_dismiss_location_outside(FmPane *pane, GtkWidget *target);
void fm_pane_find(FmPane *pane);
void fm_pane_set_hidden(FmPane *pane, gboolean show);
void fm_pane_set_grid(FmPane *pane, gboolean grid);
gboolean fm_pane_is_grid(FmPane *pane);
int fm_pane_grid_zoom(FmPane *pane);
void fm_pane_set_grid_zoom(FmPane *pane, int zoom);
void fm_pane_show_sort(FmPane *pane);
void fm_pane_apply_folder_view(FmPane *pane, const FmFolderView *view);

guint fm_pane_count(FmPane *pane);
guint fm_pane_total(FmPane *pane);
guint fm_pane_unfiltered_count(FmPane *pane);
gboolean fm_pane_is_filtered(FmPane *pane);
GPtrArray *fm_pane_selection(FmPane *pane);
GFileInfo *fm_pane_single_info(FmPane *pane);
gboolean fm_pane_selection_is_archives(FmPane *pane);
void fm_pane_select_all(FmPane *pane);
void fm_pane_open_selection(FmPane *pane);
void fm_pane_show_menu(FmPane *pane);
guint fm_pane_selection_count(FmPane *pane);
gboolean fm_pane_selection_size(FmPane *pane, guint64 *size);
void fm_pane_set_compact(FmPane *pane, gboolean compact);
void fm_pane_apply_columns(FmPane *pane, const FmColumnLayout *layout);
void fm_pane_show_columns(FmPane *pane);
void fm_pane_popup_at(GtkPopover *popover, GtkWidget *parent, const GdkRectangle *position);
