#define _DEFAULT_SOURCE
#include "columns.h"
#include "uri.h"

#include <string.h>
#include <sys/stat.h>

const FmColumnSpec fm_column_specs[COL_COUNT] = {
    [COL_NAME]        = { "name", "Name", 244 },
    [COL_SIZE]        = { "size", "Size", 85 },
    [COL_TYPE]        = { "type", "Type", 120 },
    [COL_MODIFIED]    = { "modified", "Modified", 148 },
    [COL_EXTENSION]   = { "extension", "Extension", 100 },
    [COL_CREATED]     = { "created", "Created", 148 },
    [COL_ACCESSED]    = { "accessed", "Accessed", 148 },
    [COL_CHANGED]     = { "changed", "Metadata Changed", 155 },
    [COL_ALLOCATED]   = { "allocated", "Allocated Size", 120 },
    [COL_MIME]        = { "mime", "MIME Type", 175 },
    [COL_OWNER]       = { "owner", "Owner", 105 },
    [COL_GROUP]       = { "group", "Group", 105 },
    [COL_PERMISSIONS] = { "permissions", "Permissions", 110 },
    [COL_PATH]        = { "path", "Path", 285 },
    [COL_LINK_TARGET] = { "link-target", "Link Target", 240 },
    [COL_INODE]       = { "inode", "Inode", 115 },
    [COL_HARD_LINKS]  = { "hard-links", "Hard Links", 100 },
};

G_STATIC_ASSERT(COL_COUNT <= sizeof(guint) * 8);

FmColumnLayout fm_columns_default(void)
{
    FmColumnLayout layout = { 0 };
    for (Column column = 0; column < COL_COUNT; column++)
        layout.order[column] = column;
    return layout;
}

guint fm_columns_visible(const FmColumnLayout *layout, gboolean compact)
{
    if (layout->visible)
        return layout->visible;

    guint visible = (1u << COL_NAME) | (1u << COL_SIZE) | (1u << COL_MODIFIED);
    return compact ? visible : visible | (1u << COL_TYPE);
}

static Column lookup_column(const char *id)
{
    for (Column column = 0; column < COL_COUNT; column++) {
        if (g_str_equal(fm_column_specs[column].id, id))
            return column;
    }
    return COL_COUNT;
}

void fm_columns_load(FmColumnLayout *layout, GKeyFile *settings)
{
    *layout = fm_columns_default();
    g_auto(GStrv) order = g_key_file_get_string_list(settings, "Columns", "Order", NULL, NULL);
    guint seen = 0;
    guint position = 0;
    for (guint i = 0; order && order[i]; i++) {
        Column column = lookup_column(order[i]);
        if (column != COL_COUNT && !(seen & (1u << column))) {
            seen |= 1u << column;
            layout->order[position++] = column;
        }
    }
    for (Column column = 0; column < COL_COUNT; column++) {
        if (!(seen & (1u << column)))
            layout->order[position++] = column;
    }

    g_auto(GStrv) visible = g_key_file_get_string_list(settings, "Columns", "Visible", NULL, NULL);
    for (guint i = 0; visible && visible[i]; i++) {
        Column column = lookup_column(visible[i]);
        if (column != COL_COUNT)
            layout->visible |= 1u << column;
    }
}

void fm_columns_save(const FmColumnLayout *layout, GKeyFile *settings)
{
    const char *order[COL_COUNT];
    const char *visible[COL_COUNT];
    guint count = 0;
    for (guint i = 0; i < COL_COUNT; i++) {
        Column column = layout->order[i];
        order[i] = fm_column_specs[column].id;
        if (layout->visible & (1u << column))
            visible[count++] = order[i];
    }
    g_key_file_set_string_list(settings, "Columns", "Order", order, COL_COUNT);
    if (count)
        g_key_file_set_string_list(settings, "Columns", "Visible", visible, count);
    else
        g_key_file_remove_key(settings, "Columns", "Visible", NULL);
}

