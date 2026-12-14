#include "pane.h"
#include "uri.h"
#include "drag.h"

typedef enum { VISIT_NEW, VISIT_BACK, VISIT_FORWARD, VISIT_REFRESH, VISIT_UPDATE } Visit;
enum { COMPACT_NAME_WIDTH = 145, TYPEAHEAD_TIMEOUT_MS = 1200, MAX_UPDATED_FILES = 16 };
enum { MONITOR_DELAY_MS = 160, SCROLL_SETTLE_MS = 200, METADATA_INTERVAL_MS = 1000 };

typedef struct {
    GFile *folder;
    GPtrArray *changes;
    Visit visit;
    char *filesystem;
    guint hidden_count;
} Load;

struct _FmPane {
    FmPaneCallbacks callbacks;
    GtkWidget *root, *toolbar, *back_button, *forward_button, *up_button;
    GtkWidget *address, *crumb_scroller, *crumbs, *location_entry;
    GtkWidget *find_bar, *find_entry, *sort_button;
    GtkWidget *contents, *views, *list, *grid, *empty_icon, *empty_title, *empty_detail;
    GtkColumnViewColumn *columns[COL_COUNT];
    FmColumnLayout column_layout;
    guint column_reorder_source;
    gboolean compact, applying_columns;
    GListStore *files;
    GtkCustomFilter *filter;
    GtkFilterListModel *filtered;
    GtkSortListModel *sorted;
    GtkMultiSelection *selection;
    GtkAdjustment *grid_zoom;
    GSimpleAction *sort_by, *sort_direction;
    GFile *location, *requested;
    GFile *unavailable; /* Failed initial load or refresh. Keep the path for retry. */
    char *filesystem;
    GPtrArray *back, *forward;
    GFileMonitor *monitor;
    GPtrArray *changes;
    guint recent_rows[MAX_UPDATED_FILES], recent_count;
    GCancellable *loading;
    guint reload_source, hidden_count;
    gint64 scroll_until, next_metadata_update;
    char *query, *typeahead;
    gint64 typeahead_time;
    gboolean typeahead_one_key;
    gboolean hidden, grid_enabled, updating, applying_view, reload_all;
};

static void load_folder(FmPane *pane, GFile *folder, Visit visit);
static GPtrArray *selected_files(FmPane *pane, char **filesystem);

static GtkWidget *icon_button(const char *icon, const char *label)
{
    GtkWidget *button = gtk_button_new_from_icon_name(icon);
    gtk_widget_add_css_class(button, "flat");
    gtk_widget_set_focus_on_click(button, FALSE);
    gtk_widget_set_tooltip_text(button, label);
    gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
    return button;
}

static void clear_pending_changes(FmPane *pane)
{
    g_clear_handle_id(&pane->reload_source, g_source_remove);
    g_clear_pointer(&pane->changes, g_ptr_array_unref);
    pane->reload_all = FALSE;
}

static void cancel_load(FmPane *pane)
{
    if (pane->loading)
        g_cancellable_cancel(pane->loading);
    g_clear_object(&pane->loading);
    g_clear_object(&pane->requested);
    clear_pending_changes(pane);
}

static void stop_monitor(FmPane *pane)
{
    if (pane->monitor)
        g_file_monitor_cancel(pane->monitor);
    g_clear_object(&pane->monitor);
}

static void pane_free(FmPane *pane)
{
    cancel_load(pane);
    stop_monitor(pane);
    g_clear_handle_id(&pane->column_reorder_source, g_source_remove);
    g_clear_object(&pane->location);
    g_clear_object(&pane->unavailable);
    g_free(pane->filesystem);
    g_ptr_array_unref(pane->back);
    g_ptr_array_unref(pane->forward);
    g_object_unref(pane->selection);
    g_object_unref(pane->sorted);
    g_object_unref(pane->filtered);
    g_object_unref(pane->filter);
    g_object_unref(pane->files);
    g_object_unref(pane->grid_zoom);
    g_free(pane->query);
    g_free(pane->typeahead);
    g_free(pane);
}

static void clear_listing(FmPane *pane)
{
    /* Move focus off the row before GTK detaches it. Otherwise focus can
     * jump to the other pane when GTK looks for the next focusable widget. */
    GtkRoot *root = gtk_widget_get_root(pane->root);
    GtkWidget *focus = root ? gtk_root_get_focus(root) : NULL;
    if (focus && gtk_widget_is_ancestor(focus, pane->views))
        gtk_widget_grab_focus(pane->root);

    g_clear_pointer(&pane->filesystem, g_free);
    pane->typeahead_time = 0;
    pane->hidden_count = 0;
    gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(pane->selection));
    g_list_store_remove_all(pane->files);
}

static void update_view(FmPane *pane)
{
    if (pane->updating)
        return;

    gtk_widget_set_sensitive(pane->sort_button, pane->location && !pane->unavailable);
    gboolean populated = fm_pane_count(pane) > 0;
    gtk_stack_set_visible_child_name(GTK_STACK(pane->contents), populated ? "files" : "empty");
    if (!populated && pane->location && !pane->unavailable) {
        gboolean searching = fm_pane_is_filtered(pane);
        gboolean hidden = !searching && fm_pane_total(pane) > 0;
        gtk_image_set_from_icon_name(GTK_IMAGE(pane->empty_icon),
                                     searching ? "system-search-symbolic" : "folder-open-symbolic");
        gtk_label_set_text(GTK_LABEL(pane->empty_title),
                           searching ? "No matching files" : "This folder is empty");
        gtk_label_set_text(GTK_LABEL(pane->empty_detail),
                           searching ? "Try a different name." : hidden ? "Hidden files can be shown with Ctrl+." : "");
    }
    pane->callbacks.changed(pane, pane->callbacks.data);
}

static void change_selection(GtkSelectionModel *selection, guint position, guint count, gpointer data)
{
    (void) selection;
    (void) position;
    (void) count;
    update_view(data);
}

static const char *folded_name(GFileInfo *info)
{
    return g_object_get_data(G_OBJECT(info), "filemote-folded-name");
}

static gboolean filter_item(gpointer item, gpointer data)
{
    FmPane *pane = data;
    GFileInfo *info = item;
    if (!pane->hidden && g_file_info_get_is_hidden(info))
        return FALSE;
    return !fm_pane_is_filtered(pane) || fm_matches_folded(folded_name(info), pane->query);
}

static int directory_order(gconstpointer a, gconstpointer b, gpointer data)
{
    (void) data;
    gboolean left_dir = g_file_info_get_file_type(G_FILE_INFO((gpointer) a)) == G_FILE_TYPE_DIRECTORY;
    gboolean right_dir = g_file_info_get_file_type(G_FILE_INFO((gpointer) b)) == G_FILE_TYPE_DIRECTORY;
    return right_dir - left_dir;
}

static void select_position(FmPane *pane, guint position)
{
    if (position != GTK_INVALID_LIST_POSITION &&
        !gtk_selection_model_is_selected(GTK_SELECTION_MODEL(pane->selection), position))
        gtk_selection_model_select_item(GTK_SELECTION_MODEL(pane->selection), position, TRUE);
}

static void scroll_to_position(FmPane *pane, guint position, GtkListScrollFlags flags)
{
    if (pane->grid_enabled)
        gtk_grid_view_scroll_to(GTK_GRID_VIEW(pane->grid), position, flags, NULL);
    else
        gtk_column_view_scroll_to(GTK_COLUMN_VIEW(pane->list), position, NULL, flags, NULL);
}

static guint find_prefix(FmPane *pane, const char *text, gboolean advance)
{
    GListModel *model = G_LIST_MODEL(pane->sorted);
    guint count = g_list_model_get_n_items(model);
    g_autoptr(GtkBitset) selection = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(pane->selection));
    guint position = gtk_bitset_get_minimum(selection);
    if (position >= count)
        position = 0;
    else if (advance)
        position = (position + 1) % count;

    g_autofree char *prefix = fm_fold_text(text);
    for (guint i = 0; i < count; i++) {
        g_autoptr(GFileInfo) info = g_list_model_get_item(model, position);
        if (g_str_has_prefix(folded_name(info), prefix))
            return position;
        position = (position + 1) % count;
    }
    return GTK_INVALID_LIST_POSITION;
}

gboolean fm_pane_type_select(FmPane *pane, GtkWidget *focus, guint key, GdkModifierType modifiers)
{
    GtkWidget *view = pane->grid_enabled ? pane->grid : pane->list;
    if (focus != view && !gtk_widget_is_ancestor(focus, view))
        return FALSE;

    gunichar character = gdk_keyval_to_unicode(key);
    if ((modifiers & ~GDK_SHIFT_MASK) || !g_unichar_isprint(character)) {
        pane->typeahead_time = 0;
        return FALSE;
    }

    gint64 now = g_get_monotonic_time();
    gboolean typing = pane->typeahead_time &&
                      now - pane->typeahead_time < TYPEAHEAD_TIMEOUT_MS * G_TIME_SPAN_MILLISECOND;
    if (!typing && character == ' ')
        return FALSE;

    char input[7] = { 0 };
    g_unichar_to_utf8(character, input);
    const char *previous = typing ? pane->typeahead : "";
    gboolean cycling = typing && pane->typeahead_one_key &&
                       g_unichar_tolower(g_utf8_get_char(previous)) == g_unichar_tolower(character);
    g_autofree char *text = g_strconcat(previous, input, NULL);
    guint position = find_prefix(pane, cycling ? input : text, !typing || cycling);

    /* Keep repeated letters for names such as "aardvark", with a fallback
     * for typing a longer prefix after cycling through several matches. */
    if (position == GTK_INVALID_LIST_POSITION && typing && pane->typeahead_one_key && !cycling) {
        const char *next = g_utf8_next_char(previous);
        if (*next) {
            g_autofree char *first = g_strndup(previous, next - previous);
            g_free(text);
            text = g_strconcat(first, input, NULL);
            position = find_prefix(pane, text, FALSE);
        }
    }

    g_free(pane->typeahead);
    pane->typeahead = g_steal_pointer(&text);
    pane->typeahead_time = now;
    pane->typeahead_one_key = !typing || cycling;

    if (position != GTK_INVALID_LIST_POSITION)
        scroll_to_position(pane, position, GTK_LIST_SCROLL_SELECT | GTK_LIST_SCROLL_FOCUS);
    return TRUE;
}

