#include "inspector.h"
#include "uri.h"
#include "widgets.h"

enum { PREVIEW_HEIGHT_STEP = 16, MAX_INSPECTOR_DETAILS_HEIGHT = 160 };

struct _FmInspector {
    FmPreferences *prefs;
    void (*resized)(gpointer);
    gpointer data;
    GtkPaned *split;
    GtkWidget *panel, *identity_icon, *identity_name, *identity_type, *details;
    GtkWidget *detail_size, *detail_modified, *detail_path;
    GtkWidget *preview_box, *preview_surface, *preview_image, *preview_video, *preview_note;
    GtkWidget *preview_text_scroll, *preview_text, *preview_resize_handle;
    GtkWidget *contents_title, *contents_scroll, *contents_status;
    GtkListView *contents_list;
    GFile *inspected;
    GFileInfo *preview_info;
    GCancellable *preview_request;
    FmPreviewKind preview_kind;
    gboolean preview_show_hidden;
    guint width_tick;
    int preview_drag_height;
};

void fm_inspector_remember_width(FmInspector *inspector)
{
    if (!inspector->prefs->inspector_visible || inspector->width_tick)
        return;

    int width = gtk_widget_get_width(inspector->panel);
    if (width >= MIN_INSPECTOR_WIDTH)
        inspector->prefs->inspector_width = width;
}

