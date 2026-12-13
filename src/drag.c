#include "drag.h"

typedef struct {
    GPtrArray *files;
    char *filesystem;
} FileDrag;

typedef struct {
    FmDropFolder resolve;
    FmReceiveFiles receive;
    gpointer data;
    GWeakRef highlight;
} FileDrop;

static void file_drag_free(gpointer data)
{
    FileDrag *drag = data;
    g_ptr_array_unref(drag->files);
    g_free(drag->filesystem);
    g_free(drag);
}

GdkContentProvider *fm_file_drag_content(GPtrArray *files, const char *filesystem)
{
    if (!files->len)
        return NULL;
    GValue value = G_VALUE_INIT;
    g_value_init(&value, GDK_TYPE_FILE_LIST);
    g_value_take_boxed(&value, gdk_file_list_new_from_array((GFile **) files->pdata, files->len));
    GdkContentProvider *provider = gdk_content_provider_new_for_value(&value);
    g_value_unset(&value);
    FileDrag *drag = g_new(FileDrag, 1);
    *drag = (FileDrag) { g_ptr_array_ref(files), g_strdup(filesystem) };
    g_object_set_data_full(G_OBJECT(provider), "filemote-file-drag", drag, file_drag_free);
    return provider;
}

gboolean fm_is_file_drop(GdkDrop *drop)
{
    if (!drop)
        return FALSE;
    GdkContentFormats *formats = gdk_drop_get_formats(drop);
    return gdk_content_formats_contain_gtype(formats, GDK_TYPE_FILE_LIST) ||
           gdk_content_formats_contain_gtype(formats, G_TYPE_FILE) ||
           gdk_content_formats_contain_mime_type(formats, "text/uri-list") ||
           gdk_content_formats_contain_mime_type(formats, "application/vnd.portal.filetransfer") ||
           gdk_content_formats_contain_mime_type(formats, "application/vnd.portal.files");
}

static FileDrag *local_file_drag(GdkDrop *drop)
{
    GdkDrag *drag = gdk_drop_get_drag(drop);
    GdkContentProvider *provider = drag ? gdk_drag_get_content(drag) : NULL;
    return provider ? g_object_get_data(G_OBJECT(provider), "filemote-file-drag") : NULL;
}

static gboolean valid_destination(GPtrArray *files, GFile *folder, gboolean allow_same_folder)
{
    if (g_file_has_uri_scheme(folder, "trash"))
        return FALSE;

    gboolean new_location = FALSE;
    for (guint i = 0; i < files->len; i++) {
        GFile *file = g_ptr_array_index(files, i);
        if (g_file_equal(file, folder) || g_file_has_prefix(folder, file))
            return FALSE;
        g_autoptr(GFile) parent = g_file_get_parent(file);
        new_location |= !parent || !g_file_equal(parent, folder);
    }
    return new_location || (allow_same_folder && files->len);
}

static GdkDragAction drop_action(GdkDrop *drop, FileDrag *drag, GFile *folder, const char *filesystem,
                                 FmTransferMode *mode)
{
    GdkDragAction actions = gdk_drop_get_actions(drop);
    /* An external source can delete its files when it receives a MOVE reply.
     * Accept copies from those sources. In-app moves are owned by Filemote. */
    if (!drag)
        return actions & GDK_ACTION_COPY;
    GdkDevice *device = gdk_drop_get_device(drop);
    GdkSeat *seat = device ? gdk_device_get_seat(device) : NULL;
    GdkDevice *keyboard = seat ? gdk_seat_get_keyboard(seat) : NULL;
    GdkModifierType modifiers = keyboard ? gdk_device_get_modifier_state(keyboard) : 0;
    GdkModifierType pointer_state;
    /* The X11 drag grabs input, so the keyboard's cached state can lag. */
    if (device && gdk_surface_get_device_position(gdk_drop_get_surface(drop), device, NULL, NULL, &pointer_state))
        modifiers = pointer_state;
    gboolean copy_requested = (modifiers & GDK_CONTROL_MASK) != 0;
    if (!valid_destination(drag->files, folder, copy_requested))
        return 0;
    if (copy_requested) {
        *mode = FM_TRANSFER_COPY_OR_DUPLICATE;
        return actions & GDK_ACTION_COPY;
    }
    if (modifiers & GDK_SHIFT_MASK)
        return actions & GDK_ACTION_MOVE;
    gboolean same_filesystem = filesystem && g_strcmp0(filesystem, drag->filesystem) == 0;
    if (same_filesystem && (actions & GDK_ACTION_MOVE))
        return GDK_ACTION_MOVE;
    return actions & GDK_ACTION_COPY;
}