static void row_menu(GtkGestureClick *gesture, int count, double x, double y, gpointer data)
{
    (void) count;
    GtkListItem *item = data;
    GtkWidget *cell = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    FmPane *pane = g_object_get_data(G_OBJECT(cell), "filemote-pane");
    pane->callbacks.focused(pane, pane->callbacks.data);
    select_position(pane, gtk_list_item_get_position(item));
    graphene_point_t from = GRAPHENE_POINT_INIT((float) x, (float) y), to;
    if (!gtk_widget_compute_point(cell, pane->views, &from, &to))
        return;

    GdkRectangle rectangle = { (int) to.x, (int) to.y, 1, 1 };
    pane->callbacks.menu(pane, pane->views, &rectangle, gtk_list_item_get_item(item), pane->callbacks.data);
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

static void resize_grid_tile(GtkAdjustment *adjustment, GtkWidget *tile)
{
    int zoom = (int) gtk_adjustment_get_value(adjustment);
    GtkImage *icon = g_object_get_data(G_OBJECT(tile), "filemote-icon");
    GtkLabel *label = g_object_get_data(G_OBJECT(tile), "filemote-label");
    int width = MAX(44, 18 + (44 * zoom + 50) / 100);
    gtk_image_set_pixel_size(icon, (36 * zoom + 50) / 100);
    gtk_label_set_max_width_chars(label, MAX(6, width / 8));
    gtk_widget_set_size_request(tile, width, -1);
}

static GtkListItem *file_item_at(FmPane *pane, double x, double y, GtkWidget **highlight)
{
    GtkWidget *hit = gtk_widget_pick(pane->contents, x, y, GTK_PICK_DEFAULT);
    for (GtkWidget *widget = hit; widget && widget != pane->contents; widget = gtk_widget_get_parent(widget)) {
        GtkListItem *item = g_object_get_data(G_OBJECT(widget), "filemote-list-item");
        if (item) {
            if (highlight)
                *highlight = widget;
            return item;
        }
        if (gtk_accessible_get_accessible_role(GTK_ACCESSIBLE(widget)) == GTK_ACCESSIBLE_ROLE_ROW) {
            /* The row can extend past the last visible column. */
            for (GtkWidget *cell = gtk_widget_get_first_child(widget); cell; cell = gtk_widget_get_next_sibling(cell)) {
                GtkWidget *content = gtk_widget_get_first_child(cell);
                item = content ? g_object_get_data(G_OBJECT(content), "filemote-list-item") : NULL;
                if (item) {
                    if (highlight)
                        *highlight = widget;
                    return item;
                }
            }
        }
    }
    return NULL;
}

static GdkContentProvider *prepare_file_drag(GtkDragSource *source, double x, double y, gpointer data)
{
    FmPane *pane = data;
    g_autoptr(GFile) folder = fm_pane_drop_folder(pane, NULL);
    GtkListItem *item = folder ? file_item_at(pane, x, y, NULL) : NULL;
    if (!item || gtk_list_item_get_position(item) == GTK_INVALID_LIST_POSITION)
        return NULL;

    select_position(pane, gtk_list_item_get_position(item));
    g_autofree char *filesystem = NULL;
    g_autoptr(GPtrArray) files = selected_files(pane, &filesystem);
    if (files->len) {
        GFileInfo *info = gtk_list_item_get_item(item);
        GIcon *icon = g_file_info_get_symbolic_icon(info);
        if (icon) {
            GtkIconTheme *theme = gtk_icon_theme_get_for_display(gtk_widget_get_display(pane->contents));
            g_autoptr(GtkIconPaintable) paintable = gtk_icon_theme_lookup_by_gicon(theme, icon, 32,
                gtk_widget_get_scale_factor(pane->contents), gtk_widget_get_direction(pane->contents), 0);
            gtk_drag_source_set_icon(source, GDK_PAINTABLE(paintable), 16, 16);
        }
    }
    return fm_file_drag_content(files, filesystem);
}

static GFile *resolve_pane_drop(double x, double y, const char **filesystem, GtkWidget **highlight, gpointer data)
{
    FmPane *pane = data;
    if (!pane->callbacks.can_receive(pane->callbacks.data))
        return NULL;
    g_autoptr(GFile) folder = fm_pane_drop_folder(pane, filesystem);
    if (!folder)
        return NULL;

    GtkWidget *row = NULL;
    GtkListItem *item = file_item_at(pane, x, y, &row);
    GFileInfo *info = item ? gtk_list_item_get_item(item) : NULL;
    if (info && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY) {
        *filesystem = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_ID_FILESYSTEM);
        *highlight = row;
        return g_file_get_child(folder, g_file_info_get_name(info));
    }
    *highlight = pane->contents;
    return g_steal_pointer(&folder);
}

static gboolean receive_pane_drop(GPtrArray *files, GFile *folder, FmTransferMode mode, gpointer data)
{
    FmPane *pane = data;
    return pane->callbacks.receive(pane, files, folder, mode, pane->callbacks.data);
}

static void column_setup(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    FmPane *pane = data;
    Column column = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(factory), "filemote-column"));
    GtkWidget *cell = gtk_box_new(column == COL_GRID ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL,
                                  column == COL_GRID ? 3 : 8);
    gtk_widget_add_css_class(cell, column == COL_GRID ? "file-tile" : "file-cell");
    GtkWidget *label = gtk_label_new(NULL);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gboolean numeric = column == COL_SIZE || column == COL_ALLOCATED ||
                       column == COL_INODE || column == COL_HARD_LINKS;
    gtk_label_set_xalign(GTK_LABEL(label), numeric ? 1.0f : 0.0f);
    gtk_widget_set_hexpand(label, TRUE);
    if (column == COL_NAME || column == COL_GRID) {
        GtkWidget *image = gtk_image_new();
        if (column == COL_NAME)
            gtk_image_set_pixel_size(GTK_IMAGE(image), 16);
        gtk_box_append(GTK_BOX(cell), image);
        g_object_set_data(G_OBJECT(cell), "filemote-icon", image);
    } else {
        gtk_widget_add_css_class(label, "file-metadata");
    }
    if (column == COL_GRID)
        gtk_label_set_xalign(GTK_LABEL(label), 0.5f);

    gtk_box_append(GTK_BOX(cell), label);
    g_object_set_data(G_OBJECT(cell), "filemote-label", label);
    g_object_set_data(G_OBJECT(cell), "filemote-pane", pane);
    g_object_set_data(G_OBJECT(cell), "filemote-list-item", item);
    if (column == COL_GRID) {
        resize_grid_tile(pane->grid_zoom, cell);
        g_signal_connect_object(pane->grid_zoom, "value-changed", G_CALLBACK(resize_grid_tile), cell, 0);
    }
    GtkGesture *right = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(right), GDK_BUTTON_SECONDARY);
    g_signal_connect(right, "pressed", G_CALLBACK(row_menu), item);
    gtk_widget_add_controller(cell, GTK_EVENT_CONTROLLER(right));
    gtk_list_item_set_child(item, cell);
}

static void column_bind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    FmPane *pane = data;
    Column column = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(factory), "filemote-column"));
    GFileInfo *info = gtk_list_item_get_item(item);
    GtkWidget *cell = gtk_list_item_get_child(item);
    GtkLabel *label = g_object_get_data(G_OBJECT(cell), "filemote-label");

    if (column == COL_NAME || column == COL_GRID) {
        GIcon *icon = g_file_info_get_symbolic_icon(info);
        GtkImage *image = g_object_get_data(G_OBJECT(cell), "filemote-icon");
        if (icon)
            gtk_image_set_from_gicon(image, icon);
        else
            gtk_image_set_from_icon_name(image, "text-x-generic-symbolic");
        if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY)
            gtk_widget_add_css_class(GTK_WIDGET(image), "folder-icon");
        else
            gtk_widget_remove_css_class(GTK_WIDGET(image), "folder-icon");
    }

    g_autofree char *value = fm_column_text(column, info, pane->location);
    gtk_label_set_text(label, value ? value : "—");
    gtk_widget_set_tooltip_text(cell, value);
}

static GtkListItemFactory *make_factory(FmPane *pane, Column column)
{
    GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
    g_object_set_data(G_OBJECT(factory), "filemote-column", GINT_TO_POINTER(column));
    g_signal_connect(factory, "setup", G_CALLBACK(column_setup), pane);
    g_signal_connect(factory, "bind", G_CALLBACK(column_bind), pane);
    return factory;
}

static void activate_position(FmPane *pane, guint position)
{
    g_autoptr(GFileInfo) info = g_list_model_get_item(G_LIST_MODEL(pane->sorted), position);
    if (!info || !pane->location)
        return;

    pane->callbacks.focused(pane, pane->callbacks.data);
    g_autoptr(GFile) file = g_file_get_child(pane->location, g_file_info_get_name(info));
    if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY)
        fm_pane_go(pane, file);
    else
        pane->callbacks.open(pane, file, pane->callbacks.data);
}

static void view_activated(GtkWidget *view, guint position, gpointer data)
{
    (void) view;
    activate_position(data, position);
}

static void pane_focused(GtkEventControllerFocus *controller, gpointer data)
{
    (void) controller;
    FmPane *pane = data;
    pane->callbacks.focused(pane, pane->callbacks.data);
}

static void pane_pressed(GtkGestureClick *gesture, int count, double x, double y, gpointer data)
{
    (void) gesture;
    (void) count;
    (void) x;
    (void) y;
    FmPane *pane = data;
    pane->typeahead_time = 0;
    pane->callbacks.focused(pane, pane->callbacks.data);
}

static void view_focus_left(GtkEventControllerFocus *controller, gpointer data)
{
    (void) controller;
    FmPane *pane = data;
    pane->typeahead_time = 0;
}

static void background_menu(GtkGestureClick *gesture, int count, double x, double y, gpointer data)
{
    (void) count;
    FmPane *pane = data;
    GtkWidget *target = gtk_widget_pick(pane->contents, x, y, GTK_PICK_DEFAULT);
    for (GtkWidget *widget = target; widget && widget != pane->contents;
         widget = gtk_widget_get_parent(widget)) {
        if (GTK_IS_SCROLLBAR(widget) || GTK_IS_BUTTON(widget))
            return;
    }

    pane->callbacks.focused(pane, pane->callbacks.data);
    gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(pane->selection));
    GdkRectangle position = { (int) x, (int) y, 1, 1 };
    pane->callbacks.menu(pane, pane->contents, &position, NULL, pane->callbacks.data);
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

static void view_scrolled(GtkAdjustment *adjustment, GtkWidget *root)
{
    (void) adjustment;
    FmPane *pane = g_object_get_data(G_OBJECT(root), "filemote-state");
    pane->scroll_until = g_get_monotonic_time() + SCROLL_SETTLE_MS * G_TIME_SPAN_MILLISECOND;
}

static GtkWidget *scroll_view(FmPane *pane, GtkWidget *view)
{
    GtkWidget *scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), view);
    g_signal_connect_object(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)),
                            "value-changed", G_CALLBACK(view_scrolled), pane->root, 0);
    g_signal_connect_object(gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(scroller)),
                            "value-changed", G_CALLBACK(view_scrolled), pane->root, 0);
    return scroller;
}