static gboolean is_folder(GFileInfo *info)
{
    return g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
}

static const char *suffix(GFileInfo *info)
{
    const char *name = g_file_info_get_display_name(info);
    const char *dot = strrchr(name, '.');
    return dot && dot != name && dot[1] && !is_folder(info) ? dot + 1 : NULL;
}

void fm_columns_index_file(GFileInfo *info)
{
    g_autofree char *folded = g_utf8_casefold(g_file_info_get_display_name(info), -1);
    g_object_set_data_full(G_OBJECT(info), "filemote-sort-key",
                           g_utf8_collate_key_for_filename(folded, -1), g_free);
    char *type = fm_file_type(info);
    g_object_set_data_full(G_OBJECT(info), "filemote-type", type, g_free);
    g_object_set_data_full(G_OBJECT(info), "filemote-type-key", g_utf8_collate_key(type, -1), g_free);
}

static const char *time_attributes[][2] = {
    [COL_MODIFIED] = { G_FILE_ATTRIBUTE_TIME_MODIFIED, G_FILE_ATTRIBUTE_TIME_MODIFIED_USEC },
    [COL_CREATED] = { G_FILE_ATTRIBUTE_TIME_CREATED, G_FILE_ATTRIBUTE_TIME_CREATED_USEC },
    [COL_ACCESSED] = { G_FILE_ATTRIBUTE_TIME_ACCESS, G_FILE_ATTRIBUTE_TIME_ACCESS_USEC },
    [COL_CHANGED] = { G_FILE_ATTRIBUTE_TIME_CHANGED, G_FILE_ATTRIBUTE_TIME_CHANGED_USEC },
};

static int compare_number(guint64 a, guint64 b)
{
    return (a > b) - (a < b);
}

static int compare_time(Column column, GFileInfo *left, GFileInfo *right)
{
    const char *const *attributes = time_attributes[column];
    gboolean l_has_time = g_file_info_has_attribute(left, attributes[0]);
    gboolean r_has_time = g_file_info_has_attribute(right, attributes[0]);
    if (!l_has_time || !r_has_time)
        return l_has_time - r_has_time;

    gint64 l = (gint64) g_file_info_get_attribute_uint64(left, attributes[0]);
    gint64 r = (gint64) g_file_info_get_attribute_uint64(right, attributes[0]);
    if (l != r)
        return (l > r) - (l < r);
    return compare_number(g_file_info_get_attribute_uint32(left, attributes[1]),
                          g_file_info_get_attribute_uint32(right, attributes[1]));
}

static char *identity(GFileInfo *info, const char *name, const char *number)
{
    const char *value = g_file_info_get_attribute_string(info, name);
    if (value && *value)
        return g_strdup(value);
    if (g_file_info_has_attribute(info, number))
        return g_strdup_printf("%u", g_file_info_get_attribute_uint32(info, number));
    return NULL;
}

static int compare_identity(Column column, GFileInfo *left, GFileInfo *right)
{
    const char *name = column == COL_OWNER ? G_FILE_ATTRIBUTE_OWNER_USER : G_FILE_ATTRIBUTE_OWNER_GROUP;
    const char *number = column == COL_OWNER ? G_FILE_ATTRIBUTE_UNIX_UID : G_FILE_ATTRIBUTE_UNIX_GID;
    g_autofree char *l = identity(left, name, number);
    g_autofree char *r = identity(right, name, number);
    return l && r ? g_utf8_collate(l, r) : g_strcmp0(l, r);
}

