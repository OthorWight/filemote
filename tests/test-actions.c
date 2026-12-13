#include "actions.h"

#include <glib/gstdio.h>
#include <string.h>

/* The provider is real, but its owner is private to this test process. */
static GdkContentProvider *content;
static gboolean cancel_after_first;

gboolean __wrap_gdk_clipboard_set_content(GdkClipboard *clipboard, GdkContentProvider *provider)
{
    (void) clipboard;
    g_set_object(&content, provider);
    return TRUE;
}

GdkContentProvider *__wrap_gdk_clipboard_get_content(GdkClipboard *clipboard)
{
    (void) clipboard;
    return content;
}

FmTransferOutcome __real_fm_transfer_file(GFile *, GFile *, FmTransferMode, GCancellable *,
                                           FmTransferProgress, gpointer, GError **);

FmTransferOutcome __wrap_fm_transfer_file(GFile *file, GFile *folder, FmTransferMode mode,
    GCancellable *cancel, FmTransferProgress progress, gpointer data, GError **error)
{
    FmTransferOutcome result = __real_fm_transfer_file(file, folder, mode, cancel, progress, data, error);
    if (cancel_after_first && result == FM_TRANSFER_DONE)
        g_cancellable_cancel(cancel);
    return result;
}

typedef struct {
    GtkWindow *window;
    FmActions *actions;
    GFile *folder, *destination;
    GPtrArray *files;
    char *message;
    guint changes, refreshes;
} Fixture;

static void report(const char *message, gpointer data)
{
    Fixture *f = data;
    g_free(f->message);
    f->message = g_strdup(message);
}

static void refresh(const FmOperation *operation, gpointer data)
{
    g_assert_nonnull(operation);
    ((Fixture *) data)->refreshes++;
}
static void busy_changed(gpointer data) { ((Fixture *) data)->changes++; }

static void setup(Fixture *f, gconstpointer data)
{
    (void) data;
    f->window = GTK_WINDOW(gtk_window_new());
    f->actions = fm_actions_new(f->window, report, refresh, busy_changed, f);
    f->folder = g_file_new_for_path(g_get_user_cache_dir());
    f->destination = g_file_get_child(f->folder, "destination");
    g_assert_true(g_file_make_directory_with_parents(f->destination, NULL, NULL));
    f->files = g_ptr_array_new_with_free_func(g_object_unref);
    const char *names[] = { "first", "second" };
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        g_autoptr(GFile) file = g_file_get_child(f->folder, names[i]);
        g_assert_true(g_file_set_contents(g_file_peek_path(file), "original", -1, NULL));
        g_autoptr(GFileInfo) entry = g_file_query_info(file, FM_ITEM_ATTRIBUTES,
                                                       G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
        g_assert_nonnull(entry);
        g_ptr_array_add(f->files, fm_selected_file(f->folder, entry));
    }
}

static void teardown(Fixture *f, gconstpointer data)
{
    (void) data;
    g_clear_object(&content);
    fm_actions_free(f->actions);
    gtk_window_destroy(f->window);
    g_object_unref(f->folder);
    g_object_unref(f->destination);
    g_ptr_array_unref(f->files);
    g_free(f->message);
}

static void finish(Fixture *f)
{
    g_assert_true(fm_actions_busy(f->actions));
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (fm_actions_busy(f->actions)) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(1000);
    }
    g_assert_cmpuint(f->changes, ==, 2);
    g_assert_cmpuint(f->refreshes, ==, 1);
    f->changes = f->refreshes = 0;
}

static void check_contents(GFile *file, const char *expected)
{
    g_autofree char *text = NULL;
    g_assert_true(g_file_get_contents(g_file_peek_path(file), &text, NULL, NULL));
    g_assert_cmpstr(text, ==, expected);
}

static void partial_cut(Fixture *f, gconstpointer data)
{
    gboolean cancel = GPOINTER_TO_INT(data);
    g_autoptr(GFile) first = g_file_get_child(f->destination, "first");
    g_autoptr(GFile) second = g_file_get_child(f->destination, "second");
    if (!cancel)
        g_assert_true(g_file_set_contents(g_file_peek_path(second), "conflict", -1, NULL));
    fm_actions_clip(f->actions, f->files, TRUE);
    cancel_after_first = cancel;
    fm_actions_paste(f->actions, f->destination);
    finish(f);
    cancel_after_first = FALSE;
    g_assert_nonnull(strstr(f->message, cancel ? "1 cancelled" : "1 failed"));
    g_assert_false(g_file_query_exists(f->files->pdata[0], NULL));
    check_contents(first, "original");
    check_contents(f->files->pdata[1], "original");
    if (!cancel) {
        check_contents(second, "conflict");
        g_assert_true(g_file_delete(second, NULL, NULL));
    }
    g_assert_nonnull(content);
    GPtrArray *pending = g_object_get_data(G_OBJECT(content), "filemote-cut-files");
    g_assert_nonnull(pending);
    g_assert_cmpuint(pending->len, ==, 1);
    g_assert_true(pending->pdata[0] == f->files->pdata[1]);
    fm_actions_paste(f->actions, f->destination);
    finish(f);
    g_assert_null(content);
    g_assert_false(g_file_query_exists(f->files->pdata[1], NULL));
    check_contents(second, "original");
}