static void release_context_menu(gpointer data)
{
    g_autoptr(GtkWidget) popover = data;
    if (gtk_widget_get_parent(popover))
        gtk_widget_unparent(popover);
}

static void context_closed(GtkPopover *popover, gpointer data)
{
    (void) data;
    /* GTK can still dispatch the chosen action after emitting "closed". */
    g_idle_add_once(release_context_menu, g_object_ref(popover));
}

static gboolean refit_context_menu(gpointer data)
{
    GtkWidget *popover = data;
    if (gtk_widget_get_mapped(popover)) {
        gtk_widget_queue_resize(popover);
        gtk_popover_present(GTK_POPOVER(popover));
    }
    return G_SOURCE_REMOVE;
}

void fm_pane_popup_at(GtkPopover *popover, GtkWidget *parent, const GdkRectangle *position)
{
    g_autoptr(GtkPopover) owned = g_object_ref_sink(popover);
    gtk_popover_set_has_arrow(owned, FALSE);
    gtk_widget_set_parent(GTK_WIDGET(owned), parent);
    gtk_popover_set_pointing_to(owned, position);
    g_signal_connect(owned, "closed", G_CALLBACK(context_closed), NULL);
    gtk_popover_popup(owned);

    /* The menu can measure taller once GTK has laid out the mapped popup. */
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, refit_context_menu, g_object_ref(owned), g_object_unref);
}

static void apply_column_visibility(FmPane *pane)
{
    guint visible = fm_columns_visible(&pane->column_layout, pane->compact);
    for (Column column = 0; column < COL_COUNT; column++) {
        if (visible & (1u << column))
            gtk_column_view_column_set_visible(pane->columns[column], TRUE);
    }
    for (Column column = 0; column < COL_COUNT; column++) {
        if (!(visible & (1u << column)))
            gtk_column_view_column_set_visible(pane->columns[column], FALSE);
    }
}

static void show_grid(FmPane *pane, gboolean grid)
{
    pane->typeahead_time = 0;
    pane->grid_enabled = grid;
    gtk_stack_set_visible_child_name(GTK_STACK(pane->views), grid ? "grid" : "list");
    gtk_widget_set_visible(pane->sort_button, grid);
}

static void read_sort(FmPane *pane, FmFolderView *view)
{
    GtkColumnViewSorter *sorter = GTK_COLUMN_VIEW_SORTER(gtk_column_view_get_sorter(GTK_COLUMN_VIEW(pane->list)));
    GtkColumnViewColumn *column = gtk_column_view_sorter_get_primary_sort_column(sorter);
    if (column) {
        view->sort_column = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(column), "filemote-column"));
        view->sort_order = gtk_column_view_sorter_get_primary_sort_order(sorter);
    }
}

static void record_folder_view(FmPane *pane)
{
    GFile *folder = fm_pane_saved_location(pane);
    if (!folder || !pane->callbacks.folder_view_changed)
        return;

    FmFolderView view = !pane->location && pane->callbacks.folder_view ?
        pane->callbacks.folder_view(folder, pane->callbacks.data) : fm_folder_view_default();
    view.grid = pane->grid_enabled;
    view.grid_zoom = fm_pane_grid_zoom(pane);
    if (pane->location)
        read_sort(pane, &view);
    pane->callbacks.folder_view_changed(pane, folder, &view, pane->callbacks.data);
}

static void update_sort_menu(FmPane *pane)
{
    FmFolderView view = fm_folder_view_default();
    read_sort(pane, &view);
    g_simple_action_set_state(pane->sort_by, g_variant_new_int32(view.sort_column));
    g_simple_action_set_state(pane->sort_direction, g_variant_new_int32(view.sort_order));
    gboolean descending = view.sort_order == GTK_SORT_DESCENDING;
    gtk_button_set_icon_name(GTK_BUTTON(pane->sort_button),
                             descending ? "view-sort-descending-symbolic" : "view-sort-ascending-symbolic");
    g_autofree char *description = g_strdup_printf("Sort by %s · %s", fm_column_specs[view.sort_column].title,
                                                   descending ? "Descending" : "Ascending");
    gtk_widget_set_tooltip_text(pane->sort_button, description);
    gtk_accessible_update_property(GTK_ACCESSIBLE(pane->sort_button), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   description, -1);
}

static void folder_sort_changed(GtkSorter *sorter, GtkSorterChange change, gpointer data)
{
    (void) change;
    FmPane *pane = data;
    if (!gtk_widget_get_root(pane->root))
        return;

    update_sort_menu(pane);
    if (!pane->updating && !pane->applying_view && !pane->applying_columns &&
        gtk_column_view_sorter_get_primary_sort_column(GTK_COLUMN_VIEW_SORTER(sorter)))
        record_folder_view(pane);
}

static void grid_zoom_changed(GtkAdjustment *adjustment, gpointer data)
{
    (void) adjustment;
    FmPane *pane = data;
    if (pane->updating || pane->applying_view)
        return;
    record_folder_view(pane);
    update_view(pane);
}

void fm_pane_apply_folder_view(FmPane *pane, const FmFolderView *view)
{
    GtkColumnView *list = GTK_COLUMN_VIEW(pane->list);
    GtkColumnViewSorter *sorter = GTK_COLUMN_VIEW_SORTER(gtk_column_view_get_sorter(list));
    GtkColumnViewColumn *column = pane->columns[view->sort_column];
    pane->applying_view = TRUE;
    show_grid(pane, view->grid);
    gtk_adjustment_set_value(pane->grid_zoom, view->grid_zoom);
    if (gtk_column_view_sorter_get_primary_sort_column(sorter) != column ||
        gtk_column_view_sorter_get_primary_sort_order(sorter) != view->sort_order)
        gtk_column_view_sort_by_column(list, column, view->sort_order);
    pane->applying_view = FALSE;
    update_view(pane);
}

static void select_sort_by(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void) action;
    FmPane *pane = data;
    gint32 column = g_variant_get_int32(parameter);
    if (column < 0 || column >= COL_COUNT || !pane->location)
        return;
    FmFolderView view = fm_folder_view_default();
    read_sort(pane, &view);
    gtk_column_view_sort_by_column(GTK_COLUMN_VIEW(pane->list), pane->columns[column], view.sort_order);
}

static void select_sort_direction(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void) action;
    FmPane *pane = data;
    gint32 direction = g_variant_get_int32(parameter);
    if ((direction != GTK_SORT_ASCENDING && direction != GTK_SORT_DESCENDING) || !pane->location)
        return;
    FmFolderView view = fm_folder_view_default();
    read_sort(pane, &view);
    gtk_column_view_sort_by_column(GTK_COLUMN_VIEW(pane->list), pane->columns[view.sort_column], direction);
}

static void register_sort_actions(FmPane *pane)
{
    const GActionEntry entries[] = {
        { .name = "sort-by", .activate = select_sort_by, .parameter_type = "i", .state = "0" },
        { .name = "sort-direction", .activate = select_sort_direction, .parameter_type = "i", .state = "0" }
    };
    g_autoptr(GSimpleActionGroup) actions = g_simple_action_group_new();
    GActionMap *map = G_ACTION_MAP(actions);
    g_action_map_add_action_entries(map, entries, G_N_ELEMENTS(entries), pane);
    pane->sort_by = G_SIMPLE_ACTION(g_action_map_lookup_action(map, "sort-by"));
    pane->sort_direction = G_SIMPLE_ACTION(g_action_map_lookup_action(map, "sort-direction"));
    gtk_widget_insert_action_group(pane->root, "grid", G_ACTION_GROUP(actions));
}

static void append_sort_option(GMenu *menu, const char *label, const char *action, int value)
{
    g_autoptr(GMenuItem) item = g_menu_item_new(label, NULL);
    g_menu_item_set_action_and_target(item, action, "i", value);
    g_menu_append_item(menu, item);
}

void fm_pane_show_sort(FmPane *pane)
{
    if (!pane->location)
        return;

    g_autoptr(GMenu) menu = g_menu_new();
    g_autoptr(GMenu) columns = g_menu_new();
    for (Column column = 0; column < COL_COUNT; column++)
        append_sort_option(columns, fm_column_specs[column].title, "grid.sort-by", column);
    g_menu_append_section(menu, "Sort by", G_MENU_MODEL(columns));
    g_autoptr(GMenu) order = g_menu_new();
    append_sort_option(order, "Ascending", "grid.sort-direction", GTK_SORT_ASCENDING);
    append_sort_option(order, "Descending", "grid.sort-direction", GTK_SORT_DESCENDING);
    g_menu_append_section(menu, NULL, G_MENU_MODEL(order));

    GtkWidget *popover = gtk_popover_menu_new_from_model(G_MENU_MODEL(menu));
    gtk_widget_set_halign(popover, GTK_ALIGN_END);
    GdkRectangle position = { gtk_widget_get_width(pane->toolbar), gtk_widget_get_height(pane->toolbar), 1, 1 };
    fm_pane_popup_at(GTK_POPOVER(popover), pane->toolbar, &position);
}

static gboolean zoom_grid_with_scroll(GtkEventControllerScroll *controller, double dx, double dy, gpointer data)
{
    (void) dx;
    FmPane *pane = data;
    GdkModifierType state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(controller));
    if (!pane->grid_enabled || !(state & GDK_CONTROL_MASK) || dy == 0)
        return FALSE;

    pane->callbacks.focused(pane, pane->callbacks.data);
    int step = dy < 0 ? FM_GRID_ZOOM_STEP : -FM_GRID_ZOOM_STEP;
    fm_pane_set_grid_zoom(pane, fm_pane_grid_zoom(pane) + step);
    return TRUE;
}

void fm_pane_apply_columns(FmPane *pane, const FmColumnLayout *layout)
{
    GtkColumnView *view = GTK_COLUMN_VIEW(pane->list);
    GtkColumnViewSorter *sorter = GTK_COLUMN_VIEW_SORTER(gtk_column_view_get_sorter(view));
    GtkColumnViewColumn *sorted = gtk_column_view_sorter_get_primary_sort_column(sorter);
    GtkSortType direction = sorted ? gtk_column_view_sorter_get_primary_sort_order(sorter) : GTK_SORT_ASCENDING;

    pane->column_layout = *layout;
    pane->applying_columns = TRUE;
    GListModel *model = gtk_column_view_get_columns(view);
    for (guint i = 0; i < COL_COUNT; i++) {
        g_autoptr(GtkColumnViewColumn) current = g_list_model_get_item(model, i);
        GtkColumnViewColumn *desired = pane->columns[layout->order[i]];
        if (current != desired)
            gtk_column_view_insert_column(view, i, desired);
    }
    apply_column_visibility(pane);
    if (sorted && sorted != gtk_column_view_sorter_get_primary_sort_column(sorter))
        gtk_column_view_sort_by_column(view, sorted, direction);
    pane->applying_columns = FALSE;
}