int fm_column_compare(gconstpointer a, gconstpointer b, gpointer data)
{
    GFileInfo *left = G_FILE_INFO((gpointer) a);
    GFileInfo *right = G_FILE_INFO((gpointer) b);
    Column column = GPOINTER_TO_INT(data);
    switch (column) {
    case COL_SIZE:
        return compare_number(g_file_info_get_attribute_uint64(left, G_FILE_ATTRIBUTE_STANDARD_SIZE),
                              g_file_info_get_attribute_uint64(right, G_FILE_ATTRIBUTE_STANDARD_SIZE));
    case COL_TYPE:
        return g_strcmp0(g_object_get_data(G_OBJECT(left), "filemote-type-key"),
                         g_object_get_data(G_OBJECT(right), "filemote-type-key"));
    case COL_MODIFIED:
    case COL_CREATED:
    case COL_ACCESSED:
    case COL_CHANGED:
        return compare_time(column, left, right);
    case COL_EXTENSION: {
        const char *l = suffix(left);
        const char *r = suffix(right);
        return l && r ? g_ascii_strcasecmp(l, r) : g_strcmp0(l, r);
    }
    case COL_ALLOCATED:
        return compare_number(g_file_info_get_attribute_uint64(left, G_FILE_ATTRIBUTE_STANDARD_ALLOCATED_SIZE),
                              g_file_info_get_attribute_uint64(right, G_FILE_ATTRIBUTE_STANDARD_ALLOCATED_SIZE));
    case COL_MIME:
        return g_strcmp0(g_file_info_get_attribute_string(left, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE),
                         g_file_info_get_attribute_string(right, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE));
    case COL_OWNER:
    case COL_GROUP:
        return compare_identity(column, left, right);
    case COL_PERMISSIONS:
        return compare_number(g_file_info_get_attribute_uint32(left, G_FILE_ATTRIBUTE_UNIX_MODE) & 07777,
                              g_file_info_get_attribute_uint32(right, G_FILE_ATTRIBUTE_UNIX_MODE) & 07777);
    case COL_LINK_TARGET:
        return g_strcmp0(g_file_info_get_attribute_byte_string(left, G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET),
                         g_file_info_get_attribute_byte_string(right, G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET));
    case COL_INODE:
        return compare_number(g_file_info_get_attribute_uint64(left, G_FILE_ATTRIBUTE_UNIX_INODE),
                              g_file_info_get_attribute_uint64(right, G_FILE_ATTRIBUTE_UNIX_INODE));
    case COL_HARD_LINKS:
        return compare_number(g_file_info_get_attribute_uint32(left, G_FILE_ATTRIBUTE_UNIX_NLINK),
                              g_file_info_get_attribute_uint32(right, G_FILE_ATTRIBUTE_UNIX_NLINK));
    default:
        return g_strcmp0(g_object_get_data(G_OBJECT(left), "filemote-sort-key"),
                         g_object_get_data(G_OBJECT(right), "filemote-sort-key"));
    }
}

static char *permissions(GFileInfo *info)
{
    if (!g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_UNIX_MODE))
        return NULL;
    guint32 mode = g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_MODE);
    char text[] = "rwxrwxrwx";
    for (guint i = 0; i < 9; i++) {
        if (!(mode & (1u << (8 - i))))
            text[i] = '-';
    }
    if (mode & S_ISUID)
        text[2] = mode & S_IXUSR ? 's' : 'S';
    if (mode & S_ISGID)
        text[5] = mode & S_IXGRP ? 's' : 'S';
    if (mode & S_ISVTX)
        text[8] = mode & S_IXOTH ? 't' : 'T';
    return g_strdup(text);
}