static GtkWidget *detail_row(GtkGrid *grid, int row, const char *name)
{
    GtkWidget *heading = fm_text_label(name);
    gtk_widget_add_css_class(heading, "dim-label");
    gtk_widget_set_valign(heading, GTK_ALIGN_START);
    GtkWidget *value = fm_text_label("—");
    gtk_label_set_selectable(GTK_LABEL(value), TRUE);
    gtk_label_set_wrap(GTK_LABEL(value), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(value), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_width_chars(GTK_LABEL(value), 11);
    gtk_label_set_max_width_chars(GTK_LABEL(value), 21);
    gtk_widget_set_hexpand(value, TRUE);
    gtk_grid_attach(grid, heading, 0, row, 1, 1);
    gtk_grid_attach(grid, value, 1, row, 1, 1);
    return value;
}

static void resize_preview(FmInspector *inspector, int height)
{
    height = CLAMP(height, MIN_PREVIEW_HEIGHT, MAX_PREVIEW_HEIGHT);
    if (height == inspector->prefs->preview_height)
        return;

    inspector->prefs->preview_height = height;
    gtk_widget_set_size_request(inspector->preview_surface, -1, height);
    gtk_accessible_update_property(GTK_ACCESSIBLE(inspector->preview_resize_handle),
                                   GTK_ACCESSIBLE_PROPERTY_VALUE_NOW, (double) height, -1);
}

static void preview_resize_begin(GtkGestureDrag *gesture, double x, double y, gpointer data)
{
    FmInspector *inspector = data;
    GtkWidget *panel = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    if (gtk_widget_pick(panel, x, y, GTK_PICK_DEFAULT) != inspector->preview_resize_handle) {
        gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
        return;
    }

    inspector->preview_drag_height = inspector->prefs->preview_height;
    gtk_widget_grab_focus(inspector->preview_resize_handle);
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

static void preview_resize_update(GtkGestureDrag *gesture, double dx, double dy, gpointer data)
{
    (void) gesture;
    (void) dx;
    FmInspector *inspector = data;
    if (inspector->preview_drag_height)
        resize_preview(inspector, (int) (inspector->preview_drag_height + dy));
}

static void preview_resize_end(GtkGestureDrag *gesture, double dx, double dy, gpointer data)
{
    (void) gesture;
    (void) dx;
    (void) dy;
    FmInspector *inspector = data;
    if (!inspector->preview_drag_height)
        return;

    inspector->preview_drag_height = 0;
    inspector->resized(inspector->data);
}

static gboolean preview_resize_key(GtkEventControllerKey *controller, guint key, guint code,
                                    GdkModifierType modifiers, gpointer data)
{
    (void) controller;
    (void) code;
    FmInspector *inspector = data;
    if ((modifiers & gtk_accelerator_get_default_mod_mask()) ||
        (key != GDK_KEY_Up && key != GDK_KEY_Down))
        return FALSE;

    int step = key == GDK_KEY_Down ? PREVIEW_HEIGHT_STEP : -PREVIEW_HEIGHT_STEP;
    resize_preview(inspector, inspector->prefs->preview_height + step);
    inspector->resized(inspector->data);
    return TRUE;
}

static void contents_row_setup(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    (void) factory;
    (void) data;
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(row, "contents-row");
    gtk_box_append(GTK_BOX(row), gtk_image_new());
    GtkWidget *label = fm_text_label(NULL);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_single_line_mode(GTK_LABEL(label), TRUE);
    gtk_widget_set_hexpand(label, TRUE);
    gtk_box_append(GTK_BOX(row), label);
    gtk_list_item_set_activatable(item, FALSE);
    gtk_list_item_set_child(item, row);
}

static void contents_row_bind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    (void) factory;
    (void) data;
    GtkWidget *row = gtk_list_item_get_child(item);
    GtkImage *icon = GTK_IMAGE(gtk_widget_get_first_child(row));
    GtkLabel *label = GTK_LABEL(gtk_widget_get_last_child(row));
    const char *path = gtk_string_object_get_string(gtk_list_item_get_item(item));
    gtk_image_set_from_icon_name(icon, g_str_has_suffix(path, "/") ? "folder-symbolic" : "text-x-generic-symbolic");
    gtk_label_set_text(label, path);
    gtk_widget_set_tooltip_text(row, path);
}

static void make_contents_preview(FmInspector *inspector)
{
    inspector->contents_title = fm_text_label(NULL);
    gtk_widget_add_css_class(inspector->contents_title, "heading");
    gtk_widget_set_visible(inspector->contents_title, FALSE);
    gtk_box_prepend(GTK_BOX(inspector->preview_box), inspector->contents_title);

    GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
    g_signal_connect(factory, "setup", G_CALLBACK(contents_row_setup), NULL);
    g_signal_connect(factory, "bind", G_CALLBACK(contents_row_bind), NULL);
    inspector->contents_list = GTK_LIST_VIEW(gtk_list_view_new(NULL, factory));
    gtk_list_view_set_show_separators(inspector->contents_list, TRUE);
    inspector->contents_scroll = gtk_scrolled_window_new();
    GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW(inspector->contents_scroll);
    gtk_scrolled_window_set_policy(scroll, GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(scroll, GTK_WIDGET(inspector->contents_list));
    gtk_widget_set_visible(inspector->contents_scroll, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(inspector->preview_surface), inspector->contents_scroll);

    inspector->contents_status = fm_text_label(NULL);
    gtk_widget_add_css_class(inspector->contents_status, "dim-label");
    gtk_widget_add_css_class(inspector->contents_status, "preview-status");
    gtk_label_set_wrap(GTK_LABEL(inspector->contents_status), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(inspector->contents_status), PANGO_WRAP_WORD_CHAR);
    gtk_widget_set_valign(inspector->contents_status, GTK_ALIGN_START);
    gtk_widget_set_visible(inspector->contents_status, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(inspector->preview_surface), inspector->contents_status);
}

static GtkWidget *make_inspector(FmInspector *inspector)
{
    GtkWidget *panel = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(panel, "inspector");
    gtk_widget_set_size_request(panel, MIN_INSPECTOR_WIDTH, -1);

    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(head, "inspector-heading");
    GtkWidget *title = fm_text_label("Inspector");
    gtk_widget_set_hexpand(title, TRUE);
    gtk_box_append(GTK_BOX(head), title);
    gtk_box_append(GTK_BOX(head), fm_flat_icon("window-close-symbolic", "Hide inspector (Ctrl+I)", "win.inspector"));
    gtk_box_append(GTK_BOX(panel), head);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroll, TRUE);
    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 15);
    gtk_widget_add_css_class(body, "inspector-body");
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), body);
    gtk_box_append(GTK_BOX(panel), scroll);

    GtkWidget *identity = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    inspector->identity_icon = gtk_image_new_from_icon_name("folder-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(inspector->identity_icon), 28);
    gtk_widget_add_css_class(inspector->identity_icon, "identity-icon");
    gtk_widget_set_valign(inspector->identity_icon, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(identity), inspector->identity_icon);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    inspector->identity_name = fm_text_label("No folder open");
    gtk_label_set_ellipsize(GTK_LABEL(inspector->identity_name), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_add_css_class(inspector->identity_name, "identity-name");
    inspector->identity_type = fm_text_label(NULL);
    gtk_label_set_ellipsize(GTK_LABEL(inspector->identity_type), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(inspector->identity_type, "dim-label");
    gtk_box_append(GTK_BOX(labels), inspector->identity_name);
    gtk_box_append(GTK_BOX(labels), inspector->identity_type);
    gtk_widget_set_hexpand(labels, TRUE);
    gtk_box_append(GTK_BOX(identity), labels);
    gtk_box_append(GTK_BOX(body), identity);

    inspector->preview_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_visible(inspector->preview_box, FALSE);
    /* Give each preview the saved height independently of its natural size. */
    inspector->preview_surface = gtk_overlay_new();
    gtk_widget_set_size_request(inspector->preview_surface, -1, inspector->prefs->preview_height);
    gtk_widget_add_css_class(inspector->preview_surface, "preview-surface");
    gtk_widget_set_overflow(inspector->preview_surface, GTK_OVERFLOW_HIDDEN);
    gtk_box_append(GTK_BOX(inspector->preview_box), inspector->preview_surface);

    inspector->preview_image = gtk_picture_new();
    gtk_picture_set_content_fit(GTK_PICTURE(inspector->preview_image), GTK_CONTENT_FIT_CONTAIN);
    gtk_picture_set_can_shrink(GTK_PICTURE(inspector->preview_image), TRUE);
    gtk_widget_set_visible(inspector->preview_image, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(inspector->preview_surface), inspector->preview_image);

    inspector->preview_video = gtk_video_new();
    gtk_video_set_autoplay(GTK_VIDEO(inspector->preview_video), FALSE);
    gtk_widget_set_visible(inspector->preview_video, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(inspector->preview_surface), inspector->preview_video);

    inspector->preview_text = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(inspector->preview_text), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(inspector->preview_text), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(inspector->preview_text), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(inspector->preview_text), TRUE);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(inspector->preview_text), 7);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(inspector->preview_text), 7);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(inspector->preview_text), 6);
    inspector->preview_text_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(inspector->preview_text_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(inspector->preview_text_scroll), inspector->preview_text);
    gtk_widget_set_visible(inspector->preview_text_scroll, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(inspector->preview_surface), inspector->preview_text_scroll);
    make_contents_preview(inspector);

    inspector->preview_resize_handle = g_object_new(GTK_TYPE_BOX, "accessible-role", GTK_ACCESSIBLE_ROLE_SEPARATOR, NULL);
    gtk_widget_add_css_class(inspector->preview_resize_handle, "preview-resize-handle");
    gtk_widget_set_cursor_from_name(inspector->preview_resize_handle, "ns-resize");
    gtk_widget_set_tooltip_text(inspector->preview_resize_handle, "Drag to resize the preview");
    gtk_widget_set_focusable(inspector->preview_resize_handle, TRUE);
    gtk_accessible_update_property(GTK_ACCESSIBLE(inspector->preview_resize_handle),
        GTK_ACCESSIBLE_PROPERTY_LABEL, "Preview height",
        GTK_ACCESSIBLE_PROPERTY_ORIENTATION, GTK_ORIENTATION_HORIZONTAL,
        GTK_ACCESSIBLE_PROPERTY_VALUE_MIN, (double) MIN_PREVIEW_HEIGHT,
        GTK_ACCESSIBLE_PROPERTY_VALUE_MAX, (double) MAX_PREVIEW_HEIGHT,
        GTK_ACCESSIBLE_PROPERTY_VALUE_NOW, (double) inspector->prefs->preview_height, -1);
    gtk_box_append(GTK_BOX(inspector->preview_box), inspector->preview_resize_handle);

    /* Keep drag coordinates relative to the panel as the handle moves. */
    GtkGesture *resize = gtk_gesture_drag_new();
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(resize), GTK_PHASE_CAPTURE);
    g_signal_connect(resize, "drag-begin", G_CALLBACK(preview_resize_begin), inspector);
    g_signal_connect(resize, "drag-update", G_CALLBACK(preview_resize_update), inspector);
    g_signal_connect(resize, "drag-end", G_CALLBACK(preview_resize_end), inspector);
    gtk_widget_add_controller(panel, GTK_EVENT_CONTROLLER(resize));

    GtkEventController *resize_keys = gtk_event_controller_key_new();
    g_signal_connect(resize_keys, "key-pressed", G_CALLBACK(preview_resize_key), inspector);
    gtk_widget_add_controller(inspector->preview_resize_handle, resize_keys);

    inspector->preview_note = fm_text_label(NULL);
    gtk_widget_add_css_class(inspector->preview_note, "dim-label");
    gtk_box_append(GTK_BOX(inspector->preview_box), inspector->preview_note);
    gtk_box_append(GTK_BOX(body), inspector->preview_box);

    inspector->details = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_add_css_class(inspector->details, "inspector-details");
    gtk_box_append(GTK_BOX(inspector->details), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_row_spacing(GTK_GRID(grid), 9);
    inspector->detail_size = detail_row(GTK_GRID(grid), 0, "Size");
    inspector->detail_modified = detail_row(GTK_GRID(grid), 1, "Modified");
    inspector->detail_path = detail_row(GTK_GRID(grid), 2, "Path");

    GtkScrolledWindow *details_scroll = GTK_SCROLLED_WINDOW(gtk_scrolled_window_new());
    gtk_scrolled_window_set_policy(details_scroll, GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_max_content_height(details_scroll, MAX_INSPECTOR_DETAILS_HEIGHT);
    gtk_scrolled_window_set_propagate_natural_height(details_scroll, TRUE);
    gtk_scrolled_window_set_child(details_scroll, grid);
    gtk_box_append(GTK_BOX(inspector->details), GTK_WIDGET(details_scroll));
    gtk_box_append(GTK_BOX(panel), inspector->details);
    return panel;
}

static void show_contents_preview(FmInspector *inspector, GPtrArray *paths, const char *status)
{
    if (paths && paths->len) {
        GtkStringList *strings = gtk_string_list_new(NULL);
        for (guint i = 0; i < paths->len; i++)
            gtk_string_list_append(strings, g_ptr_array_index(paths, i));
        g_autoptr(GtkNoSelection) rows = gtk_no_selection_new(G_LIST_MODEL(strings));
        gtk_list_view_set_model(inspector->contents_list, GTK_SELECTION_MODEL(rows));
    }
    gtk_widget_set_visible(inspector->contents_scroll, paths && paths->len);
    gtk_label_set_text(GTK_LABEL(inspector->contents_status), status ? status : "");
    gtk_widget_set_visible(inspector->contents_status, status != NULL);
    gtk_widget_set_visible(inspector->contents_title, TRUE);
    gtk_widget_set_visible(inspector->preview_box, TRUE);
}

static void preview_done(GObject *object, GAsyncResult *result, gpointer data)
{
    /* A preview may finish after selection changes or after the panel is destroyed. */
    GWeakRef *reference = data;
    g_autoptr(GObject) panel = g_weak_ref_get(reference);
    g_weak_ref_clear(reference);
    g_free(reference);
    if (!panel)
        return;

    FmInspector *inspector = g_object_get_data(panel, "filemote-inspector");
    GTask *task = G_TASK(result);
    if (inspector->preview_request != g_task_get_cancellable(task))
        return;
    g_clear_object(&inspector->preview_request);

    g_autoptr(GError) error = NULL;
    FmPreview *preview = g_task_propagate_pointer(task, &error);
    if (inspector->preview_kind != FM_PREVIEW_FILE) {
        if (preview) {
            const char *empty = inspector->preview_kind == FM_PREVIEW_ARCHIVE ? "Archive is empty" : "Folder is empty";
            if (inspector->preview_kind == FM_PREVIEW_FOLDER && !inspector->preview_show_hidden)
                empty = "No visible items";
            if (preview->truncated) {
                empty = "Preview limit reached";
                gtk_label_set_text(GTK_LABEL(inspector->preview_note), "Partial preview");
                gtk_widget_set_visible(inspector->preview_note, preview->paths->len > 0);
            }
            show_contents_preview(inspector, preview->paths, preview->paths->len ? NULL : empty);
            fm_preview_free(preview);
        } else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            show_contents_preview(inspector, NULL, error->message);
        }
        return;
    }
    if (!preview)
        return;

    gtk_widget_set_visible(inspector->preview_box, preview->image || preview->text || preview->video);
    gtk_widget_set_visible(inspector->preview_image, preview->image != NULL);
    gtk_widget_set_visible(inspector->preview_video, preview->video);
    gtk_widget_set_visible(inspector->preview_text_scroll, preview->text != NULL);
    if (preview->truncated)
        gtk_label_set_text(GTK_LABEL(inspector->preview_note), "Showing first 32 KiB");
    gtk_widget_set_visible(inspector->preview_note, preview->truncated);
    if (preview->video)
        gtk_video_set_file(GTK_VIDEO(inspector->preview_video), G_FILE(object));
    if (preview->image) {
        GdkPixbuf *image = preview->image;
        g_autoptr(GBytes) pixels = gdk_pixbuf_read_pixel_bytes(image);
        GdkMemoryFormat format = gdk_pixbuf_get_has_alpha(image) ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8;
        g_autoptr(GdkTexture) texture = gdk_memory_texture_new(gdk_pixbuf_get_width(image),
            gdk_pixbuf_get_height(image), format, pixels, gdk_pixbuf_get_rowstride(image));
        gtk_picture_set_paintable(GTK_PICTURE(inspector->preview_image), GDK_PAINTABLE(texture));
    }
    if (preview->text) {
        GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(inspector->preview_text));
        gtk_text_buffer_set_text(buffer, *preview->text ? preview->text : "Empty file", -1);
    }
    fm_preview_free(preview);
}