static gboolean publish_column_order(gpointer data)
{
    FmPane *pane = data;
    pane->column_reorder_source = 0;
    if (!gtk_widget_get_root(pane->root))
        return G_SOURCE_REMOVE;

    FmColumnLayout updated = pane->column_layout;
    GListModel *model = gtk_column_view_get_columns(GTK_COLUMN_VIEW(pane->list));
    gboolean changed = FALSE;
    for (guint i = 0; i < COL_COUNT; i++) {
        g_autoptr(GtkColumnViewColumn) column = g_list_model_get_item(model, i);
        updated.order[i] = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(column), "filemote-column"));
        changed |= updated.order[i] != pane->column_layout.order[i];
    }
    if (changed) {
        pane->column_layout = updated;
        pane->callbacks.columns_changed(pane, &updated, pane->callbacks.data);
    }
    return G_SOURCE_REMOVE;
}

static void column_order_changed(GListModel *model, guint position, guint removed, guint added, gpointer data)
{
    (void) model;
    (void) position;
    (void) removed;
    (void) added;
    FmPane *pane = data;
    if (!pane->applying_columns && !pane->column_reorder_source)
        pane->column_reorder_source = g_idle_add(publish_column_order, pane);
}

static void apply_column_picker(const FmColumnLayout *layout, gpointer data)
{
    FmPane *pane = data;
    fm_pane_apply_columns(pane, layout);
    pane->callbacks.columns_changed(pane, layout, pane->callbacks.data);
}

static void show_column_picker(FmPane *pane, GtkWidget *parent, const GdkRectangle *position)
{
    GtkPopover *picker = fm_columns_picker(&pane->column_layout, pane->compact, apply_column_picker, pane);
    fm_pane_popup_at(picker, parent, position);
}

void fm_pane_show_columns(FmPane *pane)
{
    GdkRectangle position = { gtk_widget_get_width(pane->toolbar) / 2, 6, 1, 1 };
    show_column_picker(pane, pane->toolbar, &position);
}

static void header_menu(GtkGestureClick *gesture, int count, double x, double y, gpointer data)
{
    (void) count;
    FmPane *pane = data;
    GtkWidget *target = gtk_widget_pick(pane->list, x, y, GTK_PICK_DEFAULT);
    for (GtkWidget *widget = target; widget && widget != pane->list; widget = gtk_widget_get_parent(widget)) {
        if (gtk_accessible_get_accessible_role(GTK_ACCESSIBLE(widget)) == GTK_ACCESSIBLE_ROLE_COLUMN_HEADER ||
            g_str_equal(gtk_widget_get_css_name(widget), "header")) {
            GdkRectangle position = { (int) x, (int) y, 1, 1 };
            gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
            show_column_picker(pane, pane->list, &position);
            return;
        }
    }
}

static void make_views(FmPane *pane)
{
    pane->files = g_list_store_new(G_TYPE_FILE_INFO);
    pane->filter = gtk_custom_filter_new(filter_item, pane, NULL);
    pane->filtered = gtk_filter_list_model_new(G_LIST_MODEL(g_object_ref(pane->files)),
                                               GTK_FILTER(g_object_ref(pane->filter)));
    pane->sorted = gtk_sort_list_model_new(G_LIST_MODEL(g_object_ref(pane->filtered)), NULL);
    pane->selection = gtk_multi_selection_new(G_LIST_MODEL(g_object_ref(pane->sorted)));

    pane->list = gtk_column_view_new(GTK_SELECTION_MODEL(g_object_ref(pane->selection)));
    gtk_widget_add_css_class(pane->list, "file-list");
    g_signal_connect(pane->list, "activate", G_CALLBACK(view_activated), pane);
    for (Column col = 0; col < COL_COUNT; col++) {
        const FmColumnSpec *spec = &fm_column_specs[col];
        GtkColumnViewColumn *column = gtk_column_view_column_new(spec->title, make_factory(pane, col));
        pane->columns[col] = column;
        g_object_set_data(G_OBJECT(column), "filemote-column", GINT_TO_POINTER(col));
        gtk_column_view_column_set_resizable(column, TRUE);
        gtk_column_view_column_set_fixed_width(column, spec->width);
        GtkSorter *sorter = GTK_SORTER(gtk_custom_sorter_new(fm_column_compare, GINT_TO_POINTER(col), NULL));
        gtk_column_view_column_set_sorter(column, sorter);
        g_object_unref(sorter);
        gtk_column_view_append_column(GTK_COLUMN_VIEW(pane->list), column);
        g_object_unref(column);
    }
    gtk_column_view_sort_by_column(GTK_COLUMN_VIEW(pane->list), pane->columns[COL_NAME], GTK_SORT_ASCENDING);

    /* GTK skips the final column's resize handle. Keep a hidden column after
     * the file details so the last visible column can be resized too. */
    g_autoptr(GtkColumnViewColumn) trailing = gtk_column_view_column_new(NULL, NULL);
    gtk_column_view_column_set_visible(trailing, FALSE);
    gtk_column_view_append_column(GTK_COLUMN_VIEW(pane->list), trailing);
    fm_pane_apply_columns(pane, &pane->column_layout);
    GListModel *columns = gtk_column_view_get_columns(GTK_COLUMN_VIEW(pane->list));
    g_signal_connect(columns, "items-changed", G_CALLBACK(column_order_changed), pane);

    GtkGesture *header_click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(header_click), GDK_BUTTON_SECONDARY);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(header_click), GTK_PHASE_CAPTURE);
    g_signal_connect(header_click, "pressed", G_CALLBACK(header_menu), pane);
    gtk_widget_add_controller(pane->list, GTK_EVENT_CONTROLLER(header_click));

    g_autoptr(GtkMultiSorter) sorter = gtk_multi_sorter_new();
    gtk_multi_sorter_append(sorter, GTK_SORTER(gtk_custom_sorter_new(directory_order, NULL, NULL)));
    gtk_multi_sorter_append(sorter, g_object_ref(gtk_column_view_get_sorter(GTK_COLUMN_VIEW(pane->list))));
    gtk_multi_sorter_append(sorter, GTK_SORTER(gtk_custom_sorter_new(fm_column_compare, GINT_TO_POINTER(COL_NAME), NULL)));
    gtk_sort_list_model_set_sorter(pane->sorted, GTK_SORTER(sorter));

    pane->grid = gtk_grid_view_new(GTK_SELECTION_MODEL(g_object_ref(pane->selection)), make_factory(pane, COL_GRID));
    gtk_grid_view_set_min_columns(GTK_GRID_VIEW(pane->grid), 1);
    gtk_grid_view_set_max_columns(GTK_GRID_VIEW(pane->grid), 64);
    gtk_widget_add_css_class(pane->grid, "file-grid");
    g_signal_connect(pane->grid, "activate", G_CALLBACK(view_activated), pane);

    pane->views = gtk_stack_new();
    gtk_stack_add_named(GTK_STACK(pane->views), scroll_view(pane, pane->list), "list");
    gtk_stack_add_named(GTK_STACK(pane->views), scroll_view(pane, pane->grid), "grid");
    GtkEventController *focus = gtk_event_controller_focus_new();
    g_signal_connect(focus, "leave", G_CALLBACK(view_focus_left), pane);
    gtk_widget_add_controller(pane->views, focus);
    g_signal_connect(gtk_column_view_get_sorter(GTK_COLUMN_VIEW(pane->list)), "changed",
                     G_CALLBACK(folder_sort_changed), pane);
    g_signal_connect(pane->grid_zoom, "value-changed", G_CALLBACK(grid_zoom_changed), pane);
    update_sort_menu(pane);

    GtkWidget *empty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_valign(empty, GTK_ALIGN_CENTER);
    gtk_widget_set_halign(empty, GTK_ALIGN_CENTER);
    pane->empty_icon = gtk_image_new_from_icon_name("folder-open-symbolic");
    gtk_widget_add_css_class(pane->empty_icon, "empty-icon");
    gtk_image_set_pixel_size(GTK_IMAGE(pane->empty_icon), 36);
    pane->empty_title = gtk_label_new("Opening folder…");
    gtk_widget_add_css_class(pane->empty_title, "empty-title");
    pane->empty_detail = gtk_label_new(NULL);
    gtk_label_set_wrap(GTK_LABEL(pane->empty_detail), TRUE);
    gtk_label_set_justify(GTK_LABEL(pane->empty_detail), GTK_JUSTIFY_CENTER);
    gtk_label_set_max_width_chars(GTK_LABEL(pane->empty_detail), 36);
    gtk_widget_add_css_class(pane->empty_detail, "dim-label");
    gtk_box_append(GTK_BOX(empty), pane->empty_icon);
    gtk_box_append(GTK_BOX(empty), pane->empty_title);
    gtk_box_append(GTK_BOX(empty), pane->empty_detail);

    pane->contents = gtk_stack_new();
    gtk_stack_set_hhomogeneous(GTK_STACK(pane->contents), FALSE);
    gtk_stack_set_vhomogeneous(GTK_STACK(pane->contents), FALSE);
    gtk_widget_set_vexpand(pane->contents, TRUE);
    gtk_widget_add_css_class(pane->contents, "file-surface");
    gtk_stack_add_named(GTK_STACK(pane->contents), pane->views, "files");
    gtk_stack_add_named(GTK_STACK(pane->contents), empty, "empty");
    gtk_stack_set_visible_child_name(GTK_STACK(pane->contents), "empty");

    GtkEventController *zoom_scroll = gtk_event_controller_scroll_new(
        GTK_EVENT_CONTROLLER_SCROLL_VERTICAL | GTK_EVENT_CONTROLLER_SCROLL_DISCRETE);
    gtk_event_controller_set_propagation_phase(zoom_scroll, GTK_PHASE_CAPTURE);
    g_signal_connect(zoom_scroll, "scroll", G_CALLBACK(zoom_grid_with_scroll), pane);
    gtk_widget_add_controller(pane->contents, zoom_scroll);

    GtkGesture *right = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(right), GDK_BUTTON_SECONDARY);
    g_signal_connect(right, "pressed", G_CALLBACK(background_menu), pane);
    gtk_widget_add_controller(pane->contents, GTK_EVENT_CONTROLLER(right));

    GtkDragSource *drag = gtk_drag_source_new();
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drag), GTK_PHASE_CAPTURE);
    gtk_drag_source_set_actions(drag, GDK_ACTION_COPY | GDK_ACTION_MOVE);
    g_signal_connect(drag, "prepare", G_CALLBACK(prepare_file_drag), pane);
    gtk_widget_add_controller(pane->contents, GTK_EVENT_CONTROLLER(drag));
    if (pane->callbacks.can_receive && pane->callbacks.receive)
        fm_drop_files_on(pane->contents, resolve_pane_drop, receive_pane_drop, pane);
    g_signal_connect(pane->selection, "selection-changed", G_CALLBACK(change_selection), pane);
}