char *fm_column_text(Column column, GFileInfo *info, GFile *folder)
{
    switch (column) {
    case COL_SIZE:
        return !is_folder(info) && g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_STANDARD_SIZE) ?
            g_format_size(g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_STANDARD_SIZE)) : NULL;
    case COL_TYPE:
        return g_strdup(g_object_get_data(G_OBJECT(info), "filemote-type"));
    case COL_MODIFIED:
    case COL_CREATED:
    case COL_ACCESSED:
    case COL_CHANGED: {
        const char *attribute = time_attributes[column][0];
        if (!g_file_info_has_attribute(info, attribute))
            return NULL;
        g_autoptr(GDateTime) date =
            g_date_time_new_from_unix_local((gint64) g_file_info_get_attribute_uint64(info, attribute));
        return date ? g_date_time_format(date, "%Y-%m-%d  %H:%M") : NULL;
    }
    case COL_EXTENSION:
        return g_strdup(suffix(info));
    case COL_ALLOCATED:
        return g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_STANDARD_ALLOCATED_SIZE) ?
            g_format_size(g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_STANDARD_ALLOCATED_SIZE)) : NULL;
    case COL_MIME: {
        const char *type = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE);
        return type ? g_content_type_get_mime_type(type) : NULL;
    }
    case COL_OWNER:
        return identity(info, G_FILE_ATTRIBUTE_OWNER_USER, G_FILE_ATTRIBUTE_UNIX_UID);
    case COL_GROUP:
        return identity(info, G_FILE_ATTRIBUTE_OWNER_GROUP, G_FILE_ATTRIBUTE_UNIX_GID);
    case COL_PERMISSIONS:
        return permissions(info);
    case COL_PATH: {
        if (!folder)
            return NULL;
        g_autoptr(GFile) file = g_file_get_child(folder, g_file_info_get_name(info));
        return fm_display_path(file);
    }
    case COL_LINK_TARGET: {
        const char *target = g_file_info_get_attribute_byte_string(info, G_FILE_ATTRIBUTE_STANDARD_SYMLINK_TARGET);
        return target ? g_filename_display_name(target) : NULL;
    }
    case COL_INODE:
        return g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_UNIX_INODE) ?
            g_strdup_printf("%" G_GUINT64_FORMAT, g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_UNIX_INODE)) : NULL;
    case COL_HARD_LINKS:
        return g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_UNIX_NLINK) ?
            g_strdup_printf("%u", g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_NLINK)) : NULL;
    default:
        return g_strdup(g_file_info_get_display_name(info));
    }
}

typedef struct {
    FmColumnLayout layout;
    GtkBox *list;
    GtkScrolledWindow *scroller;
    GtkWidget *rows[COL_COUNT], *checks[COL_COUNT];
    gboolean compact, syncing, dragging;
    int drag_from, drop_slot;
    double start_x, start_y, pointer_x, pointer_y;
    guint scroll_tick;
    void (*apply)(const FmColumnLayout *, gpointer);
    gpointer data;
} ColumnPicker;

static void update_picker(ColumnPicker *picker)
{
    picker->syncing = TRUE;
    GtkWidget *previous = NULL;
    guint visible = fm_columns_visible(&picker->layout, picker->compact);
    for (guint i = 0; i < COL_COUNT; i++) {
        Column column = picker->layout.order[i];
        guint bit = 1u << column;
        gtk_box_reorder_child_after(picker->list, picker->rows[column], previous);
        gtk_check_button_set_active(GTK_CHECK_BUTTON(picker->checks[column]), (visible & bit) != 0);
        gtk_widget_set_sensitive(picker->checks[column], visible != bit);
        previous = picker->rows[column];
    }
    picker->syncing = FALSE;
}

static void apply_picker(ColumnPicker *picker)
{
    update_picker(picker);
    picker->apply(&picker->layout, picker->data);
}

static void toggle_column(GtkCheckButton *button, gpointer data)
{
    ColumnPicker *picker = data;
    if (picker->syncing)
        return;

    Column column = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "filemote-column"));
    guint bit = 1u << column;
    guint visible = fm_columns_visible(&picker->layout, picker->compact);
    guint updated = gtk_check_button_get_active(button) ? visible | bit : visible & ~bit;
    if (!updated) {
        update_picker(picker);
        return;
    }
    picker->layout.visible = updated;
    apply_picker(picker);
}

static int column_position(ColumnPicker *picker, Column column)
{
    for (int i = 0; i < COL_COUNT; i++) {
        if (picker->layout.order[i] == column)
            return i;
    }
    g_assert_not_reached();
}

