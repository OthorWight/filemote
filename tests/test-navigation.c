#define _POSIX_C_SOURCE 200809L
#include "actions.h"
#include "pane.h"
#include "settings.h"

#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static FmPane *left, *right, *second_tab;
static GFile *destination;
static FmTransferMode transfer_mode;
static FmActions *paste_actions;
static enum { DISPATCH_ONLY, NO_FILES, READ_ERROR, INVALID_LIST, VALID_LIST } reply;
static char *clipboard_uri;
static const char filter_name[] = "Café-Straße.txt";
static gint filename_folds;

char *__real_g_utf8_casefold(const char *text, gssize length);

char *__wrap_g_utf8_casefold(const char *text, gssize length)
{
    if (length == -1 && g_str_equal(text, filter_name))
        g_atomic_int_inc(&filename_folds);
    return __real_g_utf8_casefold(text, length);
}

int __real_main(int argc, char **argv);
FmTransferOutcome __real_fm_archive_extract(GFile *, GFile *, FmExtractionBudget *, GCancellable *,
                                            FmTransferProgress, gpointer, GError **);

/* Reach the real worker's confirmation path without creating 100,000 files. */
FmTransferOutcome __wrap_fm_archive_extract(GFile *file, GFile *folder, FmExtractionBudget *budget,
                                            GCancellable *cancel, FmTransferProgress progress,
                                            gpointer data, GError **error)
{
    if (g_str_has_suffix(g_file_peek_path(file), "/large.zip"))
        budget->entries = FM_EXTRACT_ENTRY_LIMIT;
    return __real_fm_archive_extract(file, folder, budget, cancel, progress, data, error);
}

void __real_fm_actions_paste(FmActions *actions, GFile *folder);
FmPane *__real_fm_pane_new(GFile *initial, gboolean hidden, const FmPaneCallbacks *callbacks);

FmPane *__wrap_fm_pane_new(GFile *initial, gboolean hidden, const FmPaneCallbacks *callbacks)
{
    FmPane *pane = __real_fm_pane_new(initial, hidden, callbacks);
    if (!left)
        left = pane;
    else if (!right)
        right = pane;
    else
        second_tab = pane;
    return pane;
}

/* Observe dispatch without reading the desktop clipboard or moving real files. */
void __wrap_fm_actions_transfer(FmActions *actions, GPtrArray *files, GFile *folder, FmTransferMode mode)
{
    (void) actions;
    g_assert_cmpuint(files->len, ==, 1);
    transfer_mode = mode;
    g_set_object(&destination, folder);
}

void __wrap_fm_actions_paste(FmActions *actions, GFile *folder)
{
    if (reply == DISPATCH_ONLY)
        g_set_object(&destination, folder);
    else {
        paste_actions = actions;
        __real_fm_actions_paste(actions, folder);
    }
}

/* Supply deterministic asynchronous replies without changing the desktop clipboard. */
void __wrap_gdk_clipboard_read_async(GdkClipboard *clipboard, const char **formats, int priority,
                                     GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
    (void) formats;
    (void) priority;
    g_autoptr(GTask) task = g_task_new(clipboard, cancel, callback, data);
    if (reply == NO_FILES) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "No file format");
        return;
    }
    const char *text = reply == VALID_LIST ? clipboard_uri : "not a URI";
    GInputStream *stream = g_memory_input_stream_new_from_data(text, -1, NULL);
    if (reply == READ_ERROR)
        g_assert_true(g_input_stream_close(stream, NULL, NULL));
    g_task_return_pointer(task, stream, g_object_unref);
}

GInputStream *__wrap_gdk_clipboard_read_finish(GdkClipboard *clipboard, GAsyncResult *result,
                                               const char **mime, GError **error)
{
    g_assert_true(g_task_is_valid(result, clipboard));
    *mime = "text/uri-list";
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void wait_for_loads(void)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (fm_pane_requested_location(left) || fm_pane_requested_location(right) ||
           (second_tab && fm_pane_requested_location(second_tab))) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(1000);
    }
}

static void check_action(GtkWindow *window, const char *name, GFile *expected)
{
    GAction *action = g_action_map_lookup_action(G_ACTION_MAP(window), name);
    g_assert_nonnull(action);
    g_test_message("Checking %s while %s", name, expected ? "available" : "unavailable");
    g_assert_cmpint(g_action_get_enabled(action), ==, (expected != NULL));
    /* Bypass the enabled check to exercise dispatch from a stale command palette. */
    g_signal_emit_by_name(action, "activate", NULL);
    if (expected) {
        g_assert_nonnull(destination);
        g_assert_true(g_file_equal(destination, expected));
        g_clear_object(&destination);
    } else {
        g_assert_null(destination);
    }
}

static gboolean exercise_navigation(gpointer data)
{
    GFile *next = data;
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    fm_pane_select_all(left);
    g_autoptr(GFile) previous = g_object_ref(fm_pane_location(right));
    check_action(window, "copy-other", previous);

    /* No main loop iteration between requesting navigation and dispatch. */
    fm_pane_go(right, next);
    check_action(window, "copy-other", NULL);
    check_action(window, "move-other", NULL);
    check_action(window, "paste", fm_pane_location(left));
    wait_for_loads();
    check_action(window, "copy-other", next);
    g_assert_cmpint(transfer_mode, ==, FM_TRANSFER_COPY);
    check_action(window, "move-other", next);
    g_assert_cmpint(transfer_mode, ==, FM_TRANSFER_MOVE);

    fm_pane_refresh(right);
    check_action(window, "copy-other", next);
    wait_for_loads();
    g_autoptr(GFile) missing = g_file_get_child(next, "missing");
    fm_pane_go(right, missing);
    check_action(window, "move-other", NULL);
    wait_for_loads();
    check_action(window, "move-other", next);

    /* Superseding an outstanding request with the current folder is safe. */
    fm_pane_go(right, previous);
    check_action(window, "copy-other", NULL);
    fm_pane_go(right, next);
    check_action(window, "copy-other", next);
    wait_for_loads();

    fm_pane_go(left, next);
    check_action(window, "paste", NULL);
    check_action(window, "copy-other", NULL);
    check_action(window, "move-other", NULL);
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(window), "new-file"));
    g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(window), "compress"));
    wait_for_loads();
    check_action(window, "paste", next);
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static void navigate(GtkWindow *window, const char *command)
{
    GActionGroup *actions = G_ACTION_GROUP(window);
    g_assert_true(g_action_group_get_action_enabled(actions, command));
    g_action_group_activate_action(actions, command, NULL);
    wait_for_loads();
}