static void back_clicked(GtkButton *button, gpointer data) { (void) button; fm_pane_back(data); }
static void forward_clicked(GtkButton *button, gpointer data) { (void) button; fm_pane_forward(data); }
static void up_clicked(GtkButton *button, gpointer data) { (void) button; fm_pane_up(data); }
static void find_clicked(GtkButton *button, gpointer data) { (void) button; fm_pane_find(data); }

static void set_filter(FmPane *pane, const char *text)
{
    pane->typeahead_time = 0;
    g_free(pane->query);
    pane->query = fm_fold_text(text);
    gtk_filter_changed(GTK_FILTER(pane->filter), GTK_FILTER_CHANGE_DIFFERENT);
    update_view(pane);
}

static void filter_changed(GtkEditable *entry, gpointer data)
{
    set_filter(data, gtk_editable_get_text(entry));
}

static void close_find(FmPane *pane)
{
    gtk_widget_set_visible(pane->find_bar, FALSE);
    gtk_editable_set_text(GTK_EDITABLE(pane->find_entry), "");
}

static void find_closed(GtkButton *button, gpointer data)
{
    (void) button;
    close_find(data);
    fm_pane_focus(data);
}

static void filter_entered(GtkSearchEntry *entry, gpointer data)
{
    (void) entry;
    FmPane *pane = data;
    fm_pane_focus(pane);
    if (fm_pane_count(pane) == 1)
        activate_position(pane, 0);
}

static void location_focus_left(GtkEventControllerFocus *controller, gpointer data)
{
    (void) controller;
    FmPane *pane = data;
    gtk_stack_set_visible_child_name(GTK_STACK(pane->address), "crumbs");
}

static void location_entered(GtkEntry *entry, gpointer data)
{
    FmPane *pane = data;
    const char *text = gtk_editable_get_text(GTK_EDITABLE(entry));
    if (!*text)
        return;

    g_autofree char *scheme = g_uri_parse_scheme(text);
    g_autofree char *cwd = pane->location ? g_file_get_path(pane->location) : NULL;
    g_autoptr(GFile) file = NULL;
    if (g_str_equal(text, "~") || g_str_has_prefix(text, "~/")) {
        g_autofree char *expanded = g_build_filename(g_get_home_dir(), text[1] ? text + 2 : "", NULL);
        file = g_file_new_for_path(expanded);
    } else if (!cwd && pane->location && !scheme && !g_path_is_absolute(text)) {
        file = g_file_resolve_relative_path(pane->location, text);
    } else {
        file = g_file_new_for_commandline_arg_and_cwd(text, cwd ? cwd : g_get_home_dir());
    }

    if (scheme) {
        g_autofree char *display = fm_display_path(file);
        gtk_editable_set_text(GTK_EDITABLE(entry), display);
    }
    fm_pane_go(pane, file);
    if (!pane->loading) {
        gtk_stack_set_visible_child_name(GTK_STACK(pane->address), "crumbs");
        fm_pane_focus(pane);
    }
}

static gboolean entry_escape(GtkEventControllerKey *controller, guint key, guint code,
                             GdkModifierType modifiers, gpointer data)
{
    (void) code;
    (void) modifiers;
    if (key != GDK_KEY_Escape)
        return FALSE;

    FmPane *pane = data;
    if (gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller)) == pane->location_entry)
        gtk_stack_set_visible_child_name(GTK_STACK(pane->address), "crumbs");
    else
        close_find(pane);
    fm_pane_focus(pane);
    return TRUE;
}

static void install_escape(GtkWidget *entry, FmPane *pane)
{
    GtkEventController *controller = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_CAPTURE);
    g_signal_connect(controller, "key-pressed", G_CALLBACK(entry_escape), pane);
    gtk_widget_add_controller(entry, controller);
}

static void crumb_clicked(GtkButton *button, gpointer data)
{
    FmPane *pane = data;
    GFile *location = g_object_get_data(G_OBJECT(button), "filemote-location");
    if (pane->location && g_file_equal(location, pane->location))
        fm_pane_edit_location(pane);
    else
        fm_pane_go(pane, location);
}

static void crumb_background_clicked(GtkGestureClick *gesture, int count, double x, double y, gpointer data)
{
    (void) count;
    GtkWidget *bar = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    GtkWidget *target = gtk_widget_pick(bar, x, y, GTK_PICK_DEFAULT);
    if (!target || GTK_IS_BUTTON(target) || gtk_widget_get_ancestor(target, GTK_TYPE_BUTTON))
        return;

    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    fm_pane_edit_location(data);
}

static void crumb_size_changed(GtkAdjustment *adjustment, gpointer data)
{
    (void) data;
    double end = gtk_adjustment_get_upper(adjustment) - gtk_adjustment_get_page_size(adjustment);
    gtk_adjustment_set_value(adjustment, MAX(0, end));
}

static void build_crumbs(FmPane *pane)
{
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(pane->crumbs)))
        gtk_box_remove(GTK_BOX(pane->crumbs), child);

    g_autoptr(GPtrArray) ancestors = g_ptr_array_new_with_free_func(g_object_unref);
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    if (pane->location) {
        GFile *current = g_object_ref(pane->location);
        while (current) {
            g_ptr_array_add(ancestors, current);
            if (g_file_equal(current, home))
                break;
            current = g_file_get_parent(current);
        }
    }

    for (guint i = ancestors->len; i > 0; i--) {
        GFile *file = g_ptr_array_index(ancestors, i - 1);
        if (i < ancestors->len) {
            GtkWidget *arrow = gtk_image_new_from_icon_name("pan-end-symbolic");
            gtk_widget_add_css_class(arrow, "dim-label");
            gtk_box_append(GTK_BOX(pane->crumbs), arrow);
        }

        g_autofree char *name = fm_location_label(file);
        g_autofree char *path = fm_display_path(file);
        GtkWidget *button = gtk_button_new();
        gtk_widget_add_css_class(button, "flat");
        if (i == 1)
            gtk_widget_add_css_class(button, "current-crumb");
        gtk_widget_set_focus_on_click(button, FALSE);
        gtk_widget_set_tooltip_text(button, path);
        GtkWidget *label = gtk_label_new(name);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 24);
        gtk_button_set_child(GTK_BUTTON(button), label);
        g_object_set_data_full(G_OBJECT(button), "filemote-location", g_object_ref(file), g_object_unref);
        g_signal_connect(button, "clicked", G_CALLBACK(crumb_clicked), pane);
        gtk_box_append(GTK_BOX(pane->crumbs), button);
    }
}

static void sort_clicked(GtkButton *button, gpointer data)
{
    (void) button;
    fm_pane_show_sort(data);
}

static void make_toolbar(FmPane *pane)
{
    pane->toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    gtk_widget_add_css_class(pane->toolbar, "file-toolbar");
    pane->back_button = icon_button("go-previous-symbolic", "Back (Alt+Left)");
    pane->forward_button = icon_button("go-next-symbolic", "Forward (Alt+Right)");
    pane->up_button = icon_button("go-up-symbolic", "Parent folder (Alt+Up)");
    gtk_widget_set_sensitive(pane->back_button, FALSE);
    gtk_widget_set_sensitive(pane->forward_button, FALSE);
    gtk_widget_set_sensitive(pane->up_button, FALSE);
    g_signal_connect(pane->back_button, "clicked", G_CALLBACK(back_clicked), pane);
    g_signal_connect(pane->forward_button, "clicked", G_CALLBACK(forward_clicked), pane);
    g_signal_connect(pane->up_button, "clicked", G_CALLBACK(up_clicked), pane);
    gtk_box_append(GTK_BOX(pane->toolbar), pane->back_button);
    gtk_box_append(GTK_BOX(pane->toolbar), pane->forward_button);
    gtk_box_append(GTK_BOX(pane->toolbar), pane->up_button);

    pane->address = gtk_stack_new();
    gtk_stack_set_hhomogeneous(GTK_STACK(pane->address), FALSE);
    gtk_widget_set_hexpand(pane->address, TRUE);
    pane->crumb_scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(pane->crumb_scroller), GTK_POLICY_EXTERNAL, GTK_POLICY_NEVER);
    gtk_widget_set_hexpand(pane->crumb_scroller, TRUE);
    gtk_widget_add_css_class(pane->crumb_scroller, "breadcrumbs");
    GtkAdjustment *adjustment = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(pane->crumb_scroller));
    g_signal_connect(adjustment, "changed", G_CALLBACK(crumb_size_changed), NULL);
    pane->crumbs = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(pane->crumb_scroller), pane->crumbs);

    GtkGesture *address_click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(address_click), GDK_BUTTON_PRIMARY);
    g_signal_connect(address_click, "released", G_CALLBACK(crumb_background_clicked), pane);
    gtk_widget_add_controller(pane->crumb_scroller, GTK_EVENT_CONTROLLER(address_click));
    gtk_stack_add_named(GTK_STACK(pane->address), pane->crumb_scroller, "crumbs");

    pane->location_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(pane->location_entry), "Enter a path or URI");
    gtk_entry_set_input_purpose(GTK_ENTRY(pane->location_entry), GTK_INPUT_PURPOSE_FREE_FORM);
    gtk_accessible_update_property(GTK_ACCESSIBLE(pane->location_entry), GTK_ACCESSIBLE_PROPERTY_LABEL, "Location", -1);
    g_signal_connect(pane->location_entry, "activate", G_CALLBACK(location_entered), pane);
    GtkEventController *location_focus = gtk_event_controller_focus_new();
    g_signal_connect(location_focus, "leave", G_CALLBACK(location_focus_left), pane);
    gtk_widget_add_controller(pane->location_entry, location_focus);
    install_escape(pane->location_entry, pane);
    gtk_stack_add_named(GTK_STACK(pane->address), pane->location_entry, "entry");
    gtk_box_append(GTK_BOX(pane->toolbar), pane->address);

    GtkWidget *find = icon_button("system-search-symbolic", "Find in folder (Ctrl+F)");
    g_signal_connect(find, "clicked", G_CALLBACK(find_clicked), pane);
    gtk_box_append(GTK_BOX(pane->toolbar), find);

    pane->sort_button = icon_button("view-sort-ascending-symbolic", "Sort");
    gtk_widget_set_visible(pane->sort_button, FALSE);
    gtk_widget_set_sensitive(pane->sort_button, FALSE);
    g_signal_connect(pane->sort_button, "clicked", G_CALLBACK(sort_clicked), pane);
    gtk_box_append(GTK_BOX(pane->toolbar), pane->sort_button);

    pane->find_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_add_css_class(pane->find_bar, "find-bar");
    gtk_widget_set_visible(pane->find_bar, FALSE);
    pane->find_entry = gtk_search_entry_new();
    gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(pane->find_entry), "Filter filenames");
    gtk_widget_set_hexpand(pane->find_entry, TRUE);
    gtk_accessible_update_property(GTK_ACCESSIBLE(pane->find_entry), GTK_ACCESSIBLE_PROPERTY_LABEL, "Filter filenames", -1);
    g_signal_connect(pane->find_entry, "changed", G_CALLBACK(filter_changed), pane);
    g_signal_connect(pane->find_entry, "activate", G_CALLBACK(filter_entered), pane);
    install_escape(pane->find_entry, pane);
    gtk_box_append(GTK_BOX(pane->find_bar), pane->find_entry);
    GtkWidget *close = icon_button("window-close-symbolic", "Close find (Escape)");
    g_signal_connect(close, "clicked", G_CALLBACK(find_closed), pane);
    gtk_box_append(GTK_BOX(pane->find_bar), close);
}