static void reorder_column(ColumnPicker *picker, int from, int to)
{
    if (from == to)
        return;

    Column *order = picker->layout.order;
    Column moved = order[from];
    if (from < to)
        memmove(order + from, order + from + 1, (to - from) * sizeof *order);
    else
        memmove(order + to + 1, order + to, (from - to) * sizeof *order);
    order[to] = moved;
    apply_picker(picker);
}

static GtkWidget *row_at(ColumnPicker *picker, int position)
{
    return picker->rows[picker->layout.order[position]];
}

static void set_drop_slot(ColumnPicker *picker, int slot)
{
    int previous = picker->drop_slot;
    if (previous == slot)
        return;

    if (previous >= 0) {
        GtkWidget *row = row_at(picker, MIN(previous, COL_COUNT - 1));
        gtk_widget_remove_css_class(row, previous == COL_COUNT ? "drop-after" : "drop-before");
    }
    picker->drop_slot = slot;
    if (slot >= 0 && slot != picker->drag_from && slot != picker->drag_from + 1) {
        GtkWidget *row = row_at(picker, MIN(slot, COL_COUNT - 1));
        gtk_widget_add_css_class(row, slot == COL_COUNT ? "drop-after" : "drop-before");
    }
}

static int pick_drop_slot(ColumnPicker *picker)
{
    GtkWidget *scroller = GTK_WIDGET(picker->scroller);
    double x = picker->pointer_x;
    double y = picker->pointer_y;
    if (x < 0 || x >= gtk_widget_get_width(scroller) || y < 0 || y >= gtk_widget_get_height(scroller))
        return -1;

    graphene_point_t point;
    if (!gtk_widget_compute_point(scroller, GTK_WIDGET(picker->list), &GRAPHENE_POINT_INIT(x, y), &point))
        return -1;

    for (int i = 0; i < COL_COUNT; i++) {
        graphene_rect_t bounds;
        if (gtk_widget_compute_bounds(row_at(picker, i), GTK_WIDGET(picker->list), &bounds) &&
            point.y < bounds.origin.y + bounds.size.height / 2)
            return i;
    }
    return COL_COUNT;
}

static gboolean scroll_while_dragging(GtkWidget *widget, GdkFrameClock *clock, gpointer data)
{
    (void) clock;
    ColumnPicker *picker = data;
    double height = gtk_widget_get_height(widget);
    double edge = MIN(30, height / 4);
    double x = picker->pointer_x;
    double y = picker->pointer_y;
    if (edge <= 0 || x < 0 || x >= gtk_widget_get_width(widget) || y < 0 || y >= height)
        return G_SOURCE_CONTINUE;

    GtkAdjustment *scroll = gtk_scrolled_window_get_vadjustment(picker->scroller);
    double value = gtk_adjustment_get_value(scroll);
    if (y < edge)
        gtk_adjustment_set_value(scroll, value - (edge - y) / 4);
    else if (y > height - edge)
        gtk_adjustment_set_value(scroll, value + (y - height + edge) / 4);
    set_drop_slot(picker, pick_drop_slot(picker));
    return G_SOURCE_CONTINUE;
}

static void stop_column_drag(ColumnPicker *picker)
{
    if (picker->scroll_tick) {
        gtk_widget_remove_tick_callback(GTK_WIDGET(picker->scroller), picker->scroll_tick);
        picker->scroll_tick = 0;
    }
    set_drop_slot(picker, -1);
    if (picker->dragging) {
        gtk_widget_remove_css_class(row_at(picker, picker->drag_from), "dragging");
        gtk_widget_set_cursor(GTK_WIDGET(picker->scroller), NULL);
    }
    picker->dragging = FALSE;
    picker->drag_from = -1;
}

