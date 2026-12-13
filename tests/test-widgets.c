#include "columns.h"
#include "drag.h"

static GtkEventController *controller(GtkWidget *widget, GType type)
{
    g_autoptr(GListModel) controllers = gtk_widget_observe_controllers(widget);
    for (guint i = 0; i < g_list_model_get_n_items(controllers); i++) {
        g_autoptr(GtkEventController) item = g_list_model_get_item(controllers, i);
        if (g_type_is_a(G_OBJECT_TYPE(item), type))
            return g_steal_pointer(&item);
    }
    g_assert_not_reached();
}

static void apply_layout(const FmColumnLayout *layout, gpointer data)
{
    *(FmColumnLayout *) data = *layout;
}

static void column_picker(void)
{
    FmColumnLayout layout = fm_columns_default();
    g_autoptr(GtkPopover) picker = g_object_ref_sink(fm_columns_picker(&layout, TRUE, apply_layout, &layout));
    GtkWidget *body = gtk_popover_get_child(picker);
    GtkWidget *scroll = gtk_widget_get_next_sibling(gtk_widget_get_first_child(body));
    GtkWidget *viewport = gtk_scrolled_window_get_child(GTK_SCROLLED_WINDOW(scroll));
    GtkWidget *rows = gtk_viewport_get_child(GTK_VIEWPORT(viewport));
    GtkWidget *name = gtk_widget_get_first_child(rows);
    GtkWidget *size = gtk_widget_get_next_sibling(name);
    GtkWidget *modified = gtk_widget_get_next_sibling(gtk_widget_get_next_sibling(size));
    GtkWidget *check = gtk_widget_get_first_child(name);
    gtk_check_button_set_active(GTK_CHECK_BUTTON(gtk_widget_get_first_child(size)), FALSE);
    gtk_check_button_set_active(GTK_CHECK_BUTTON(gtk_widget_get_first_child(modified)), FALSE);
    g_assert_cmpuint(layout.visible, ==, 1u << COL_NAME);
    g_assert_false(gtk_widget_get_sensitive(check));
    gtk_check_button_set_active(GTK_CHECK_BUTTON(check), FALSE);
    g_assert_true(gtk_check_button_get_active(GTK_CHECK_BUTTON(check)));

    g_autoptr(GtkEventController) keys = controller(gtk_widget_get_last_child(name), GTK_TYPE_EVENT_CONTROLLER_KEY);
    gboolean handled = FALSE;
    g_signal_emit_by_name(keys, "key-pressed", GDK_KEY_Down, 0, 0, &handled);
    g_assert_false(handled);
    g_signal_emit_by_name(keys, "key-pressed", GDK_KEY_Up, 0, GDK_CONTROL_MASK, &handled);
    g_assert_true(handled);
    g_assert_cmpint(layout.order[0], ==, COL_NAME);
    g_signal_emit_by_name(keys, "key-pressed", GDK_KEY_Down, 0, GDK_CONTROL_MASK, &handled);
    g_assert_true(handled);
    g_assert_cmpint(layout.order[0], ==, COL_SIZE);
    g_assert_cmpint(layout.order[1], ==, COL_NAME);
    g_assert_true(gtk_widget_get_first_child(rows) == size);
    g_signal_emit_by_name(gtk_widget_get_last_child(body), "clicked");
    g_assert_cmpuint(layout.visible, ==, 0);
    g_assert_cmpint(layout.order[0], ==, COL_NAME);
    g_assert_true(gtk_widget_get_first_child(rows) == name);
    g_assert_true(gtk_widget_get_sensitive(check));
}

/* Feed the real drop controller deterministic input without grabbing the
 * pointer. The two opaque handles are used only by these wrapped getters. */
static struct {
    GdkContentProvider *provider;
    GdkDragAction actions;
    GdkModifierType modifiers;
    GFile *folder, *source;
    const char *filesystem;
    guint received;
    FmTransferMode mode;
} drop;

GdkDrop *__wrap_gtk_drop_target_get_current_drop(GtkDropTarget *target)
{
    (void) target;
    return (GdkDrop *) &drop;
}

GdkDragAction __wrap_gdk_drop_get_actions(GdkDrop *event)
{
    g_assert_true(event == (GdkDrop *) &drop);
    return drop.actions;
}

GdkDrag *__wrap_gdk_drop_get_drag(GdkDrop *event)
{
    g_assert_true(event == (GdkDrop *) &drop);
    return (GdkDrag *) drop.provider;
}

GdkContentProvider *__wrap_gdk_drag_get_content(GdkDrag *drag)
{
    g_assert_true(drag == (GdkDrag *) drop.provider);
    return drop.provider;
}

GdkDevice *__wrap_gdk_drop_get_device(GdkDrop *event)
{
    (void) event;
    return gdk_seat_get_pointer(gdk_display_get_default_seat(gdk_display_get_default()));
}