static void apply_pending_changes(FmPane *pane)
{
    if (pane->loading || (!pane->changes && !pane->reload_all) || !gtk_widget_get_mapped(pane->root))
        return;
    if (pane->changes && !pane->reload_all && !pane->unavailable)
        load_folder(pane, pane->location, VISIT_UPDATE);
    else
        fm_pane_refresh(pane);
}

static gboolean reload_after_change(gpointer data)
{
    FmPane *pane = data;
    /* Even a single replacement can invalidate GTK's layout for many rows.
     * Let scroll motion finish, but never delay structural changes or F5. */
    if (pane->changes && !pane->reload_all && gtk_widget_get_mapped(pane->root) &&
        g_get_monotonic_time() < MAX(pane->scroll_until, pane->next_metadata_update))
        return G_SOURCE_CONTINUE;
    pane->reload_source = 0;
    apply_pending_changes(pane);
    return G_SOURCE_REMOVE;
}

static void schedule_reload(FmPane *pane)
{
    /* A hidden tab retains one bounded batch until it is mapped again. */
    if (!pane->reload_source && !pane->loading && gtk_widget_get_mapped(pane->root))
        pane->reload_source = g_timeout_add(MONITOR_DELAY_MS, reload_after_change, pane);
}

static gboolean queue_file_change(FmPane *pane, GFile *file)
{
    if (!file || !g_file_is_native(file) || !g_file_has_parent(file, pane->location))
        return FALSE;
    if (pane->requested && !g_file_equal(pane->requested, pane->location))
        return FALSE;

    if (!pane->changes)
        pane->changes = g_ptr_array_new_with_free_func(g_object_unref);
    if (g_ptr_array_find_with_equal_func(pane->changes, file, (GEqualFunc) g_file_equal, NULL))
        return TRUE;
    if (pane->changes->len >= MAX_UPDATED_FILES)
        return FALSE;
    g_ptr_array_add(pane->changes, g_object_ref(file));
    return TRUE;
}

static void monitor_changed(GFileMonitor *monitor, GFile *file, GFile *other,
                            GFileMonitorEvent event, gpointer data)
{
    FmPane *pane = data;
    if (pane->monitor != monitor || event == G_FILE_MONITOR_EVENT_PRE_UNMOUNT)
        return;
    if (event == G_FILE_MONITOR_EVENT_UNMOUNTED) {
        g_autoptr(GFile) location = g_object_ref(pane->location);
        if (fm_pane_mount_removed(pane, location))
            pane->callbacks.report("Drive disconnected.", pane->callbacks.data);
        return;
    }
    /* A growing download can produce writes for minutes. Keep unrelated rows
     * alive so GTK retains its scroll anchor while the user is scrolling. */
    gboolean metadata = event == G_FILE_MONITOR_EVENT_CHANGED || event == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT ||
                        event == G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED;
    if (!pane->reload_all && (other || !metadata || !queue_file_change(pane, file)))
        pane->reload_all = TRUE;
    schedule_reload(pane);
}

static void watch_location(FmPane *pane)
{
    stop_monitor(pane);
    pane->monitor = g_file_monitor_directory(pane->location, G_FILE_MONITOR_WATCH_MOVES | G_FILE_MONITOR_WATCH_MOUNTS,
                                             NULL, NULL);
    if (pane->monitor) {
        g_file_monitor_set_rate_limit(pane->monitor, 120);
        g_signal_connect(pane->monitor, "changed", G_CALLBACK(monitor_changed), pane);
    }
}

static void load_free(Load *load)
{
    g_object_unref(load->folder);
    g_clear_pointer(&load->changes, g_ptr_array_unref);
    g_free(load->filesystem);
    g_free(load);
}

static GPtrArray *read_changes(GPtrArray *changes, GCancellable *cancellable)
{
    g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_object_unref);
    for (guint i = 0; i < changes->len; i++) {
        g_autoptr(GFileInfo) info = g_file_query_info(changes->pdata[i], FM_FILE_ATTRIBUTES,
            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancellable, NULL);
        /* A rename, a link or a change to .hidden can affect other rows. */
        if (!info || g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR ||
            g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_NLINK) > 1 ||
            g_str_equal(g_file_info_get_name(info), ".hidden"))
            return NULL;
        g_ptr_array_add(files, g_steal_pointer(&info));
    }
    return g_steal_pointer(&files);
}

static void load_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
    (void) source;
    Load *load = data;
    g_autoptr(GError) error = NULL;
    GPtrArray *files = load->changes ? read_changes(load->changes, cancellable) : NULL;
    if (!files) {
        g_clear_pointer(&load->changes, g_ptr_array_unref);
        files = fm_list_files(load->folder, cancellable, &error);
    }
    if (!files) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    if (!load->changes) {
        g_autoptr(GFileInfo) folder_info = g_file_query_info(load->folder, G_FILE_ATTRIBUTE_ID_FILESYSTEM,
            G_FILE_QUERY_INFO_NONE, cancellable, NULL);
        if (folder_info)
            load->filesystem = g_strdup(g_file_info_get_attribute_string(folder_info, G_FILE_ATTRIBUTE_ID_FILESYSTEM));
    }

    for (guint i = 0; i < files->len; i++) {
        GFileInfo *info = g_ptr_array_index(files, i);
        if (g_file_info_get_is_hidden(info))
            load->hidden_count++;
        fm_columns_index_file(info);
        g_object_set_data_full(G_OBJECT(info), "filemote-folded-name",
                               fm_fold_text(g_file_info_get_display_name(info)), g_free);
    }
    g_task_return_pointer(task, files, (GDestroyNotify) g_ptr_array_unref);
}

static void visit_location(FmPane *pane, Load *load)
{
    if (load->visit == VISIT_REFRESH) {
        if (pane->unavailable) {
            /* The path may now refer to a different directory. */
            g_clear_object(&pane->unavailable);
            watch_location(pane);
        }
        return;
    }

    pane->typeahead_time = 0;
    if (!pane->location || !g_file_equal(pane->location, load->folder)) {
        if (load->visit == VISIT_BACK) {
            g_ptr_array_remove_index(pane->back, pane->back->len - 1);
            if (pane->location)
                g_ptr_array_add(pane->forward, g_object_ref(pane->location));
        } else {
            if (load->visit == VISIT_FORWARD)
                g_ptr_array_remove_index(pane->forward, pane->forward->len - 1);
            else
                g_ptr_array_set_size(pane->forward, 0);
            if (pane->location)
                g_ptr_array_add(pane->back, g_object_ref(pane->location));
        }
    }

    g_set_object(&pane->location, load->folder);
    g_clear_object(&pane->unavailable);
    FmFolderView view = pane->callbacks.folder_view ?
        pane->callbacks.folder_view(pane->location, pane->callbacks.data) : fm_folder_view_default();
    fm_pane_apply_folder_view(pane, &view);
    watch_location(pane);
    close_find(pane);
    gtk_stack_set_visible_child_name(GTK_STACK(pane->address), "crumbs");
    gtk_widget_set_sensitive(pane->back_button, fm_pane_can_back(pane));
    gtk_widget_set_sensitive(pane->forward_button, fm_pane_can_forward(pane));
    g_autoptr(GFile) parent = g_file_get_parent(pane->location);
    gtk_widget_set_sensitive(pane->up_button, parent != NULL);
    build_crumbs(pane);
}

static void restore_selection(FmPane *pane, GPtrArray *previous)
{
    if (!previous->len)
        return;

    g_autoptr(GHashTable) selected = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (guint i = 0; i < previous->len; i++) {
        GFile *file = g_ptr_array_index(previous, i);
        g_hash_table_insert(selected, g_file_get_basename(file), file);
    }

    g_autoptr(GtkBitset) next = gtk_bitset_new_empty();
    guint count = fm_pane_count(pane);
    for (guint i = 0; i < count; i++) {
        g_autoptr(GFileInfo) info = g_list_model_get_item(G_LIST_MODEL(pane->sorted), i);
        GFile *file = g_hash_table_lookup(selected, g_file_info_get_name(info));
        if (file && fm_selection_matches(file, fm_entry_info(info)))
            gtk_bitset_add(next, i);
    }
    g_autoptr(GtkBitset) mask = gtk_bitset_new_range(0, count);
    gtk_selection_model_set_selection(GTK_SELECTION_MODEL(pane->selection), next, mask);
}

static guint find_departed_folder(FmPane *pane, GFile *previous)
{
    if (!previous || !g_file_has_prefix(previous, pane->location))
        return GTK_INVALID_LIST_POSITION;

    g_autoptr(GFile) child = g_object_ref(previous);
    for (;;) {
        g_autoptr(GFile) parent = g_file_get_parent(child);
        if (!parent)
            return GTK_INVALID_LIST_POSITION;
        if (g_file_equal(parent, pane->location))
            break;
        g_set_object(&child, parent);
    }

    g_autofree char *name = g_file_get_basename(child);
    guint count = fm_pane_count(pane);
    for (guint i = 0; i < count; i++) {
        g_autoptr(GFileInfo) info = g_list_model_get_item(G_LIST_MODEL(pane->sorted), i);
        if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY &&
            g_strcmp0(g_file_info_get_name(info), name) == 0)
            return i;
    }
    return GTK_INVALID_LIST_POSITION;
}

static gboolean same_name(gconstpointer a, gconstpointer b)
{
    return g_str_equal(g_file_info_get_name((GFileInfo *) a), g_file_info_get_name((GFileInfo *) b));
}