static void begin_column_drag(GtkGestureDrag *gesture, double x, double y, gpointer data)
{
    ColumnPicker *picker = data;
    GtkWidget *scroller = GTK_WIDGET(picker->scroller);
    GtkWidget *target = gtk_widget_pick(scroller, x, y, GTK_PICK_DEFAULT);
    for (GtkWidget *widget = target; widget && widget != scroller; widget = gtk_widget_get_parent(widget)) {
        int id = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(widget), "filemote-drag-column"));
        if (id) {
            picker->drag_from = column_position(picker, id - 1);
            picker->start_x = x;
            picker->start_y = y;
            return;
        }
    }
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
}

static void update_column_drag(GtkGestureDrag *gesture, double dx, double dy, gpointer data)
{
    ColumnPicker *picker = data;
    if (picker->drag_from < 0)
        return;

    GtkWidget *scroller = GTK_WIDGET(picker->scroller);
    picker->pointer_x = picker->start_x + dx;
    picker->pointer_y = picker->start_y + dy;
    if (!picker->dragging) {
        if (!gtk_drag_check_threshold(scroller, picker->start_x, picker->start_y,
                                      picker->pointer_x, picker->pointer_y))
            return;
        gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
        picker->dragging = TRUE;
        gtk_widget_add_css_class(row_at(picker, picker->drag_from), "dragging");
        gtk_widget_set_cursor_from_name(scroller, "grabbing");
        picker->scroll_tick = gtk_widget_add_tick_callback(scroller, scroll_while_dragging, picker, NULL);
    }
    set_drop_slot(picker, pick_drop_slot(picker));
}

static void end_column_drag(GtkGestureDrag *gesture, double dx, double dy, gpointer data)
{
    (void) gesture;
    ColumnPicker *picker = data;
    int from = picker->drag_from;
    int slot = -1;
    if (picker->dragging) {
        picker->pointer_x = picker->start_x + dx;
        picker->pointer_y = picker->start_y + dy;
        slot = pick_drop_slot(picker);
    }
    stop_column_drag(picker);
    if (slot >= 0)
        reorder_column(picker, from, slot - (slot > from));
}

static void cancel_column_drag(GtkGesture *gesture, GdkEventSequence *sequence, gpointer data)
{
    (void) gesture;
    (void) sequence;
    stop_column_drag(data);
}

static void picker_unmapped(GtkWidget *widget, gpointer data)
{
    (void) widget;
    stop_column_drag(data);
}

static gboolean reorder_key(GtkEventControllerKey *controller, guint key, guint code,
                            GdkModifierType modifiers, gpointer data)
{
    (void) code;
    if ((modifiers & gtk_accelerator_get_default_mod_mask()) != GDK_CONTROL_MASK ||
        (key != GDK_KEY_Up && key != GDK_KEY_Down))
        return FALSE;

    ColumnPicker *picker = data;
    if (picker->dragging)
        return TRUE;
    GtkWidget *handle = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller));
    Column column = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(handle), "filemote-drag-column")) - 1;
    int from = column_position(picker, column);
    int to = CLAMP(from + (key == GDK_KEY_Up ? -1 : 1), 0, COL_COUNT - 1);
    reorder_column(picker, from, to);
    return TRUE;
}

static GtkWidget *make_drag_handle(ColumnPicker *picker, Column column)
{
    GtkWidget *handle = gtk_image_new_from_icon_name("list-drag-handle-symbolic");
    gtk_widget_add_css_class(handle, "column-drag-handle");
    gtk_widget_set_cursor_from_name(handle, "grab");
    gtk_widget_set_focusable(handle, TRUE);
    gtk_widget_set_tooltip_text(handle, "Drag to reorder");
    g_autofree char *label = g_strdup_printf("Reorder %s", fm_column_specs[column].title);
    gtk_accessible_update_property(GTK_ACCESSIBLE(handle), GTK_ACCESSIBLE_PROPERTY_LABEL, label,
                                   GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, "Press Ctrl+Up or Ctrl+Down to move", -1);
    g_object_set_data(G_OBJECT(handle), "filemote-drag-column", GINT_TO_POINTER(column + 1));

    GtkEventController *keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(reorder_key), picker);
    gtk_widget_add_controller(handle, keys);
    return handle;
}