static void clear_request(FmInspector *inspector)
{
    if (inspector->preview_request)
        g_cancellable_cancel(inspector->preview_request);
    g_clear_object(&inspector->preview_request);
    g_clear_object(&inspector->inspected);
    g_clear_object(&inspector->preview_info);
}

void fm_inspector_cancel(FmInspector *inspector)
{
    clear_request(inspector);
    GtkVideo *video = GTK_VIDEO(inspector->preview_video);
    GtkMediaStream *stream = gtk_video_get_media_stream(video);
    if (stream) {
        gtk_media_stream_pause(stream);
        gtk_video_set_file(video, NULL);
    }
    gtk_widget_set_visible(inspector->preview_video, FALSE);
    gtk_widget_set_visible(inspector->preview_image, FALSE);
    gtk_picture_set_paintable(GTK_PICTURE(inspector->preview_image), NULL);
    gtk_widget_set_visible(inspector->preview_text_scroll, FALSE);
    gtk_widget_set_visible(inspector->preview_note, FALSE);
    gtk_widget_set_visible(inspector->contents_title, FALSE);
    gtk_widget_set_visible(inspector->contents_scroll, FALSE);
    gtk_widget_set_visible(inspector->contents_status, FALSE);
    gtk_list_view_set_model(inspector->contents_list, NULL);
    gtk_widget_set_visible(inspector->preview_box, FALSE);
}