static gboolean find_changed_row(FmPane *pane, GFileInfo *info, guint *position)
{
    /* Repeated writes usually touch the same few files. These are positions
     * in the underlying store, independent of the current sort and filter. */
    for (guint i = 0; i < pane->recent_count; i++) {
        guint index = pane->recent_rows[i];
        g_autoptr(GFileInfo) row = g_list_model_get_item(G_LIST_MODEL(pane->files), index);
        if (row && same_name(row, info)) {
            *position = index;
            return TRUE;
        }
    }
    if (!g_list_store_find_with_equal_func(pane->files, info, same_name, position))
        return FALSE;
    if (pane->recent_count == MAX_UPDATED_FILES)
        pane->recent_count = 0;
    pane->recent_rows[pane->recent_count++] = *position;
    return TRUE;
}

static gboolean update_rows(FmPane *pane, GPtrArray *files)
{
    guint positions[MAX_UPDATED_FILES];
    for (guint i = 0; i < files->len; i++) {
        if (!find_changed_row(pane, files->pdata[i], &positions[i]))
            return FALSE;
    }

    g_autoptr(GPtrArray) previous = fm_pane_selection(pane);
    pane->updating = TRUE;
    for (guint i = 0; i < files->len; i++) {
        g_autoptr(GFileInfo) old = g_list_model_get_item(G_LIST_MODEL(pane->files), positions[i]);
        pane->hidden_count -= g_file_info_get_is_hidden(old);
        pane->hidden_count += g_file_info_get_is_hidden(files->pdata[i]);
        g_list_store_splice(pane->files, positions[i], 1, &files->pdata[i], 1);
    }
    /* GtkMultiSelection keeps unchanged rows selected across a re-sort. */
    if (fm_pane_selection_count(pane) != previous->len)
        restore_selection(pane, previous);
    pane->updating = FALSE;
    update_view(pane);
    return TRUE;
}

static void load_done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void) source;
    GWeakRef *reference = data;
    g_autoptr(GObject) widget = g_weak_ref_get(reference);
    g_weak_ref_clear(reference);
    g_free(reference);
    if (!widget)
        return;

    FmPane *pane = g_object_get_data(widget, "filemote-state");
    GTask *task = G_TASK(result);
    if (pane->loading != g_task_get_cancellable(task))
        return;
    g_clear_object(&pane->loading);
    g_clear_object(&pane->requested);
    if (pane->reload_all || pane->changes)
        schedule_reload(pane);

    Load *load = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) files = g_task_propagate_pointer(task, &error);
    if (!files) {
        /* A failed visit elsewhere does not invalidate the current listing. */
        if (!pane->location || g_file_equal(pane->location, load->folder)) {
            g_set_object(&pane->unavailable, load->folder);
            pane->updating = TRUE;
            clear_listing(pane);
            pane->updating = FALSE;
            gtk_image_set_from_icon_name(GTK_IMAGE(pane->empty_icon), "dialog-warning-symbolic");
            gtk_label_set_text(GTK_LABEL(pane->empty_title), pane->location ?
                               "Could not refresh folder" : "Could not open folder");
            g_autofree char *detail = g_strdup_printf("%s\nPress F5 to retry.", error->message);
            gtk_label_set_text(GTK_LABEL(pane->empty_detail), detail);
        }
        pane->callbacks.report(error->message, pane->callbacks.data);
        update_view(pane);
        return;
    }

    if (load->changes) {
        /* Scrolling can start while the worker is reading metadata. Re-query
         * the batch after motion stops so the displayed sizes are current. */
        if (!gtk_widget_get_mapped(pane->root) || g_get_monotonic_time() < pane->scroll_until) {
            for (guint i = 0; !pane->reload_all && i < load->changes->len; i++)
                pane->reload_all = !queue_file_change(pane, load->changes->pdata[i]);
            schedule_reload(pane);
        } else if (!update_rows(pane, files)) {
            fm_pane_refresh(pane);
        } else {
            pane->next_metadata_update = g_get_monotonic_time() + METADATA_INTERVAL_MS * G_TIME_SPAN_MILLISECOND;
        }
        return;
    }

    gboolean had_focus = gtk_event_controller_focus_contains_focus(
        g_object_get_data(widget, "filemote-focus"));
    gboolean recovering = pane->unavailable && gtk_widget_has_focus(pane->root);
    g_autoptr(GPtrArray) previous = load->visit == VISIT_REFRESH ? fm_pane_selection(pane) : NULL;
    g_autoptr(GFile) departed = !previous && pane->location ? g_object_ref(pane->location) : NULL;
    pane->updating = TRUE;
    visit_location(pane, load);
    g_free(pane->filesystem);
    pane->filesystem = g_steal_pointer(&load->filesystem);
    gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(pane->selection));
    pane->hidden_count = load->hidden_count;
    pane->recent_count = 0;
    pane->next_metadata_update = 0;
    g_list_store_splice(pane->files, 0, fm_pane_total(pane), files->pdata, files->len);
    guint position = GTK_INVALID_LIST_POSITION;
    if (previous)
        restore_selection(pane, previous);
    else {
        position = find_departed_folder(pane, departed);
        select_position(pane, position);
    }
    pane->updating = FALSE;
    update_view(pane);

    if (load->visit == VISIT_REFRESH) {
        if (recovering)
            fm_pane_focus(pane);
    } else {
        GtkAdjustment *list = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(pane->list));
        GtkAdjustment *grid = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(pane->grid));
        gtk_adjustment_set_value(list, gtk_adjustment_get_lower(list));
        gtk_adjustment_set_value(grid, gtk_adjustment_get_lower(grid));
        if (had_focus)
            fm_pane_focus(pane);
        if (position != GTK_INVALID_LIST_POSITION)
            scroll_to_position(pane, position, had_focus ? GTK_LIST_SCROLL_FOCUS : GTK_LIST_SCROLL_NONE);
    }
}

static void load_folder(FmPane *pane, GFile *folder, Visit visit)
{
    Load *load = g_new0(Load, 1);
    load->folder = g_object_ref(folder);
    if (visit == VISIT_UPDATE) {
        load->changes = g_steal_pointer(&pane->changes);
        visit = VISIT_REFRESH;
    }
    load->visit = visit;
    cancel_load(pane);
    pane->loading = g_cancellable_new();
    pane->requested = g_object_ref(load->folder);

    GWeakRef *reference = g_new0(GWeakRef, 1);
    g_weak_ref_init(reference, G_OBJECT(pane->root));
    g_autoptr(GTask) task = g_task_new(NULL, pane->loading, load_done, reference);
    if (load->changes)
        g_task_set_priority(task, G_PRIORITY_DEFAULT_IDLE);
    g_task_set_task_data(task, load, (GDestroyNotify) load_free);
    g_task_run_in_thread(task, load_thread);

    /* The old listing stays visible while navigation changes which commands are safe. */
    if (pane->location && visit != VISIT_REFRESH)
        pane->callbacks.changed(pane, pane->callbacks.data);
}

FmPane *fm_pane_new(GFile *initial, gboolean hidden, const FmPaneCallbacks *callbacks)
{
    FmPane *pane = g_new0(FmPane, 1);
    pane->callbacks = *callbacks;
    pane->column_layout = fm_columns_default();
    pane->hidden = hidden;
    pane->back = g_ptr_array_new_with_free_func(g_object_unref);
    pane->forward = g_ptr_array_new_with_free_func(g_object_unref);
    pane->root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(pane->root, "file-pane");
    gtk_widget_set_focusable(pane->root, TRUE);
    g_object_set_data_full(G_OBJECT(pane->root), "filemote-state", pane, (GDestroyNotify) pane_free);
    g_signal_connect_swapped(pane->root, "map", G_CALLBACK(apply_pending_changes), pane);
    pane->grid_zoom = g_object_ref_sink(gtk_adjustment_new(FM_GRID_ZOOM_DEFAULT, FM_GRID_ZOOM_MIN,
        FM_GRID_ZOOM_MAX, FM_GRID_ZOOM_STEP, FM_GRID_ZOOM_STEP, 0));
    register_sort_actions(pane);

    GtkEventController *focus = gtk_event_controller_focus_new();
    g_object_set_data(G_OBJECT(pane->root), "filemote-focus", focus);
    g_signal_connect(focus, "enter", G_CALLBACK(pane_focused), pane);
    gtk_widget_add_controller(pane->root, focus);
    GtkGesture *click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
    g_signal_connect(click, "pressed", G_CALLBACK(pane_pressed), pane);
    gtk_widget_add_controller(pane->root, GTK_EVENT_CONTROLLER(click));

    make_toolbar(pane);
    make_views(pane);
    gtk_box_append(GTK_BOX(pane->root), pane->toolbar);
    gtk_box_append(GTK_BOX(pane->root), pane->find_bar);
    gtk_box_append(GTK_BOX(pane->root), pane->contents);
    load_folder(pane, initial, VISIT_NEW);
    return pane;
}

GtkWidget *fm_pane_widget(FmPane *pane) { return pane->root; }
GFile *fm_pane_location(FmPane *pane) { return pane->location; }
gboolean fm_pane_is_unavailable(FmPane *pane) { return pane->unavailable != NULL; }
GFile *fm_pane_drop_folder(FmPane *pane, const char **filesystem)
{
    if (!pane->location || pane->unavailable || (pane->requested && !g_file_equal(pane->location, pane->requested)))
        return NULL;
    if (filesystem)
        *filesystem = pane->filesystem;
    return g_object_ref(pane->location);
}
GFile *fm_pane_requested_location(FmPane *pane) { return pane->requested; }
GFile *fm_pane_saved_location(FmPane *pane)
{
    if (pane->location)
        return pane->location;
    return pane->requested ? pane->requested : pane->unavailable;
}
guint fm_pane_count(FmPane *pane) { return g_list_model_get_n_items(G_LIST_MODEL(pane->sorted)); }
guint fm_pane_total(FmPane *pane) { return g_list_model_get_n_items(G_LIST_MODEL(pane->files)); }

guint fm_pane_unfiltered_count(FmPane *pane)
{
    return fm_pane_total(pane) - (pane->hidden ? 0 : pane->hidden_count);
}

gboolean fm_pane_is_filtered(FmPane *pane) { return pane->query && *pane->query; }
gboolean fm_pane_can_back(FmPane *pane) { return pane->back->len > 0; }
gboolean fm_pane_can_forward(FmPane *pane) { return pane->forward->len > 0; }
gboolean fm_pane_is_grid(FmPane *pane) { return pane->grid_enabled; }
int fm_pane_grid_zoom(FmPane *pane) { return (int) gtk_adjustment_get_value(pane->grid_zoom); }

void fm_pane_set_grid_zoom(FmPane *pane, int zoom)
{
    if (pane->grid_enabled)
        gtk_adjustment_set_value(pane->grid_zoom, zoom);
}