static void reset_columns(GtkButton *button, gpointer data)
{
    (void) button;
    ColumnPicker *picker = data;
    picker->layout = fm_columns_default();
    apply_picker(picker);
}

GtkPopover *fm_columns_picker(const FmColumnLayout *layout, gboolean compact,
                             void (*apply)(const FmColumnLayout *, gpointer), gpointer data)
{
    GtkWidget *popover = gtk_popover_new();
    gtk_popover_set_position(GTK_POPOVER(popover), GTK_POS_RIGHT);
    gtk_widget_set_valign(popover, GTK_ALIGN_START);

    ColumnPicker *picker = g_new0(ColumnPicker, 1);
    picker->layout = *layout;
    picker->compact = compact;
    picker->drag_from = -1;
    picker->drop_slot = -1;
    picker->apply = apply;
    picker->data = data;
    g_object_set_data_full(G_OBJECT(popover), "filemote-column-picker", picker, g_free);

    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_widget_add_css_class(body, "column-picker");
    gtk_popover_set_child(GTK_POPOVER(popover), body);
    GtkWidget *title = gtk_label_new("Columns");
    gtk_widget_add_css_class(title, "heading");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
    gtk_box_append(GTK_BOX(body), title);

    GtkWidget *scroller = gtk_scrolled_window_new();
    picker->scroller = GTK_SCROLLED_WINDOW(scroller);
    gtk_scrolled_window_set_policy(picker->scroller, GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(picker->scroller, TRUE);
    gtk_scrolled_window_set_propagate_natural_width(picker->scroller, TRUE);
    gtk_scrolled_window_set_max_content_height(picker->scroller, 530);
    gtk_box_append(GTK_BOX(body), scroller);
    picker->list = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    gtk_scrolled_window_set_child(picker->scroller, GTK_WIDGET(picker->list));

    GtkGesture *drag = gtk_gesture_drag_new();
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drag), GTK_PHASE_CAPTURE);
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), GDK_BUTTON_PRIMARY);
    g_signal_connect(drag, "drag-begin", G_CALLBACK(begin_column_drag), picker);
    g_signal_connect(drag, "drag-update", G_CALLBACK(update_column_drag), picker);
    g_signal_connect(drag, "drag-end", G_CALLBACK(end_column_drag), picker);
    g_signal_connect(drag, "cancel", G_CALLBACK(cancel_column_drag), picker);
    gtk_widget_add_controller(scroller, GTK_EVENT_CONTROLLER(drag));
    g_signal_connect(scroller, "unmap", G_CALLBACK(picker_unmapped), picker);

    for (Column column = 0; column < COL_COUNT; column++) {
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
        GtkWidget *check = gtk_check_button_new_with_label(fm_column_specs[column].title);
        gtk_widget_set_hexpand(check, TRUE);
        g_object_set_data(G_OBJECT(check), "filemote-column", GINT_TO_POINTER(column));
        g_signal_connect(check, "toggled", G_CALLBACK(toggle_column), picker);
        picker->rows[column] = row;
        picker->checks[column] = check;
        gtk_widget_add_css_class(row, "column-option");
        gtk_box_append(GTK_BOX(row), check);
        gtk_box_append(GTK_BOX(row), make_drag_handle(picker, column));
        gtk_box_append(picker->list, row);
    }

    gtk_box_append(GTK_BOX(body), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    GtkWidget *reset = gtk_button_new_with_label("Restore Default Columns");
    gtk_widget_add_css_class(reset, "flat");
    g_signal_connect(reset, "clicked", G_CALLBACK(reset_columns), picker);
    gtk_box_append(GTK_BOX(body), reset);
    update_picker(picker);
    return GTK_POPOVER(popover);
}