static gboolean restore_inspector_width(GtkWidget *widget, GdkFrameClock *clock, gpointer data)
{
    (void) clock;
    FmInspector *inspector = data;
    int width = gtk_widget_get_width(widget);
    if (width == 0)
        return G_SOURCE_CONTINUE;

    /* The divider is measured from the start. Restore the end child's width
     * after the current window and sidebar have been allocated. */
    int position = gtk_paned_get_position(inspector->split);
    if (width != inspector->prefs->inspector_width)
        gtk_paned_set_position(inspector->split, MAX(0, position + width - inspector->prefs->inspector_width));
    inspector->width_tick = 0;
    return G_SOURCE_REMOVE;
}

static void show_inspector(FmInspector *inspector)
{
    gtk_widget_set_visible(inspector->panel, inspector->prefs->inspector_visible);
    if (inspector->prefs->inspector_visible)
        inspector->width_tick = gtk_widget_add_tick_callback(inspector->panel, restore_inspector_width,
                                                              inspector, NULL);
}

void fm_inspector_toggle(FmInspector *inspector)
{
    fm_inspector_remember_width(inspector);
    if (inspector->width_tick) {
        gtk_widget_remove_tick_callback(inspector->panel, inspector->width_tick);
        inspector->width_tick = 0;
    }
    inspector->prefs->inspector_visible = !inspector->prefs->inspector_visible;
    show_inspector(inspector);
}