void fm_pane_set_active(FmPane *pane, gboolean active)
{
    if (active)
        gtk_widget_add_css_class(pane->root, "active-pane");
    else
        gtk_widget_remove_css_class(pane->root, "active-pane");
}

void fm_pane_focus(FmPane *pane)
{
    if (!fm_pane_count(pane)) {
        gtk_widget_grab_focus(pane->root);
        return;
    }

    gtk_widget_grab_focus(pane->grid_enabled ? pane->grid : pane->list);
}

void fm_pane_focus_files(FmPane *pane)
{
    fm_pane_focus(pane);
    if (fm_pane_count(pane) && !fm_pane_selection_count(pane))
        scroll_to_position(pane, 0, GTK_LIST_SCROLL_SELECT | GTK_LIST_SCROLL_FOCUS);
}

void fm_pane_go(FmPane *pane, GFile *location)
{
    if (pane->location && g_file_equal(pane->location, location) && !pane->loading && !pane->unavailable)
        return;
    load_folder(pane, location, VISIT_NEW);
}

void fm_pane_back(FmPane *pane)
{
    if (fm_pane_can_back(pane))
        load_folder(pane, g_ptr_array_index(pane->back, pane->back->len - 1), VISIT_BACK);
}

void fm_pane_forward(FmPane *pane)
{
    if (fm_pane_can_forward(pane))
        load_folder(pane, g_ptr_array_index(pane->forward, pane->forward->len - 1), VISIT_FORWARD);
}

void fm_pane_up(FmPane *pane)
{
    if (!pane->location)
        return;
    g_autoptr(GFile) parent = g_file_get_parent(pane->location);
    if (parent)
        fm_pane_go(pane, parent);
}

void fm_pane_refresh(FmPane *pane)
{
    if (pane->loading)
        pane->reload_all = TRUE;
    else if (pane->location)
        load_folder(pane, pane->location, VISIT_REFRESH);
    else if (pane->unavailable)
        load_folder(pane, pane->unavailable, VISIT_NEW);
}

static gboolean on_mount(GFile *file, GFile *root)
{
    return file && (g_file_equal(file, root) || g_file_has_prefix(file, root));
}

static void remove_mount_history(GPtrArray *history, GFile *root)
{
    for (guint i = history->len; i > 0; i--) {
        if (on_mount(g_ptr_array_index(history, i - 1), root))
            g_ptr_array_remove_index(history, i - 1);
    }
}

gboolean fm_pane_mount_removed(FmPane *pane, GFile *root)
{
    gboolean location_lost = on_mount(pane->location, root);
    gboolean requested_lost = on_mount(pane->requested, root);
    gboolean unavailable_lost = on_mount(pane->unavailable, root);
    guint back = pane->back->len, forward = pane->forward->len;
    remove_mount_history(pane->back, root);
    remove_mount_history(pane->forward, root);
    gtk_widget_set_sensitive(pane->back_button, fm_pane_can_back(pane));
    gtk_widget_set_sensitive(pane->forward_button, fm_pane_can_forward(pane));

    if (!location_lost && !requested_lost && !unavailable_lost) {
        if (back != pane->back->len || forward != pane->forward->len)
            pane->callbacks.changed(pane, pane->callbacks.data);
        return FALSE;
    }

    if (requested_lost)
        cancel_load(pane);
    if (unavailable_lost)
        g_clear_object(&pane->unavailable);
    if (location_lost) {
        stop_monitor(pane);
        clear_pending_changes(pane);
        g_clear_object(&pane->location);

        pane->updating = TRUE;
        close_find(pane);
        clear_listing(pane);
        gtk_widget_set_sensitive(pane->up_button, FALSE);
        build_crumbs(pane);
        pane->updating = FALSE;
    }
    gtk_stack_set_visible_child_name(GTK_STACK(pane->address), "crumbs");

    /* A navigation already headed elsewhere can finish in this pane. */
    if (!pane->location && !pane->requested) {
        g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
        if (on_mount(home, root)) {
            g_clear_object(&home);
            home = g_file_new_for_path("/");
        }
        if (!on_mount(home, root))
            load_folder(pane, home, VISIT_NEW);
    }
    if (!pane->location) {
        gtk_image_set_from_icon_name(GTK_IMAGE(pane->empty_icon), "folder-open-symbolic");
        gtk_label_set_text(GTK_LABEL(pane->empty_title), pane->requested ? "Opening folder…" : "Drive disconnected");
        gtk_label_set_text(GTK_LABEL(pane->empty_detail), "");
    }
    update_view(pane);
    return TRUE;
}

void fm_pane_edit_location(FmPane *pane)
{
    pane->callbacks.focused(pane, pane->callbacks.data);
    GFile *location = fm_pane_saved_location(pane);
    g_autofree char *path = location ? fm_display_path(location) : g_strdup("");
    gtk_editable_set_text(GTK_EDITABLE(pane->location_entry), path);
    gtk_stack_set_visible_child_name(GTK_STACK(pane->address), "entry");
    gtk_widget_grab_focus(pane->location_entry);
    gtk_editable_select_region(GTK_EDITABLE(pane->location_entry), 0, -1);
}

void fm_pane_dismiss_location_outside(FmPane *pane, GtkWidget *target)
{
    GtkWidget *entry = pane->location_entry;
    if (gtk_stack_get_visible_child(GTK_STACK(pane->address)) == entry &&
        target != entry && (!target || !gtk_widget_is_ancestor(target, entry)))
        gtk_stack_set_visible_child_name(GTK_STACK(pane->address), "crumbs");
}

void fm_pane_find(FmPane *pane)
{
    pane->callbacks.focused(pane, pane->callbacks.data);
    gtk_widget_set_visible(pane->find_bar, TRUE);
    gtk_widget_grab_focus(pane->find_entry);
    gtk_editable_select_region(GTK_EDITABLE(pane->find_entry), 0, -1);
}

void fm_pane_set_hidden(FmPane *pane, gboolean show)
{
    pane->hidden = show;
    gtk_filter_changed(GTK_FILTER(pane->filter), GTK_FILTER_CHANGE_DIFFERENT);
    update_view(pane);
}

void fm_pane_set_grid(FmPane *pane, gboolean grid)
{
    if (grid != pane->grid_enabled) {
        show_grid(pane, grid);
        record_folder_view(pane);
    }
    fm_pane_focus(pane);
    update_view(pane);
}

static GPtrArray *selected_files(FmPane *pane, char **filesystem)
{
    GPtrArray *files = g_ptr_array_new_with_free_func(g_object_unref);
    if (!pane->location)
        return files;

    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(pane->selection));
    GtkBitsetIter iter;
    guint index;
    for (gboolean valid = gtk_bitset_iter_init_first(&iter, selected, &index);
         valid; valid = gtk_bitset_iter_next(&iter, &index)) {
        g_autoptr(GFileInfo) info = g_list_model_get_item(G_LIST_MODEL(pane->sorted), index);
        if (filesystem) {
            const char *id = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_ID_FILESYSTEM);
            if (g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE) &&
                !g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_ACCESS_CAN_DELETE))
                id = NULL;
            if (!files->len)
                *filesystem = g_strdup(id);
            else if (g_strcmp0(id, *filesystem) != 0)
                g_clear_pointer(filesystem, g_free);
        }
        g_ptr_array_add(files, fm_selected_file(pane->location, fm_entry_info(info)));
    }
    return files;
}

GPtrArray *fm_pane_selection(FmPane *pane)
{
    return selected_files(pane, NULL);
}

GFileInfo *fm_pane_single_info(FmPane *pane)
{
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(pane->selection));
    if (gtk_bitset_get_size(selected) != 1)
        return NULL;
    return g_list_model_get_item(G_LIST_MODEL(pane->sorted), gtk_bitset_get_minimum(selected));
}

gboolean fm_pane_selection_is_archives(FmPane *pane)
{
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(pane->selection));
    if (gtk_bitset_is_empty(selected))
        return FALSE;
    GtkBitsetIter iter;
    guint index;
    for (gboolean valid = gtk_bitset_iter_init_first(&iter, selected, &index);
         valid; valid = gtk_bitset_iter_next(&iter, &index)) {
        g_autoptr(GFileInfo) info = g_list_model_get_item(G_LIST_MODEL(pane->sorted), index);
        if (!info || g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR ||
            g_file_info_get_is_symlink(info) || !fm_archive_can_extract(g_file_info_get_name(info)))
            return FALSE;
    }
    return TRUE;
}

void fm_pane_select_all(FmPane *pane)
{
    gtk_selection_model_select_all(GTK_SELECTION_MODEL(pane->selection));
}

void fm_pane_open_selection(FmPane *pane)
{
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(pane->selection));
    if (!gtk_bitset_is_empty(selected)) {
        activate_position(pane, gtk_bitset_get_minimum(selected));
        return;
    }
    if (fm_pane_count(pane)) {
        select_position(pane, 0);
        activate_position(pane, 0);
    }
}

void fm_pane_show_menu(FmPane *pane)
{
    GdkRectangle rectangle = { 12, 38, 1, 1 };
    g_autoptr(GFileInfo) info = fm_pane_single_info(pane);
    pane->callbacks.menu(pane, pane->contents, &rectangle, info, pane->callbacks.data);
}

guint fm_pane_selection_count(FmPane *pane)
{
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(pane->selection));
    return gtk_bitset_get_size(selected);
}

gboolean fm_pane_selection_size(FmPane *pane, guint64 *size)
{
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(pane->selection));
    GtkBitsetIter iter;
    guint index;
    if (!gtk_bitset_iter_init_first(&iter, selected, &index))
        return FALSE;

    guint64 total = 0;
    do {
        g_autoptr(GFileInfo) info = g_list_model_get_item(G_LIST_MODEL(pane->sorted), index);
        if (!info || g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR || g_file_info_get_is_symlink(info) ||
            !g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_STANDARD_SIZE))
            return FALSE;

        goffset bytes = g_file_info_get_size(info);
        if (bytes < 0 || (guint64) bytes > G_MAXUINT64 - total)
            return FALSE;
        total += bytes;
    } while (gtk_bitset_iter_next(&iter, &index));

    *size = total;
    return TRUE;
}

void fm_pane_set_compact(FmPane *pane, gboolean compact)
{
    if (pane->compact == compact)
        return;

    pane->compact = compact;
    GtkColumnViewColumn *name = pane->columns[COL_NAME];
    int full_width = fm_column_specs[COL_NAME].width;
    int previous_default = compact ? full_width : COMPACT_NAME_WIDTH;
    if (gtk_column_view_column_get_fixed_width(name) == previous_default)
        gtk_column_view_column_set_fixed_width(name, compact ? COMPACT_NAME_WIDTH : full_width);
    apply_column_visibility(pane);
}