GdkSurface *__wrap_gdk_drop_get_surface(GdkDrop *event)
{
    (void) event;
    return NULL;
}

gboolean __wrap_gdk_surface_get_device_position(GdkSurface *surface, GdkDevice *device,
                                               double *x, double *y, GdkModifierType *state)
{
    (void) surface;
    (void) device;
    (void) x;
    (void) y;
    *state = drop.modifiers;
    return TRUE;
}

static GFile *resolve(double x, double y, const char **filesystem, GtkWidget **highlight, gpointer data)
{
    (void) x;
    (void) y;
    *filesystem = drop.filesystem;
    *highlight = data;
    return g_object_ref(drop.folder);
}

static gboolean receive(GPtrArray *files, GFile *folder, FmTransferMode mode, gpointer data)
{
    (void) data;
    g_assert_cmpuint(files->len, ==, 1);
    g_assert_true(g_file_equal(files->pdata[0], drop.source));
    g_assert_true(g_file_equal(folder, drop.folder));
    drop.received++;
    drop.mode = mode;
    return TRUE;
}

static void drop_files(gconstpointer data)
{
    gboolean local = GPOINTER_TO_INT(data);
    g_autoptr(GtkWidget) widget = g_object_ref_sink(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    fm_drop_files_on(widget, resolve, receive, widget);
    g_autoptr(GtkEventController) target = controller(widget, GTK_TYPE_DROP_TARGET);
    g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_object_unref);
    g_assert_null(fm_file_drag_content(files, "disk"));
    drop.source = g_file_new_for_path("/source/item");
    g_ptr_array_add(files, drop.source);
    g_autoptr(GdkContentProvider) provider = fm_file_drag_content(files, "disk");
    drop.provider = local ? provider : NULL;
    g_auto(GValue) value = G_VALUE_INIT;
    g_value_init(&value, GDK_TYPE_FILE_LIST);
    g_assert_true(gdk_content_provider_get_value(provider, &value, NULL));

    const GdkDragAction both = GDK_ACTION_MOVE | GDK_ACTION_COPY;
    const struct {
        const char *uri, *filesystem;
        GdkModifierType modifiers;
        GdkDragAction actions;
        int internal, external;
    } cases[] = {
        { "file:///other", "disk", 0, both, FM_TRANSFER_MOVE, FM_TRANSFER_COPY },
        { "file:///other", "usb", 0, both, FM_TRANSFER_COPY, FM_TRANSFER_COPY },
        { "file:///other", NULL, 0, both, FM_TRANSFER_COPY, FM_TRANSFER_COPY },
        { "file:///other", "usb", GDK_SHIFT_MASK, both, FM_TRANSFER_MOVE, FM_TRANSFER_COPY },
        { "file:///other", "disk", 0, GDK_ACTION_MOVE, FM_TRANSFER_MOVE, -1 },
        { "file:///other", "disk", GDK_SHIFT_MASK, GDK_ACTION_COPY, -1, FM_TRANSFER_COPY },
        { "file:///source", "disk", 0, both, -1, -1 },
        { "file:///source", "disk", GDK_CONTROL_MASK, both, FM_TRANSFER_COPY_OR_DUPLICATE, -1 },
        { "file:///source/item", "disk", 0, both, -1, -1 },
        { "file:///source/item/child", "disk", GDK_CONTROL_MASK, both, -1, -1 },
        { "trash:///", NULL, 0, both, -1, -1 }
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(GFile) folder = g_file_new_for_uri(cases[i].uri);
        drop.folder = folder;
        drop.filesystem = cases[i].filesystem;
        drop.actions = cases[i].actions;
        drop.modifiers = cases[i].modifiers;
        drop.received = 0;
        int expected = local ? cases[i].internal : cases[i].external;
        GdkDragAction action = 0;
        g_signal_emit_by_name(target, "motion", 1.0, 1.0, &action);
        if (local) {
            GdkDragAction expected_action = expected < 0 ? 0 :
                (expected == FM_TRANSFER_MOVE ? GDK_ACTION_MOVE : GDK_ACTION_COPY);
            g_assert_cmpint(action, ==, expected_action);
        }
        g_assert_cmpint(gtk_widget_has_css_class(widget, "file-drop-target"), ==, action != 0);
        gboolean accepted = FALSE;
        g_signal_emit_by_name(target, "drop", &value, 1.0, 1.0, &accepted);
        g_assert_cmpint(accepted, ==, expected >= 0);
        g_assert_cmpuint(drop.received, ==, accepted);
        if (accepted)
            g_assert_cmpint(drop.mode, ==, expected);
        g_assert_false(gtk_widget_has_css_class(widget, "file-drop-target"));
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    gtk_init();
    g_test_add_func("/columns/picker", column_picker);
    g_test_add_data_func("/drag/internal", GINT_TO_POINTER(TRUE), drop_files);
    g_test_add_data_func("/drag/external", NULL, drop_files);
    return g_test_run();
}