static void clipboard_changed(Fixture *f, gconstpointer data)
{
    (void) data;
    fm_actions_clip(f->actions, f->files, TRUE);
    fm_actions_paste(f->actions, f->destination);
    /* Change ownership before the completion callback can clear the Cut. */
    g_autoptr(GdkContentProvider) other = gdk_content_provider_new_typed(G_TYPE_STRING, "other owner");
    g_set_object(&content, other);
    finish(f);
    g_assert_true(content == other);
    g_autoptr(GFile) moved = g_file_get_child(f->destination, "first");
    check_contents(moved, "original");
}

static void replaced_cut(Fixture *f, gconstpointer data)
{
    (void) data;
    g_ptr_array_set_size(f->files, 1);
    GFile *file = f->files->pdata[0];
    fm_actions_clip(f->actions, f->files, TRUE);
    g_autoptr(GdkContentProvider) original = g_object_ref(content);
    g_assert_true(g_file_set_contents(g_file_peek_path(file), "replacement", -1, NULL));
    fm_actions_paste(f->actions, f->destination);
    finish(f);
    g_assert_true(content == original);
    g_assert_nonnull(strstr(f->message, "1 failed"));
    check_contents(file, "replacement");
    g_autoptr(GFile) target = g_file_get_child(f->destination, "first");
    g_assert_false(g_file_query_exists(target, NULL));
}

static void pending_prompt(Fixture *f, gconstpointer data)
{
    gboolean rename = GPOINTER_TO_INT(data);
    g_ptr_array_set_size(f->files, 1);
    GFile *file = f->files->pdata[0];
    if (rename)
        fm_actions_name(f->actions, FM_RENAME, f->folder, file);
    else
        fm_actions_delete(f->actions, f->files, TRUE);
    g_autoptr(GList) windows = gtk_window_list_toplevels();
    GtkWindow *prompt = NULL;
    for (GList *item = windows; item; item = item->next) {
        if (gtk_window_get_transient_for(item->data) == f->window)
            prompt = item->data;
    }
    g_assert_nonnull(prompt);
    GtkWidget *box = gtk_window_get_child(prompt);
    GtkWidget *buttons = gtk_widget_get_last_child(box);
    GtkWidget *confirm = gtk_widget_get_last_child(buttons);
    if (rename) {
        GtkWidget *entry = gtk_widget_get_last_child(gtk_widget_get_first_child(box));
        gtk_editable_set_text(GTK_EDITABLE(entry), "../outside");
        g_assert_false(gtk_widget_get_sensitive(confirm));
        gtk_editable_set_text(GTK_EDITABLE(entry), "renamed");
        g_assert_true(gtk_widget_get_sensitive(confirm));
    } else {
        g_assert_true(gtk_window_get_default_widget(prompt) == gtk_widget_get_first_child(buttons));
    }
    g_assert_true(g_file_set_contents(g_file_peek_path(file), "replacement", -1, NULL));
    g_signal_emit_by_name(confirm, "clicked");
    finish(f);
    g_assert_nonnull(strstr(f->message, "1 failed"));
    check_contents(file, "replacement");
    g_autoptr(GFile) target = g_file_get_child(f->folder, "renamed");
    g_assert_false(g_file_query_exists(target, NULL));
}

int main(int argc, char **argv)
{
    /* GTK 4.12 loads SVG icons through GdkPixbuf. Keep the system MIME database
     * available before GLib isolates each test's data and configuration. */
    g_content_type_get_mime_dirs();
    g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
    gtk_init();
    g_test_add("/clipboard/partial-cut", Fixture, NULL, setup, partial_cut, teardown);
    g_test_add("/clipboard/cancel-cut", Fixture, GINT_TO_POINTER(TRUE), setup, partial_cut, teardown);
    g_test_add("/clipboard/changed", Fixture, NULL, setup, clipboard_changed, teardown);
    g_test_add("/clipboard/replaced", Fixture, NULL, setup, replaced_cut, teardown);
    g_test_add("/prompt/delete", Fixture, NULL, setup, pending_prompt, teardown);
    g_test_add("/prompt/rename", Fixture, GINT_TO_POINTER(TRUE), setup, pending_prompt, teardown);
    return g_test_run();
}