static void highlight_folder(FileDrop *context, GtkWidget *widget)
{
    g_autoptr(GtkWidget) old = g_weak_ref_get(&context->highlight);
    if (widget == old)
        return;
    if (old)
        gtk_widget_remove_css_class(old, "file-drop-target");
    if (widget)
        gtk_widget_add_css_class(widget, "file-drop-target");
    g_weak_ref_set(&context->highlight, widget);
}

static void file_drop_free(gpointer data)
{
    FileDrop *context = data;
    g_weak_ref_clear(&context->highlight);
    g_free(context);
}

static gboolean accept_files(GtkDropTarget *target, GdkDrop *drop, gpointer data)
{
    (void) target;
    (void) data;
    return fm_is_file_drop(drop) &&
           ((gdk_drop_get_actions(drop) & GDK_ACTION_COPY) || local_file_drag(drop));
}

static GdkDragAction file_drop_motion(GtkDropTarget *target, double x, double y, gpointer data)
{
    FileDrop *context = data;
    GdkDrop *drop = gtk_drop_target_get_current_drop(target);
    const char *filesystem = NULL;
    GtkWidget *highlight = NULL;
    g_autoptr(GFile) folder = context->resolve(x, y, &filesystem, &highlight, context->data);
    GdkDragAction action = 0;
    FmTransferMode mode = FM_TRANSFER_COPY;
    if (drop && folder && !g_file_has_uri_scheme(folder, "trash"))
        action = drop_action(drop, local_file_drag(drop), folder, filesystem, &mode);
    highlight_folder(context, action ? highlight : NULL);
    return action;
}

static void file_drop_leave(GtkDropTarget *target, gpointer data)
{
    (void) target;
    highlight_folder(data, NULL);
}

static gboolean files_dropped(GtkDropTarget *target, const GValue *value, double x, double y, gpointer data)
{
    FileDrop *context = data;
    highlight_folder(context, NULL);
    GdkDrop *drop = gtk_drop_target_get_current_drop(target);
    if (!drop)
        return FALSE;

    const char *filesystem = NULL;
    GtkWidget *highlight = NULL;
    g_autoptr(GFile) folder = context->resolve(x, y, &filesystem, &highlight, context->data);
    if (!folder)
        return FALSE;
    FileDrag *drag = local_file_drag(drop);
    FmTransferMode mode = FM_TRANSFER_COPY;
    GdkDragAction action = drop_action(drop, drag, folder, filesystem, &mode);
    if (!action)
        return FALSE;
    if (drag)
        return context->receive(drag->files, folder, action == GDK_ACTION_MOVE ? FM_TRANSFER_MOVE : mode, context->data);

    g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_object_unref);
    if (G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST)) {
        GdkFileList *file_list = g_value_get_boxed(value);
        for (GSList *item = file_list ? gdk_file_list_get_files(file_list) : NULL; item; item = item->next)
            g_ptr_array_add(files, g_object_ref(item->data));
    } else if (G_VALUE_HOLDS(value, G_TYPE_FILE)) {
        GFile *file = g_value_get_object(value);
        if (file)
            g_ptr_array_add(files, g_object_ref(file));
    }
    return valid_destination(files, folder, FALSE) && context->receive(files, folder, FM_TRANSFER_COPY, context->data);
}

void fm_drop_files_on(GtkWidget *widget, FmDropFolder resolve, FmReceiveFiles receive, gpointer data)
{
    GtkDropTarget *target = gtk_drop_target_new(G_TYPE_INVALID, GDK_ACTION_COPY | GDK_ACTION_MOVE);
    GType types[] = { GDK_TYPE_FILE_LIST, G_TYPE_FILE };
    gtk_drop_target_set_gtypes(target, types, G_N_ELEMENTS(types));
    gtk_drop_target_set_preload(target, TRUE);

    FileDrop *context = g_new0(FileDrop, 1);
    context->resolve = resolve;
    context->receive = receive;
    context->data = data;
    g_weak_ref_init(&context->highlight, NULL);
    g_object_set_data_full(G_OBJECT(target), "filemote-file-drop", context, file_drop_free);
    g_signal_connect(target, "accept", G_CALLBACK(accept_files), context);
    g_signal_connect(target, "enter", G_CALLBACK(file_drop_motion), context);
    g_signal_connect(target, "motion", G_CALLBACK(file_drop_motion), context);
    g_signal_connect(target, "leave", G_CALLBACK(file_drop_leave), context);
    g_signal_connect(target, "drop", G_CALLBACK(files_dropped), context);
    gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(target));
}