static gboolean exercise_history(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    g_autoptr(GFile) source = g_object_ref(fm_pane_location(left));
    g_autoptr(GFile) previous = g_object_ref(fm_pane_location(right));
    fm_pane_go(left, data);
    wait_for_loads();
    navigate(window, "other-pane");
    fm_pane_go(right, source);
    wait_for_loads();
    navigate(window, "back");
    g_assert_true(g_file_equal(fm_pane_location(right), previous));
    g_assert_true(g_file_equal(fm_pane_location(left), data));
    navigate(window, "new-tab");
    g_assert_nonnull(second_tab);
    g_assert_true(g_file_equal(fm_pane_location(second_tab), previous));
    g_assert_false(fm_pane_can_forward(second_tab));
    g_assert_false(fm_pane_can_back(second_tab));
    fm_pane_go(second_tab, data);
    wait_for_loads();
    navigate(window, "previous-tab");
    navigate(window, "forward");
    g_assert_true(g_file_equal(fm_pane_location(right), source));
    navigate(window, "other-pane");
    navigate(window, "back");
    g_assert_true(g_file_equal(fm_pane_location(left), source));
    g_autoptr(GFile) missing = g_file_get_child(data, "missing");
    fm_pane_go(left, missing);
    wait_for_loads();
    g_assert_true(fm_pane_can_forward(left));
    fm_pane_go(left, previous);
    wait_for_loads();
    g_assert_false(fm_pane_can_forward(left));
    navigate(window, "next-tab");
    navigate(window, "back");
    g_assert_true(g_file_equal(fm_pane_location(second_tab), previous));
    g_assert_true(g_file_equal(fm_pane_location(right), source));
    second_tab = NULL;
    navigate(window, "close-tab");
    check_action(window, "paste", previous);
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static gboolean exercise_selection(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    g_autoptr(GFile) same = g_file_get_child(data, "same");
    g_autoptr(GFile) replaced = g_file_get_child(data, "replaced");
    g_autoptr(GFile) removed = g_file_get_child(data, "removed");
    g_autoptr(GFile) added = g_file_get_child(data, "added");
    g_assert_true(g_file_set_contents(g_file_peek_path(same), "stable", -1, NULL));
    g_assert_true(g_file_set_contents(g_file_peek_path(replaced), "old", -1, NULL));
    g_assert_true(g_file_set_contents(g_file_peek_path(removed), "old", -1, NULL));
    fm_pane_go(left, data);
    wait_for_loads();
    fm_pane_select_all(left);
    g_assert_cmpuint(fm_pane_selection_count(left), ==, 3);
    /* Retain one path, replace another atomically and reorder the model. */
    g_assert_true(g_file_set_contents(g_file_peek_path(replaced), "new", -1, NULL));
    g_assert_true(g_file_delete(removed, NULL, NULL));
    g_assert_true(g_file_set_contents(g_file_peek_path(added), "new", -1, NULL));
    navigate(window, "refresh");
    g_assert_cmpuint(fm_pane_count(left), ==, 3);
    g_autoptr(GPtrArray) selected = fm_pane_selection(left);
    g_assert_cmpuint(selected->len, ==, 1);
    g_assert_true(g_file_equal(selected->pdata[0], same));
    g_assert_true(fm_check_selection(selected->pdata[0], NULL));
    fm_pane_set_grid(left, TRUE);
    navigate(window, "refresh");
    g_autoptr(GFileInfo) single = fm_pane_single_info(left);
    g_assert_nonnull(single);
    g_assert_cmpstr(g_file_info_get_name(single), ==, "same");
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static gboolean exercise_filter(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    const char *names[] = { filter_name, "Cafe-Strasse.txt", ".Café-Strasse.txt" };
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        g_autoptr(GFile) file = g_file_get_child(data, names[i]);
        g_assert_true(g_file_set_contents(g_file_peek_path(file), "", 0, NULL));
    }
    fm_pane_go(left, data);
    wait_for_loads();
    g_assert_cmpuint(fm_pane_count(left), ==, 2);
    fm_pane_find(left);
    GtkWidget *entry = gtk_widget_get_ancestor(gtk_window_get_focus(window), GTK_TYPE_SEARCH_ENTRY);
    g_assert_nonnull(entry);

    /* Count calls on the filename, independently of query folding or GTK timing. */
    gint indexed = g_atomic_int_get(&filename_folds);
    g_assert_cmpint(indexed, >, 0);
    gtk_editable_set_text(GTK_EDITABLE(entry), "CAFE\u0301\u2003STRASSE");
    g_assert_cmpuint(fm_pane_count(left), ==, 1);
    fm_pane_select_all(left);
    g_autoptr(GFileInfo) match = fm_pane_single_info(left);
    g_assert_cmpstr(g_file_info_get_name(match), ==, filter_name);
    fm_pane_set_hidden(left, TRUE);
    g_assert_cmpuint(fm_pane_count(left), ==, 2);
    gtk_editable_set_text(GTK_EDITABLE(entry), "not present");
    g_assert_cmpuint(fm_pane_count(left), ==, 0);
    gtk_editable_set_text(GTK_EDITABLE(entry), "É s s");
    g_assert_cmpuint(fm_pane_count(left), ==, 2);
    g_assert_cmpint(g_atomic_int_get(&filename_folds), ==, indexed);

    fm_pane_refresh(left);
    wait_for_loads();
    g_assert_cmpuint(fm_pane_count(left), ==, 2);
    gtk_editable_set_text(GTK_EDITABLE(entry), "");
    g_assert_cmpuint(fm_pane_count(left), ==, 3);
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static void check_write_commands(GtkWindow *window, gboolean enabled)
{
    const char *names[] = { "paste", "delete-permanently", "copy-other", "move-other", "rename", "new-file" };
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        gboolean actual = g_action_group_get_action_enabled(G_ACTION_GROUP(window), names[i]);
        if (actual != enabled)
            g_error("Expected %s to be %s", names[i], enabled ? "enabled" : "disabled");
    }
}

static gboolean exercise_failed_refresh(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    GActionGroup *actions = G_ACTION_GROUP(window);
    wait_for_loads();
    fm_pane_select_all(left);
    g_autoptr(GFile) source = g_object_ref(fm_pane_location(left));
    g_autoptr(GFile) moved = g_file_get_child(data, "moved");
    g_autoptr(GFile) missing = g_file_get_child(data, "missing");

    /* Failed navigation leaves a valid listing and selection alone. */
    fm_pane_go(left, missing);
    wait_for_loads();
    g_assert_cmpuint(fm_pane_selection_count(left), ==, 1);
    check_write_commands(window, TRUE);

    fm_pane_focus(left);
    g_assert_cmpint(g_rename(g_file_peek_path(source), g_file_peek_path(moved)), ==, 0);
    g_action_group_activate_action(actions, "refresh", NULL);
    wait_for_loads();
    g_assert_cmpuint(fm_pane_selection_count(left), ==, 0);
    g_assert_cmpuint(fm_pane_total(left), ==, 0);
    g_assert_true(fm_pane_is_unavailable(left));
    g_assert_true(gtk_window_get_focus(window) == fm_pane_widget(left));
    g_assert_true(g_file_equal(fm_pane_saved_location(left), source));
    g_assert_true(g_action_group_get_action_enabled(actions, "refresh"));
    g_assert_true(g_action_group_get_action_enabled(actions, "up"));
    g_assert_null(fm_pane_drop_folder(left, NULL));
    check_write_commands(window, FALSE);
    const char *blocked[] = { "open", "select-all", "copy", "cut", "trash", "compress", "new-folder" };
    for (guint i = 0; i < G_N_ELEMENTS(blocked); i++)
        g_assert_false(g_action_group_get_action_enabled(actions, blocked[i]));
    check_action(window, "paste", NULL);
    check_action(window, "move-other", NULL);

    /* View changes and another failed navigation must not revive the listing. */
    g_action_group_activate_action(actions, "hidden", NULL);
    fm_pane_go(left, missing);
    wait_for_loads();
    fm_pane_select_all(left);
    check_write_commands(window, FALSE);
    g_assert_true(g_file_equal(fm_pane_saved_location(left), source));

    /* A different directory can appear under the same name before retry. */
    g_assert_true(g_file_make_directory(source, NULL, NULL));
    g_autoptr(GFile) item = g_file_get_child(source, "item");
    g_assert_true(g_file_set_contents(g_file_peek_path(item), "replacement", -1, NULL));
    g_action_group_activate_action(actions, "refresh", NULL);
    check_write_commands(window, FALSE);
    wait_for_loads();
    g_assert_false(fm_pane_is_unavailable(left));
    g_assert_true(gtk_widget_is_ancestor(gtk_window_get_focus(window), fm_pane_widget(left)));
    g_assert_cmpuint(fm_pane_count(left), ==, 1);
    g_assert_cmpuint(fm_pane_selection_count(left), ==, 0);
    fm_pane_select_all(left);
    g_assert_cmpuint(fm_pane_selection_count(left), ==, 1);
    g_assert_false(fm_pane_is_unavailable(right));
    check_write_commands(window, TRUE);
    check_action(window, "paste", source);

    /* New files in the replacement directory should trigger a refresh. */
    g_autoptr(GFile) added = g_file_get_child(source, "added");
    g_assert_true(g_file_set_contents(g_file_peek_path(added), "new", -1, NULL));
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (fm_pane_count(left) != 2) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(1000);
    }
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static gboolean exercise_failed_destination(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    fm_pane_select_all(left);
    g_assert_true(g_file_delete(fm_pane_location(right), NULL, NULL));
    fm_pane_refresh(right);
    wait_for_loads();
    check_action(window, "copy-other", NULL);
    check_action(window, "move-other", NULL);
    check_action(window, "paste", fm_pane_location(left));
    fm_pane_go(right, data);
    wait_for_loads();
    check_action(window, "move-other", data);
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static gboolean exercise_initial_retry(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    g_assert_true(fm_pane_is_unavailable(left));
    g_assert_true(g_file_equal(fm_pane_saved_location(left), data));
    check_action(window, "paste", NULL);
    g_assert_true(g_file_make_directory_with_parents(data, NULL, NULL));
    g_action_group_activate_action(G_ACTION_GROUP(window), "refresh", NULL);
    wait_for_loads();
    g_assert_false(fm_pane_is_unavailable(left));
    g_assert_true(g_file_equal(fm_pane_location(left), data));
    check_action(window, "paste", data);
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static void initial_retry(void)
{
    left = right = second_tab = NULL;
    reply = DISPATCH_ONLY;
    g_autofree char *path = g_build_filename(g_get_home_dir(), "unavailable", NULL);
    g_autoptr(GFile) folder = g_file_new_for_path(path);
    g_idle_add(exercise_initial_retry, folder);
    char *args[] = { "filemote", "--split", path, "/", NULL };
    g_assert_cmpint(__real_main(4, args), ==, 0);
}

static void count_changes(GObject *object, GParamSpec *property, gpointer data)
{
    (void) object;
    (void) property;
    guint *changes = data;
    (*changes)++;
}

static gboolean exercise_paste(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    fm_pane_select_all(left);
    g_autoptr(GFile) source = g_file_get_child(data, "incoming");
    g_autoptr(GFile) target = g_file_get_child(fm_pane_location(left), "incoming");
    g_assert_true(g_file_set_contents(g_file_peek_path(source), "contents", -1, NULL));
    clipboard_uri = g_file_get_uri(source);
    GAction *paste = g_action_map_lookup_action(G_ACTION_MAP(window), "paste");
    guint changes = 0;
    gulong handler = g_signal_connect(paste, "notify::enabled", G_CALLBACK(count_changes), &changes);
    for (reply = NO_FILES; reply <= VALID_LIST; reply++) {
        g_test_message("Clipboard reply %d", reply);
        check_write_commands(window, TRUE);
        changes = 0;
        paste_actions = NULL;
        g_action_group_activate_action(G_ACTION_GROUP(window), "paste", NULL);
        g_assert_nonnull(paste_actions);
        g_assert_true(fm_actions_busy(paste_actions));
        gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
        while (fm_actions_busy(paste_actions)) {
            check_write_commands(window, FALSE);
            g_assert_cmpint(g_get_monotonic_time(), <, deadline);
            if (!g_main_context_iteration(NULL, FALSE))
                g_usleep(1000);
        }
        /* A successful read must hand off to the worker without re-enabling Paste. */
        g_assert_cmpuint(changes, ==, 2);
        g_assert_true(g_action_get_enabled(paste));
        /* A completed paste must start a reload only in the destination pane. */
        g_assert_null(fm_pane_requested_location(right));
        if (reply == VALID_LIST) {
            g_assert_nonnull(fm_pane_requested_location(left));
        } else {
            check_write_commands(window, TRUE);
            g_assert_null(fm_pane_requested_location(left));
            g_assert_false(g_file_query_exists(target, NULL));
        }
    }
    g_signal_handler_disconnect(paste, handler);
    paste_actions = NULL;
    g_assert_true(g_file_query_exists(target, NULL));
    wait_for_loads();
    g_clear_pointer(&clipboard_uri, g_free);
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static GtkWidget *find_widget(GtkWidget *widget, GType type)
{
    if (g_type_is_a(G_OBJECT_TYPE(widget), type))
        return widget;
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *view = find_widget(child, type);
        if (view)
            return view;
    }
    return NULL;
}

static void wait_for_layout(GtkWidget *view)
{
    GdkFrameClock *clock = gtk_widget_get_frame_clock(view);
    gint64 frame = gdk_frame_clock_get_frame_counter(clock);
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (gdk_frame_clock_get_frame_counter(clock) < frame + 2) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        gtk_widget_queue_draw(view);
        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(1000);
    }
}

static void wait_for_first_file(GListModel *model, const char *name, goffset size)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    for (;;) {
        g_autoptr(GFileInfo) info = g_list_model_get_item(model, 0);
        if (info && g_str_equal(g_file_info_get_name(info), name) && g_file_info_get_size(info) == size)
            return;
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(1000);
    }
}

static gboolean exercise_download(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    for (guint i = 0; i < 400; i++) {
        g_autofree char *name = g_strdup_printf("item-%03u", i);
        g_autoptr(GFile) file = g_file_get_child(data, name);
        g_assert_true(g_file_set_contents(g_file_peek_path(file), "", 0, NULL));
    }
    g_autoptr(GFile) download = g_file_get_child(data, "download.part");
    int fd = g_open(g_file_peek_path(download), O_CREAT | O_WRONLY, 0600);
    g_assert_cmpint(fd, >=, 0);
    fm_pane_go(left, data);
    wait_for_loads();
    GtkWidget *list = find_widget(fm_pane_widget(left), GTK_TYPE_COLUMN_VIEW);
    GtkSelectionModel *selection = gtk_column_view_get_model(GTK_COLUMN_VIEW(list));
    GListModel *model = G_LIST_MODEL(selection);
    gtk_selection_model_select_item(selection, 1, TRUE);
    gtk_selection_model_select_item(selection, 0, FALSE);
    g_autoptr(GFileInfo) stable = g_list_model_get_item(model, 1);
    goffset size = 0;

    for (guint i = 0; i < 4; i++) {
        if (i == 2)
            fm_pane_set_grid(left, TRUE);
        GtkWidget *view = i < 2 ? list : find_widget(fm_pane_widget(left), GTK_TYPE_GRID_VIEW);
        wait_for_layout(view);
        GtkAdjustment *scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(view));
        double range = gtk_adjustment_get_upper(scroll) - gtk_adjustment_get_page_size(scroll);
        g_assert_cmpfloat(range, >, 0);
        gtk_adjustment_set_value(scroll, range * (i % 2 ? 0.25 : 0.75));
        wait_for_layout(view);
        double position = gtk_adjustment_get_value(scroll);
        if (i % 2 == 0) {
            /* Keep scrolling through several monitor batches, then verify
             * that the first update after the pause has the latest size. */
            g_autoptr(GFileInfo) initial = g_list_model_get_item(model, 0);
            gint64 stop = g_get_monotonic_time() + 650 * G_TIME_SPAN_MILLISECOND;
            while (g_get_monotonic_time() < stop) {
                position += 2;
                gtk_adjustment_set_value(scroll, position);
                g_assert_cmpint(write(fd, "x", 1), ==, 1);
                size++;
                wait_for_layout(view);
                g_autoptr(GFileInfo) current = g_list_model_get_item(model, 0);
                g_assert_true(current == initial);
            }
        }
        g_assert_cmpint(write(fd, "x", 1), ==, 1);
        wait_for_first_file(model, "download.part", ++size);
        /* Scroll between the monitor update and the next layout. Replacing
         * the whole model here used to send GTK straight to the bottom. */
        position += i % 2 ? -80 : 80;
        gtk_adjustment_set_value(scroll, position);
        wait_for_layout(view);
        g_assert_cmpfloat_with_epsilon(gtk_adjustment_get_value(scroll), position, 1.0);
        g_autoptr(GFileInfo) selected = fm_pane_single_info(left);
        g_assert_true(selected == stable);
    }
    g_assert_cmpint(close(fd), ==, 0);
    g_autoptr(GFile) finished = g_file_get_child(data, "download.zip");
    g_assert_cmpint(g_rename(g_file_peek_path(download), g_file_peek_path(finished)), ==, 0);
    wait_for_first_file(model, "download.zip", size);
    g_assert_cmpuint(fm_pane_count(left), ==, 401);
    g_assert_true(gtk_selection_model_is_selected(selection, 1));
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static GListModel *pane_model(FmPane *pane)
{
    GtkWidget *list = find_widget(fm_pane_widget(pane), GTK_TYPE_COLUMN_VIEW);
    return G_LIST_MODEL(gtk_column_view_get_model(GTK_COLUMN_VIEW(list)));
}

static gboolean exercise_background_download(gpointer data)
{
    (void) data;
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    g_autoptr(GFile) file = g_file_get_child(fm_pane_location(left), "item");
    int fd = g_open(g_file_peek_path(file), O_WRONLY | O_APPEND, 0);
    g_assert_cmpint(fd, >=, 0);
    g_autoptr(GFileInfo) original = g_list_model_get_item(pane_model(left), 0);
    goffset size = g_file_info_get_size(original);

    /* Both tabs watch the same file. Use the visible tab's updates to wait
     * for real monitor events without relying on a fixed sleep. */
    navigate(window, "new-tab");
    g_assert_false(gtk_widget_get_mapped(fm_pane_widget(left)));
    g_assert_true(g_file_equal(fm_pane_location(left), fm_pane_location(second_tab)));
    g_autoptr(GFile) added = g_file_get_child(fm_pane_location(right), "added");
    g_assert_true(g_file_set_contents(g_file_peek_path(added), "new", -1, NULL));
    for (guint i = 0; i < 3; i++) {
        g_assert_cmpint(write(fd, "x", 1), ==, 1);
        wait_for_first_file(pane_model(second_tab), "item", ++size);
        g_autoptr(GFileInfo) hidden = g_list_model_get_item(pane_model(left), 0);
        g_assert_true(hidden == original);
        g_assert_cmpuint(fm_pane_count(right), ==, 0);
    }

    navigate(window, "previous-tab");
    wait_for_first_file(pane_model(left), "item", size);
    wait_for_first_file(pane_model(right), "added", 3);
    /* Both visible panes remain live, even when only one has focus. */
    g_autoptr(GFile) renamed = g_file_get_child(fm_pane_location(right), "renamed");
    g_assert_cmpint(g_rename(g_file_peek_path(added), g_file_peek_path(renamed)), ==, 0);
    wait_for_first_file(pane_model(right), "renamed", 3);
    g_assert_cmpint(close(fd), ==, 0);
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static GtkTextView *find_preview(GtkWidget *widget)
{
    return GTK_TEXT_VIEW(find_widget(widget, GTK_TYPE_TEXT_VIEW));
}

/* Complete one request out of order without racing a timer or a worker. */
static GTask *delayed;
void __real_g_task_run_in_thread(GTask *task, GTaskThreadFunc worker);

void __wrap_g_task_run_in_thread(GTask *task, GTaskThreadFunc worker)
{
    if (worker == fm_preview_thread) {
        g_autofree char *name = g_file_get_basename(g_task_get_source_object(task));
        if (g_strcmp0(name, "delayed.txt") == 0) {
            g_assert_null(delayed);
            delayed = g_object_ref(task);
            return;
        }
    }
    __real_g_task_run_in_thread(task, worker);
}

/* Exercise playback cleanup with a stream that needs no codecs or sound device. */
typedef GtkMediaStream TestStream;
typedef GtkMediaStreamClass TestStreamClass;
G_DEFINE_TYPE(TestStream, test_stream, GTK_TYPE_MEDIA_STREAM)
static gboolean play(GtkMediaStream *stream) { (void) stream; return TRUE; }
static void pause_stream(GtkMediaStream *stream) { (void) stream; }
static void test_stream_init(TestStream *stream) { (void) stream; }
static void test_stream_class_init(TestStreamClass *klass)
{
    klass->play = play;
    klass->pause = pause_stream;
}

static void wait_for_preview(GtkTextView *view, const char *expected)
{
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(view);
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    for (;;) {
        g_autofree char *text = NULL;
        g_object_get(buffer, "text", &text, NULL);
        if (gtk_widget_get_mapped(GTK_WIDGET(view)) && g_strcmp0(text, expected) == 0)
            return;
        if (g_get_monotonic_time() >= deadline)
            g_error("Expected visible preview '%s', found '%s'", expected, text);
        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(1000);
    }
}

static void finish_delayed_preview(void)
{
    g_task_set_check_cancellable(delayed, FALSE);
    FmPreview *result = g_new0(FmPreview, 1);
    result->text = g_strdup("obsolete");
    g_task_return_pointer(delayed, result, (GDestroyNotify) fm_preview_free);
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (!g_task_get_completed(delayed)) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(NULL, FALSE);
    }
    g_clear_object(&delayed);
}

static gboolean close_during_preview(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    g_autoptr(GFile) slow = g_file_get_child(data, "delayed.txt");
    g_assert_true(g_file_set_contents(g_file_peek_path(slow), "obsolete", -1, NULL));
    fm_pane_go(left, data);
    wait_for_loads();
    fm_pane_select_all(left);
    g_assert_nonnull(delayed);
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static gboolean exercise_preview_cancel(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    g_autoptr(GFile) slow = g_file_get_child(data, "delayed.txt");
    g_autoptr(GFile) fast = g_file_get_child(data, "latest.txt");
    g_assert_true(g_file_set_contents(g_file_peek_path(slow), "obsolete", -1, NULL));
    g_assert_true(g_file_set_contents(g_file_peek_path(fast), "latest", -1, NULL));
    fm_pane_go(left, data);
    wait_for_loads();
    GtkColumnView *list = GTK_COLUMN_VIEW(find_widget(fm_pane_widget(left), GTK_TYPE_COLUMN_VIEW));
    GtkSelectionModel *selection = gtk_column_view_get_model(list);
    gtk_selection_model_select_item(selection, 0, TRUE);
    g_assert_nonnull(delayed);
    gtk_selection_model_select_item(selection, 1, TRUE);
    g_assert_true(g_cancellable_is_cancelled(g_task_get_cancellable(delayed)));
    GtkTextView *view = find_preview(GTK_WIDGET(window));
    wait_for_preview(view, "latest");
    /* Even a successful reply from a worker that missed cancellation is stale. */
    finish_delayed_preview();
    wait_for_preview(view, "latest");

    GtkVideo *video = GTK_VIDEO(find_widget(GTK_WIDGET(window), GTK_TYPE_VIDEO));
    g_autoptr(GtkMediaStream) stream = g_object_new(test_stream_get_type(), NULL);
    gtk_media_stream_stream_prepared(stream, FALSE, TRUE, FALSE, 0);
    gtk_video_set_media_stream(video, stream);
    gtk_widget_set_visible(GTK_WIDGET(video), TRUE);
    gtk_media_stream_play(stream);
    g_assert_true(gtk_media_stream_get_playing(stream));
    fm_pane_select_all(left);
    g_assert_false(gtk_media_stream_get_playing(stream));
    g_assert_false(gtk_widget_get_visible(GTK_WIDGET(video)));
    /* The synthetic stream has no backing file for gtk_video_set_file() to clear. */
    gtk_video_set_media_stream(video, NULL);
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static gboolean exercise_inspector(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    /* Only the link is in a watched folder. Replacing its target leaves the
     * selected entry intact and cannot trigger an incidental monitor reload. */
    g_autofree char *target = g_build_filename(g_get_home_dir(), "target.txt", NULL);
    g_autoptr(GFile) link = g_file_get_child(data, "link.txt");
    g_assert_true(g_file_set_contents(target, "text A", -1, NULL));
    g_assert_cmpint(symlink(target, g_file_peek_path(link)), ==, 0);
    struct stat original;
    g_assert_cmpint(g_stat(target, &original), ==, 0);
    const struct timespec times[] = { original.st_atim, original.st_mtim };
    fm_pane_go(left, data);
    wait_for_loads();
    fm_pane_select_all(left);
    GtkTextView *view = find_preview(GTK_WIDGET(window));
    g_assert_nonnull(view);
    wait_for_preview(view, "text A");

    g_assert_true(g_file_set_contents(target, "text B", -1, NULL));
    g_assert_cmpint(utimensat(AT_FDCWD, target, times, 0), ==, 0);
    g_action_group_activate_action(G_ACTION_GROUP(window), "refresh", NULL);
    wait_for_loads();
    g_assert_cmpuint(fm_pane_selection_count(left), ==, 1);
    wait_for_preview(view, "text B");

    g_assert_true(g_file_set_contents(target, "text C", -1, NULL));
    g_assert_cmpint(utimensat(AT_FDCWD, target, times, 0), ==, 0);
    fm_pane_refresh(left);
    wait_for_loads();
    g_assert_cmpuint(fm_pane_selection_count(left), ==, 1);
    wait_for_preview(view, "text C");

    /* An unchanged background listing should reuse the preview. Explicit
     * refresh must fetch it again even with identical target metadata. */
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(view);
    guint changes = 0;
    gulong handler = g_signal_connect(buffer, "notify::text", G_CALLBACK(count_changes), &changes);
    fm_pane_refresh(left);
    wait_for_loads();
    wait_for_preview(view, "text C");
    g_assert_cmpuint(changes, ==, 0);
    g_action_group_activate_action(G_ACTION_GROUP(window), "refresh", NULL);
    wait_for_loads();
    wait_for_preview(view, "text C");
    g_assert_cmpuint(changes, >, 0);
    g_signal_handler_disconnect(buffer, handler);
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static gboolean exercise_settings(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();

    /* A second window saves after this one has loaded its defaults. */
    g_autofree char *dir = g_build_filename(g_get_user_config_dir(), "filemote", NULL);
    g_autofree char *path = g_build_filename(dir, "settings.ini", NULL);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_autoptr(GKeyFile) other = g_key_file_new();
    g_autofree char *uri = g_file_get_uri(data);
    const char *bookmarks[] = { uri };
    g_key_file_set_string_list(other, "View", "Bookmarks", bookmarks, 1);
    g_key_file_set_boolean(other, "View", "Inspector", FALSE);
    g_assert_true(g_key_file_save_to_file(other, path, NULL));

    g_action_group_activate_action(G_ACTION_GROUP(window), "hidden", NULL);
    gtk_window_close(window);
    g_autoptr(GKeyFile) saved = g_key_file_new();
    g_assert_true(g_key_file_load_from_file(saved, path, G_KEY_FILE_NONE, NULL));
    g_auto(GStrv) merged = g_key_file_get_string_list(saved, "View", "Bookmarks", NULL, NULL);
    g_assert_nonnull(merged);
    g_assert_cmpstr(merged[0], ==, uri);
    g_assert_true(g_key_file_get_boolean(saved, "View", "Hidden", NULL));
    g_assert_false(g_key_file_get_boolean(saved, "View", "Inspector", NULL));
    g_assert_true(g_key_file_has_key(saved, "Session", "Tabs", NULL));
    return G_SOURCE_REMOVE;
}

static GtkWidget *find_label(GtkWidget *widget, const char *text)
{
    if (GTK_IS_LABEL(widget) && g_strcmp0(gtk_label_get_text(GTK_LABEL(widget)), text) == 0)
        return widget;
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *match = find_label(child, text);
        if (match)
            return match;
    }
    return NULL;
}

static GtkWidget *find_by_class(GtkWidget *widget, const char *name, const char *tooltip)
{
    if (gtk_widget_has_css_class(widget, name) && (!tooltip || !g_strcmp0(gtk_widget_get_tooltip_text(widget), tooltip)))
        return widget;
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child)) {
        GtkWidget *match = find_by_class(child, name, tooltip);
        if (match)
            return match;
    }
    return NULL;
}

static gboolean exercise_preview_resize(gpointer data)
{
    (void) data;
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    fm_pane_select_all(left);
    GtkTextView *view = find_preview(GTK_WIDGET(window));
    wait_for_preview(view, "contents");
    GtkWidget *handle = find_by_class(GTK_WIDGET(window), "preview-resize-handle", NULL);
    g_assert_nonnull(handle);
    g_auto(FmSettings) before = { 0 }, saved = { 0 };
    fm_settings_load(&before);
    g_autoptr(GListModel) controllers = gtk_widget_observe_controllers(handle);
    gboolean handled = FALSE;
    for (guint i = 0; i < g_list_model_get_n_items(controllers) && !handled; i++) {
        g_autoptr(GtkEventController) controller = g_list_model_get_item(controllers, i);
        if (GTK_IS_EVENT_CONTROLLER_KEY(controller))
            g_signal_emit_by_name(controller, "key-pressed", GDK_KEY_Down, 0, 0, &handled);
    }
    g_assert_true(handled);
    fm_settings_load(&saved);
    g_assert_cmpint(saved.prefs.preview_height, >, before.prefs.preview_height);
    navigate(window, "inspector");
    g_assert_false(gtk_widget_get_mapped(GTK_WIDGET(view)));
    navigate(window, "inspector");
    wait_for_preview(view, "contents");
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static gboolean exercise_bookmarks(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    g_autoptr(GFile) source = g_object_ref(fm_pane_location(left));
    g_autofree char *path = g_file_get_parse_name(source);
    g_autofree char *uri = g_file_get_uri(source);
    navigate(window, "bookmark");
    GtkWidget *row = find_by_class(GTK_WIDGET(window), "place-row", path);
    g_assert_nonnull(row);
    g_assert_true(gtk_widget_has_css_class(row, "current-place"));

    fm_pane_go(left, data);
    wait_for_loads();
    navigate(window, "other-pane");
    row = find_by_class(GTK_WIDGET(window), "place-row", path);
    g_assert_nonnull(row);
    g_assert_false(gtk_widget_has_css_class(row, "current-place"));
    g_signal_emit_by_name(row, "clicked");
    wait_for_loads();
    g_assert_true(g_file_equal(fm_pane_location(left), data));
    g_assert_true(g_file_equal(fm_pane_location(right), source));
    g_assert_true(gtk_widget_has_css_class(find_by_class(GTK_WIDGET(window), "place-row", path), "current-place"));

    g_action_group_activate_action(G_ACTION_GROUP(window), "remove-bookmark", g_variant_new_string(uri));
    g_assert_null(find_by_class(GTK_WIDGET(window), "place-row", path));
    g_action_group_activate_action(G_ACTION_GROUP(window), "add-bookmark", g_variant_new_string(uri));
    g_assert_nonnull(find_by_class(GTK_WIDGET(window), "place-row", path));
    navigate(window, "bookmark");
    g_assert_null(find_by_class(GTK_WIDGET(window), "place-row", path));
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

/* Only the root is needed to simulate a disconnected filesystem. */
typedef GObject TestMount;
typedef GObjectClass TestMountClass;

static GFile *test_mount_root(GMount *mount)
{
    return g_object_ref(g_object_get_data(G_OBJECT(mount), "root"));
}

static void test_mount_iface_init(GMountIface *iface) { iface->get_root = test_mount_root; }
G_DEFINE_TYPE_WITH_CODE(TestMount, test_mount, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(G_TYPE_MOUNT, test_mount_iface_init))
static void test_mount_init(TestMount *mount) { (void) mount; }
static void test_mount_class_init(TestMountClass *klass) { (void) klass; }

/* Delay the mount completion until the test has switched panes or closed the window. */
typedef GObject TestVolume;
typedef GObjectClass TestVolumeClass;
static GVolume *test_volume;
static GTask *pending_mount;

GList *__real_g_volume_monitor_get_volumes(GVolumeMonitor *monitor);
GList *__wrap_g_volume_monitor_get_volumes(GVolumeMonitor *monitor)
{
    if (test_volume)
        return g_list_prepend(NULL, g_object_ref(test_volume));
    return __real_g_volume_monitor_get_volumes(monitor);
}

static char *volume_name(GVolume *volume) { (void) volume; return g_strdup("Test Volume"); }
static GDrive *volume_drive(GVolume *volume) { (void) volume; return NULL; }
static gboolean volume_can_mount(GVolume *volume) { (void) volume; return TRUE; }
static GIcon *volume_icon(GVolume *volume) { (void) volume; return g_themed_icon_new("drive-harddisk-symbolic"); }

static char *volume_id(GVolume *volume, const char *kind)
{
    (void) volume;
    g_assert_cmpstr(kind, ==, G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE);
    return g_strdup("/dev/filemote-test");
}

static GMount *volume_mount(GVolume *volume)
{
    GMount *mount = g_object_get_data(G_OBJECT(volume), "mount");
    return mount ? g_object_ref(mount) : NULL;
}

static void start_mount(GVolume *volume, GMountMountFlags flags, GMountOperation *operation,
                        GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
    (void) flags;
    (void) operation;
    g_assert_null(pending_mount);
    pending_mount = g_task_new(volume, cancel, callback, data);
}

static gboolean finish_mount(GVolume *volume, GAsyncResult *result, GError **error)
{
    g_assert_true(g_task_is_valid(result, volume));
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void test_volume_iface_init(GVolumeIface *iface)
{
    iface->get_name = volume_name;
    iface->get_drive = volume_drive;
    iface->get_symbolic_icon = volume_icon;
    iface->get_identifier = volume_id;
    iface->get_mount = volume_mount;
    iface->can_mount = volume_can_mount;
    iface->mount_fn = start_mount;
    iface->mount_finish = finish_mount;
}

G_DEFINE_TYPE_WITH_CODE(TestVolume, test_volume, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(G_TYPE_VOLUME, test_volume_iface_init))
static void test_volume_init(TestVolume *volume) { (void) volume; }
static void test_volume_class_init(TestVolumeClass *klass) { (void) klass; }

static void click_volume(GtkWindow *window)
{
    GtkWidget *row = find_by_class(GTK_WIDGET(window), "place-row", "Mount and open");
    g_assert_nonnull(row);
    g_assert_true(g_object_get_data(G_OBJECT(row), "filemote-volume") == test_volume);
    g_assert_true(gtk_widget_is_sensitive(row));
    g_signal_emit_by_name(row, "clicked");
    g_assert_nonnull(pending_mount);
    g_assert_false(gtk_widget_is_sensitive(row));
}

static void await_mount(void)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (!g_task_get_completed(pending_mount)) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(NULL, FALSE);
    }
    g_clear_object(&pending_mount);
}

static gboolean exercise_mount_retry(gpointer data)
{
    (void) data;
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    g_autoptr(GFile) original = g_object_ref(fm_pane_location(left));
    click_volume(window);
    g_task_return_new_error(pending_mount, G_IO_ERROR, G_IO_ERROR_BUSY, "Test device is busy");
    await_mount();
    g_assert_nonnull(find_label(GTK_WIDGET(window), "Test device is busy"));

    click_volume(window);
    g_task_return_new_error(pending_mount, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled mount");
    await_mount();
    g_assert_null(find_label(GTK_WIDGET(window), "Cancelled mount"));
    g_assert_true(g_file_equal(fm_pane_location(left), original));
    GtkWidget *row = find_by_class(GTK_WIDGET(window), "place-row", "Mount and open");
    g_assert_nonnull(row);
    g_assert_true(gtk_widget_is_sensitive(row));
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static void complete_mount(GFile *root)
{
    GMount *mount = g_object_new(test_mount_get_type(), NULL);
    g_object_set_data_full(G_OBJECT(mount), "root", g_object_ref(root), g_object_unref);
    g_object_set_data_full(G_OBJECT(test_volume), "mount", mount, g_object_unref);
    g_task_set_check_cancellable(pending_mount, FALSE);
    g_task_return_boolean(pending_mount, TRUE);
}

static gboolean exercise_mount_switch(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    g_autoptr(GFile) previous = g_object_ref(fm_pane_location(right));
    click_volume(window);
    navigate(window, "other-pane");
    complete_mount(data);
    await_mount();
    wait_for_loads();
    g_assert_true(g_file_equal(fm_pane_location(left), data));
    g_assert_true(g_file_equal(fm_pane_location(right), previous));
    check_action(window, "paste", previous);
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static gboolean exercise_mount_close(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    click_volume(window);
    gtk_window_close(window);
    g_assert_true(g_cancellable_is_cancelled(g_task_get_cancellable(pending_mount)));
    complete_mount(data);
    await_mount();
    return G_SOURCE_REMOVE;
}

static gboolean exercise_mount_removed(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    g_autoptr(GFile) previous = g_object_ref(fm_pane_location(right));
    fm_pane_go(left, data);
    wait_for_loads();
    navigate(window, "other-pane");

    g_autoptr(GVolumeMonitor) monitor = g_volume_monitor_get();
    g_autoptr(GMount) mount = g_object_new(test_mount_get_type(), NULL);
    g_object_set_data(G_OBJECT(mount), "root", data);
    g_signal_emit_by_name(monitor, "mount-removed", mount);
    wait_for_loads();
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    g_assert_true(g_file_equal(fm_pane_location(left), home));
    g_assert_true(g_file_equal(fm_pane_location(right), previous));
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static gboolean exercise_partial_preview(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    g_autoptr(GFile) folder = g_file_get_child(data, "large");
    g_assert_true(g_file_make_directory(folder, NULL, NULL));
    g_autoptr(GFile) item = g_file_get_child(fm_pane_location(left), "item");
    for (guint i = 0; i <= FM_PREVIEW_LIMIT; i++) {
        g_autofree char *path = g_strdup_printf("%s/file%u", g_file_peek_path(folder), i);
        g_assert_cmpint(link(g_file_peek_path(item), path), ==, 0);
    }
    fm_pane_go(left, data);
    wait_for_loads();
    fm_pane_select_all(left);
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    GtkWidget *note;
    while (!(note = find_label(GTK_WIDGET(window), "Partial preview")) || !gtk_widget_get_mapped(note)) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(1000);
    }
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static gboolean exercise_extraction(gpointer data)
{
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    GActionGroup *actions = G_ACTION_GROUP(window);
    wait_for_loads();
    fm_pane_select_all(left);
    g_autoptr(GPtrArray) files = fm_pane_selection(left);
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(fm_archive_compress(files, data, "large.zip", FM_ARCHIVE_ZIP, NULL, NULL, NULL, &error),
                    ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    fm_pane_go(left, data);
    wait_for_loads();
    g_autoptr(GFile) output = g_file_get_child(data, "large");
    for (guint accept = 0; accept < 2; accept++) {
        fm_pane_select_all(left);
        g_assert_true(g_action_group_get_action_enabled(actions, "extract-here"));
        g_action_group_activate_action(actions, "extract-here", NULL);
        gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
        gboolean replied = FALSE;
        while (!g_action_group_get_action_enabled(actions, "new-file")) {
            g_assert_cmpint(g_get_monotonic_time(), <, deadline);
            if (!g_main_context_iteration(NULL, FALSE))
                g_usleep(1000);
            if (replied)
                continue;
            GListModel *windows = gtk_window_get_toplevels();
            for (guint i = 0; i < g_list_model_get_n_items(windows); i++) {
                g_autoptr(GtkWindow) dialog = g_list_model_get_item(windows, i);
                if (gtk_window_get_transient_for(dialog) != window)
                    continue;
                GtkWidget *label = find_label(GTK_WIDGET(dialog), accept ? "Continue" : "Cancel");
                g_assert_nonnull(label);
                GtkWidget *button = gtk_widget_get_ancestor(label, GTK_TYPE_BUTTON);
                g_assert_true(GTK_IS_BUTTON(button));
                if (!accept)
                    g_assert_true(gtk_window_get_default_widget(dialog) == button);
                g_assert_false(g_file_query_exists(output, NULL));
                g_signal_emit_by_name(button, "clicked");
                replied = TRUE;
                break;
            }
        }
        g_assert_true(replied);
        wait_for_loads();
        g_assert_cmpint(g_file_query_exists(output, NULL), ==, accept);
    }
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static void check_location_text(GtkWidget *widget)
{
    const char *tooltip = gtk_widget_get_tooltip_text(widget);
    if (tooltip)
        g_assert_null(strstr(tooltip, "dummySecret"));
    if (GTK_IS_LABEL(widget))
        g_assert_null(strstr(gtk_label_get_text(GTK_LABEL(widget)), "dummySecret"));
    if (GTK_IS_EDITABLE(widget))
        g_assert_null(strstr(gtk_editable_get_text(GTK_EDITABLE(widget)), "dummySecret"));
    for (GtkWidget *child = gtk_widget_get_first_child(widget); child; child = gtk_widget_get_next_sibling(child))
        check_location_text(child);
}

static gboolean exercise_remote(gpointer data)
{
    (void) data;
    GtkApplication *app = GTK_APPLICATION(g_application_get_default());
    GtkWindow *window = gtk_application_get_windows(app)->data;
    wait_for_loads();
    fm_pane_edit_location(left);
    g_assert_nonnull(strstr(gtk_window_get_title(window), "alice@host"));
    g_assert_null(strstr(gtk_window_get_title(window), "dummySecret"));
    check_location_text(GTK_WIDGET(window));
    gtk_window_close(window);
    return G_SOURCE_REMOVE;
}

static void remote_labels(void)
{
    left = right = second_tab = NULL;
    g_idle_add(exercise_remote, NULL);
    char *args[] = { "filemote", "--split", "test-uri://alice:dummySecret@host/share", "/", NULL };
    g_assert_cmpint(__real_main(4, args), ==, 0);
}

static void run_split(GSourceFunc exercise)
{
    left = right = second_tab = NULL;
    reply = DISPATCH_ONLY;
    g_autofree char *source = g_build_filename(g_get_home_dir(), "source", NULL);
    g_autofree char *previous = g_build_filename(g_get_home_dir(), "previous", NULL);
    g_autofree char *next = g_build_filename(g_get_home_dir(), "next", NULL);
    g_autofree char *item = g_build_filename(source, "item", NULL);
    g_assert_cmpint(g_mkdir_with_parents(source, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(previous, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(next, 0700), ==, 0);
    g_assert_true(g_file_set_contents(item, "contents", -1, NULL));
    g_autoptr(GFile) folder = g_file_new_for_path(next);
    g_idle_add(exercise, folder);
    char *args[] = { "filemote", "--split", source, previous, NULL };
    g_assert_cmpint(__real_main(4, args), ==, 0);
}

static void run_mount(GSourceFunc exercise)
{
    test_volume = g_object_new(test_volume_get_type(), NULL);
    run_split(exercise);
    g_assert_null(pending_mount);
    g_clear_object(&test_volume);
}

static void mount_retry(void) { run_mount(exercise_mount_retry); }
static void mount_switch(void) { run_mount(exercise_mount_switch); }
static void mount_close(void) { run_mount(exercise_mount_close); }

static void preview_close(void)
{
    run_split(close_during_preview);
    g_assert_true(g_cancellable_is_cancelled(g_task_get_cancellable(delayed)));
    /* Deliver the result after the window and its application state are gone. */
    finish_delayed_preview();
}

static void bookmarks(void) { run_split(exercise_bookmarks); }
static void mount_removed(void) { run_split(exercise_mount_removed); }
static void split_navigation(void) { run_split(exercise_navigation); }
static void history(void) { run_split(exercise_history); }
static void selection(void) { run_split(exercise_selection); }
static void download(void) { run_split(exercise_download); }
static void background_download(void) { run_split(exercise_background_download); }
static void filter_filenames(void) { run_split(exercise_filter); }
static void failed_refresh(void) { run_split(exercise_failed_refresh); }
static void failed_destination(void) { run_split(exercise_failed_destination); }
static void clipboard_paste(void) { run_split(exercise_paste); }
static void preview_resize(void) { run_split(exercise_preview_resize); }
static void inspector_refresh(void) { run_split(exercise_inspector); }
static void preview_cancel(void) { run_split(exercise_preview_cancel); }
static void partial_preview(void) { run_split(exercise_partial_preview); }
static void extraction_prompt(void) { run_split(exercise_extraction); }
static void window_settings(void) { run_split(exercise_settings); }

int __wrap_main(int argc, char **argv)
{
    /* GTK 4.12 loads SVG icons through GdkPixbuf. Keep the system MIME database
     * available before GLib isolates each test's data and configuration. */
    g_content_type_get_mime_dirs();
    g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
    g_test_add_func("/navigation/split-destinations", split_navigation);
    g_test_add_func("/navigation/history", history);
    g_test_add_func("/navigation/selection", selection);
    g_test_add_func("/navigation/download", download);
    g_test_add_func("/navigation/background-download", background_download);
    g_test_add_func("/navigation/filter-filenames", filter_filenames);
    g_test_add_func("/navigation/failed-refresh", failed_refresh);
    g_test_add_func("/navigation/failed-destination", failed_destination);
    g_test_add_func("/navigation/initial-retry", initial_retry);
    g_test_add_func("/clipboard/paste-commands", clipboard_paste);
    g_test_add_func("/places/bookmarks", bookmarks);
    g_test_add_func("/places/mount-retry", mount_retry);
    g_test_add_func("/places/mount-switch", mount_switch);
    g_test_add_func("/places/mount-close", mount_close);
    g_test_add_func("/places/mount-removed", mount_removed);
    g_test_add_func("/inspector/close", preview_close);
    g_test_add_func("/inspector/resize", preview_resize);
    g_test_add_func("/inspector/refresh", inspector_refresh);
    g_test_add_func("/inspector/cancel", preview_cancel);
    g_test_add_func("/inspector/partial-preview", partial_preview);
    g_test_add_func("/archive/extraction-prompt", extraction_prompt);
    g_test_add_func("/settings/stale-window", window_settings);
    g_test_add_func("/settings/remote-labels", remote_labels);
    return g_test_run();
}