/* Compare the displayed target. Selection checks deliberately use the link
 * itself, which can stay unchanged while its target is replaced or edited. */
static gboolean same_preview_source(GFileInfo *before, GFileInfo *after)
{
    if (before == after)
        return TRUE;
    if (!before || !after)
        return FALSE;

    const char *id = g_file_info_get_attribute_string(before, G_FILE_ATTRIBUTE_ID_FILE);
    const char *etag = g_file_info_get_attribute_string(before, G_FILE_ATTRIBUTE_ETAG_VALUE);
    if ((!id || !*id) && (!etag || !*etag))
        return FALSE;
    if (g_strcmp0(id, g_file_info_get_attribute_string(after, G_FILE_ATTRIBUTE_ID_FILE)) != 0 ||
        g_strcmp0(etag, g_file_info_get_attribute_string(after, G_FILE_ATTRIBUTE_ETAG_VALUE)) != 0 ||
        g_file_info_get_file_type(before) != g_file_info_get_file_type(after) ||
        g_file_info_get_size(before) != g_file_info_get_size(after))
        return FALSE;

    const char *const seconds[] = { "time::modified", "time::changed" };
    const char *const fractions[] = {
        "time::modified-usec", "time::modified-nsec", "time::changed-usec", "time::changed-nsec"
    };
    for (guint i = 0; i < G_N_ELEMENTS(seconds); i++)
        if (g_file_info_get_attribute_uint64(before, seconds[i]) != g_file_info_get_attribute_uint64(after, seconds[i]))
            return FALSE;
    for (guint i = 0; i < G_N_ELEMENTS(fractions); i++)
        if (g_file_info_get_attribute_uint32(before, fractions[i]) != g_file_info_get_attribute_uint32(after, fractions[i]))
            return FALSE;
    return TRUE;
}

void fm_inspector_update(FmInspector *inspector, FmPane *pane, guint selected)
{
    if (!inspector->prefs->inspector_visible) {
        fm_inspector_cancel(inspector);
        return;
    }

    g_autoptr(GFileInfo) info = selected == 1 ? fm_pane_single_info(pane) : NULL;
    GFile *folder = fm_pane_location(pane);
    g_autoptr(GFile) child = info && folder ? g_file_get_child(folder, g_file_info_get_name(info)) : NULL;
    GFile *file = selected == 0 ? folder : child;
    GFileType file_type = info ? g_file_info_get_file_type(info) : G_FILE_TYPE_UNKNOWN;
    FmPreviewKind kind = FM_PREVIEW_FILE;
    if (file_type == G_FILE_TYPE_DIRECTORY)
        kind = FM_PREVIEW_FOLDER;
    else if (file_type == G_FILE_TYPE_REGULAR && !g_file_info_get_is_symlink(info) &&
             fm_archive_can_extract(g_file_info_get_name(info)))
        kind = FM_PREVIEW_ARCHIVE;
    gboolean show_hidden = kind == FM_PREVIEW_FOLDER && inspector->prefs->hidden;
    gboolean reuse = file && inspector->inspected && g_file_equal(inspector->inspected, file) &&
        inspector->preview_kind == kind && inspector->preview_show_hidden == show_hidden &&
        same_preview_source(inspector->preview_info, info);

    if (!reuse) {
        fm_inspector_cancel(inspector);
        g_set_object(&inspector->inspected, file);
        inspector->preview_kind = kind;
        inspector->preview_show_hidden = show_hidden;
    }
    g_set_object(&inspector->preview_info, info);

    g_autofree char *name = NULL;
    g_autofree char *type = NULL;
    g_autofree char *size = NULL;
    g_autofree char *date = NULL;
    g_autofree char *path = file ? fm_display_path(file) : NULL;
    GIcon *icon = NULL;
    if (info) {
        name = g_strdup(g_file_info_get_display_name(info));
        type = fm_file_type(info);
        date = fm_modified_label(info, "%b %d, %Y %H:%M");
        icon = g_file_info_get_symbolic_icon(info);
        if (file_type != G_FILE_TYPE_DIRECTORY)
            size = g_format_size((guint64) g_file_info_get_size(info));
    } else if (file) {
        name = fm_location_label(file);
        guint count = fm_pane_count(pane);
        type = fm_pane_is_unavailable(pane) ? g_strdup("Folder unavailable") :
            g_strdup_printf(count == 1 ? "Folder · %u item" : "Folder · %u items", count);
    } else {
        name = selected ? g_strdup_printf("%u items selected", selected) : g_strdup("No folder open");
    }

    if (icon)
        gtk_image_set_from_gicon(GTK_IMAGE(inspector->identity_icon), icon);
    else
        gtk_image_set_from_icon_name(GTK_IMAGE(inspector->identity_icon), selected ? "edit-select-all-symbolic" : "folder-symbolic");
    gtk_label_set_text(GTK_LABEL(inspector->identity_name), name);
    gtk_widget_set_tooltip_text(inspector->identity_name, name);
    gtk_label_set_text(GTK_LABEL(inspector->identity_type), type ? type : "");
    gtk_widget_set_visible(inspector->identity_type, type != NULL);
    gtk_label_set_text(GTK_LABEL(inspector->detail_size), size ? size : "—");
    gtk_label_set_text(GTK_LABEL(inspector->detail_modified), date ? date : "—");
    gtk_label_set_text(GTK_LABEL(inspector->detail_path), path ? path : "—");
    gtk_widget_set_visible(inspector->details, file != NULL);

    if (!reuse && file && (file_type == G_FILE_TYPE_REGULAR || kind == FM_PREVIEW_FOLDER)) {
        if (kind != FM_PREVIEW_FILE) {
            gtk_label_set_text(GTK_LABEL(inspector->contents_title),
                               kind == FM_PREVIEW_ARCHIVE ? "Archive Contents" : "Folder Contents");
            show_contents_preview(inspector, NULL, "Loading contents…");
        }
        inspector->preview_request = g_cancellable_new();
        GWeakRef *reference = g_new(GWeakRef, 1);
        g_weak_ref_init(reference, G_OBJECT(inspector->panel));
        g_autoptr(GTask) task = g_task_new(file, inspector->preview_request, preview_done, reference);
        FmPreviewOptions *options = g_new(FmPreviewOptions, 1);
        *options = (FmPreviewOptions) { .kind = kind, .show_hidden = show_hidden };
        g_task_set_task_data(task, options, g_free);
        g_task_run_in_thread(task, fm_preview_thread);
    }
}

static void inspector_free(FmInspector *inspector)
{
    clear_request(inspector);
    g_free(inspector);
}

FmInspector *fm_inspector_new(GtkPaned *split, FmPreferences *prefs, void (*resized)(gpointer), gpointer data)
{
    FmInspector *inspector = g_new0(FmInspector, 1);
    inspector->split = split;
    inspector->prefs = prefs;
    inspector->resized = resized;
    inspector->data = data;
    inspector->panel = make_inspector(inspector);
    g_object_set_data_full(G_OBJECT(inspector->panel), "filemote-inspector", inspector, (GDestroyNotify) inspector_free);
    gtk_paned_set_end_child(split, inspector->panel);
    show_inspector(inspector);
    return inspector;
}
