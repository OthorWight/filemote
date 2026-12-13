#include "actions.h"
#include "uri.h"
#include "device-format.h"

#define GNOME_FILES "x-special/gnome-copied-files"
#define URI_LIST "text/uri-list"

struct _FmActions {
    GtkWindow *window;
    void (*report)(const char *, gpointer);
    void (*refresh)(const FmOperation *, gpointer);
    void (*busy_changed)(gpointer);
    gpointer data;
    gboolean busy, device_busy;
    GdkContentProvider *clipboard_content;
    GCancellable *transfer_cancel;
    GtkWidget *transfer_status, *progress_bar, *cancel_button;
    guint progress_timer;
    GMutex progress_lock;
    GFile *progress_file;
    guint progress_index, progress_count;
    FmTransferPhase progress_phase;
    goffset progress_current, progress_total;
    FmOperationKind transfer_kind;
};

typedef struct {
    FmActions *actions;
    FmOperation *operation;
    FmFormatTarget *format_target;
    GtkWindow *window;
    GtkWidget *body, *entry, *format, *format_error, *confirm, *cancel;
} Prompt;

typedef struct {
    FmActions *actions;
    GFile *folder;
    GdkContentProvider *content;
    gboolean move;
} Paste;

typedef struct {
    FmActions *actions;
    FmOperation *operation;
} ExtractChoice;

FmActions *fm_actions_new(GtkWindow *window, void (*report)(const char *, gpointer),
                          void (*refresh)(const FmOperation *, gpointer), void (*busy_changed)(gpointer), gpointer data)
{
    FmActions *actions = g_new0(FmActions, 1);
    actions->window = window;
    actions->report = report;
    actions->refresh = refresh;
    actions->busy_changed = busy_changed;
    actions->data = data;
    g_mutex_init(&actions->progress_lock);
    return actions;
}

void fm_actions_free(FmActions *actions)
{
    g_clear_object(&actions->clipboard_content);
    g_clear_object(&actions->progress_file);
    g_mutex_clear(&actions->progress_lock);
    g_free(actions);
}

gboolean fm_actions_busy(FmActions *actions) { return actions->busy; }
gboolean fm_actions_device_busy(FmActions *actions) { return actions->device_busy; }

static void set_busy(FmActions *actions, gboolean busy)
{
    if (actions->busy == busy)
        return;
    actions->busy = busy;
    actions->busy_changed(actions->data);
}

gboolean fm_actions_begin_device_change(FmActions *actions)
{
    if (actions->busy)
        return FALSE;
    actions->device_busy = TRUE;
    set_busy(actions, TRUE);
    return TRUE;
}

void fm_actions_end_device_change(FmActions *actions)
{
    actions->device_busy = FALSE;
    set_busy(actions, FALSE);
}

static void stop_transfer(GtkButton *button, gpointer data)
{
    FmActions *actions = data;
    gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
    g_cancellable_cancel(actions->transfer_cancel);
}

GtkWidget *fm_actions_make_transfer_status(FmActions *actions)
{
    actions->transfer_status = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    actions->progress_bar = gtk_progress_bar_new();
    gtk_widget_set_valign(actions->progress_bar, GTK_ALIGN_CENTER);
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(actions->progress_bar), TRUE);
    gtk_box_append(GTK_BOX(actions->transfer_status), actions->progress_bar);

    actions->cancel_button = gtk_button_new_from_icon_name("process-stop-symbolic");
    gtk_widget_add_css_class(actions->cancel_button, "flat");
    gtk_widget_set_focus_on_click(actions->cancel_button, FALSE);
    gtk_widget_set_tooltip_text(actions->cancel_button, "Stop transfer after any item being finalized");
    gtk_accessible_update_property(GTK_ACCESSIBLE(actions->cancel_button), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   "Cancel transfer", -1);
    g_signal_connect(actions->cancel_button, "clicked", G_CALLBACK(stop_transfer), actions);
    gtk_box_append(GTK_BOX(actions->transfer_status), actions->cancel_button);
    gtk_widget_set_visible(actions->transfer_status, FALSE);
    return actions->transfer_status;
}

static void transfer_progress(guint index, guint count, GFile *file, FmTransferPhase phase,
                              goffset current, goffset total, gpointer data)
{
    FmActions *actions = data;
    g_mutex_lock(&actions->progress_lock);
    g_set_object(&actions->progress_file, file);
    actions->progress_index = index;
    actions->progress_count = count;
    actions->progress_phase = phase;
    actions->progress_current = current;
    actions->progress_total = total;
    g_mutex_unlock(&actions->progress_lock);
}

static gboolean show_transfer_progress(gpointer data)
{
    FmActions *actions = data;
    g_mutex_lock(&actions->progress_lock);
    g_autoptr(GFile) file = actions->progress_file ? g_object_ref(actions->progress_file) : NULL;
    guint index = actions->progress_index;
    guint count = actions->progress_count;
    FmTransferPhase phase = actions->progress_phase;
    goffset current = actions->progress_current;
    goffset total = actions->progress_total;
    g_mutex_unlock(&actions->progress_lock);

    const char *status = "Preparing";
    if (file) {
        if (phase == FM_TRANSFER_COPYING) {
            switch (actions->transfer_kind) {
            case FM_MOVE: status = "Copying for move"; break;
            case FM_COMPRESS: status = "Compressing"; break;
            case FM_EXTRACT: status = "Extracting"; break;
            default: status = "Copying"; break;
            }
        } else if (phase == FM_TRANSFER_VERIFYING)
            status = "Verifying";
        else
            status = "Finalizing";
    }
    if (g_cancellable_is_cancelled(actions->transfer_cancel))
        status = "Stopping";

    GtkProgressBar *bar = GTK_PROGRESS_BAR(actions->progress_bar);
    g_autofree char *label = count > 1 ? g_strdup_printf("%s %u/%u", status, index, count) : g_strdup(status);
    gtk_progress_bar_set_text(bar, label);
    if (total > 0)
        gtk_progress_bar_set_fraction(bar, CLAMP((double) current / total, 0.0, 1.0));
    else
        gtk_progress_bar_pulse(bar);
    g_autofree char *where = file ? fm_display_path(file) : NULL;
    if (where && total > 0) {
        g_autofree char *done = g_format_size(current);
        g_autofree char *size = g_format_size(total);
        g_autofree char *tooltip = g_strdup_printf("%s\n%s of %s", where, done, size);
        gtk_widget_set_tooltip_text(actions->progress_bar, tooltip);
    } else {
        gtk_widget_set_tooltip_text(actions->progress_bar, where);
    }
    return G_SOURCE_CONTINUE;
}

static void begin_transfer_status(FmActions *actions, guint count)
{
    actions->transfer_cancel = g_cancellable_new();
    actions->progress_index = 1;
    actions->progress_count = count;
    actions->progress_current = actions->progress_total = 0;
    if (actions->transfer_status) {
        gtk_widget_set_sensitive(actions->cancel_button, TRUE);
        gtk_widget_set_visible(actions->transfer_status, TRUE);
        show_transfer_progress(actions);
        actions->progress_timer = g_timeout_add(100, show_transfer_progress, actions);
    }
}

static void end_transfer_status(FmActions *actions)
{
    g_clear_handle_id(&actions->progress_timer, g_source_remove);
    if (actions->transfer_status)
        gtk_widget_set_visible(actions->transfer_status, FALSE);
    g_clear_object(&actions->transfer_cancel);
    g_clear_object(&actions->progress_file);
}

static void resume_moves_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
    (void) source;
    (void) data;
    g_task_return_pointer(task, fm_transfer_resume_moves(cancellable), g_free);
}

static void resume_moves_done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void) source;
    FmActions *actions = data;
    g_autofree char *message = g_task_propagate_pointer(G_TASK(result), NULL);
    end_transfer_status(actions);
    set_busy(actions, FALSE);
    actions->refresh(NULL, actions->data);
    actions->report(message, actions->data);
}

void fm_actions_resume_moves(FmActions *actions)
{
    if (actions->busy || !fm_transfer_has_pending_moves())
        return;

    set_busy(actions, TRUE);
    actions->report("Checking interrupted moves…", actions->data);
    begin_transfer_status(actions, 0);
    g_autoptr(GTask) task = g_task_new(NULL, actions->transfer_cancel, resume_moves_done, actions);
    g_task_set_check_cancellable(task, FALSE);
    g_task_run_in_thread(task, resume_moves_thread);
}

static void open_done(GObject *object, GAsyncResult *result, gpointer data)
{
    (void) object;
    FmActions *actions = data;
    g_autoptr(GError) error = NULL;
    if (!g_app_info_launch_default_for_uri_finish(result, &error))
        actions->report(error->message, actions->data);
}

void fm_actions_open(FmActions *actions, GFile *file)
{
    GtkWidget *window = GTK_WIDGET(actions->window);
    g_autofree char *uri = g_file_get_uri(file);
    g_autoptr(GdkAppLaunchContext) context =
        gdk_display_get_app_launch_context(gtk_widget_get_display(window));
    g_app_info_launch_default_for_uri_async(uri, G_APP_LAUNCH_CONTEXT(context), NULL, open_done, actions);
}

static const char *operation_text(FmOperationKind kind)
{
    switch (kind) {
    case FM_NEW_FOLDER: return "Creating folder…";
    case FM_NEW_FILE: return "Creating file…";
    case FM_RENAME: return "Renaming…";
    case FM_COPY:
    case FM_COPY_OR_DUPLICATE: return "Copying…";
    case FM_MOVE: return "Moving…";
    case FM_TRASH: return "Moving to Trash…";
    case FM_DELETE: return "Deleting permanently…";
    case FM_COMPRESS: return "Compressing…";
    case FM_EXTRACT: return "Extracting…";
    }
    g_assert_not_reached();
}

static const char *operation_done_text(FmOperationKind kind)
{
    switch (kind) {
    case FM_NEW_FOLDER: return "%u folder created";
    case FM_NEW_FILE: return "%u file created";
    case FM_RENAME: return "%u item renamed";
    case FM_COPY:
    case FM_COPY_OR_DUPLICATE: return "%u copied";
    case FM_MOVE: return "%u moved";
    case FM_TRASH: return "%u moved to Trash";
    case FM_DELETE: return "%u permanently deleted";
    case FM_COMPRESS: return "%u archive created";
    case FM_EXTRACT: return "%u extracted";
    }
    g_assert_not_reached();
}

static void operation_done(GObject *object, GAsyncResult *result, gpointer data)
{
    (void) object;
    FmActions *actions = data;
    GTask *task = G_TASK(result);
    FmOperation *operation = g_task_get_task_data(task);
    FmOperationResult *outcome = g_task_propagate_pointer(task, NULL);
    if (actions->transfer_cancel)
        end_transfer_status(actions);
    set_busy(actions, FALSE);
    actions->refresh(operation, actions->data);

    GdkClipboard *clipboard = gtk_widget_get_clipboard(GTK_WIDGET(actions->window));
    GdkContentProvider *original = g_object_get_data(G_OBJECT(task), "filemote-paste-content");
    if (operation->kind == FM_MOVE && original && gdk_clipboard_get_content(clipboard) == original) {
        if (!outcome->failed->len)
            gdk_clipboard_set_content(clipboard, NULL);
        else if (outcome->completed)
            fm_actions_clip(actions, outcome->failed, TRUE);
    }

    guint count = fm_operation_count(operation);
    guint failed = count - outcome->completed - outcome->cancelled;
    g_autoptr(GString) message = g_string_new(NULL);
    g_string_append_printf(message, operation_done_text(operation->kind), outcome->completed);
    if (failed)
        g_string_append_printf(message, ", %u failed", failed);
    if (outcome->cancelled)
        g_string_append_printf(message, ", %u cancelled", outcome->cancelled);
    if (outcome->warnings)
        g_string_append_printf(message, ", %u with warnings", outcome->warnings);
    if (outcome->message)
        g_string_append_printf(message, "\n%s", outcome->message);
    actions->report(message->str, actions->data);

    fm_operation_result_free(outcome);
}

typedef struct {
    GtkWindow *window;
    const char *detail;
    GCancellable *cancel;
    GAsyncQueue *reply;
} ExtractionQuestion;

static void extraction_answer(GObject *dialog, GAsyncResult *result, gpointer data)
{
    GAsyncQueue *reply = data;
    int choice = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(dialog), result, NULL);
    g_async_queue_push(reply, GINT_TO_POINTER(choice == 1 ? GTK_RESPONSE_ACCEPT : GTK_RESPONSE_CANCEL));
    g_async_queue_unref(reply);
}

static gboolean ask_extraction_limit(gpointer data)
{
    ExtractionQuestion *question = data;
    if (g_cancellable_is_cancelled(question->cancel)) {
        g_async_queue_push(question->reply, GINT_TO_POINTER(GTK_RESPONSE_CANCEL));
        return G_SOURCE_REMOVE;
    }
    const char *buttons[] = { "_Cancel", "_Continue", NULL };
    g_autoptr(GtkAlertDialog) dialog = gtk_alert_dialog_new("Continue large extraction?");
    gtk_alert_dialog_set_detail(dialog, question->detail);
    gtk_alert_dialog_set_buttons(dialog, buttons);
    gtk_alert_dialog_set_default_button(dialog, 0);
    gtk_alert_dialog_set_cancel_button(dialog, 0);
    gtk_alert_dialog_choose(dialog, question->window, question->cancel, extraction_answer,
                            g_async_queue_ref(question->reply));
    return G_SOURCE_REMOVE;
}

/* Only the worker waits. Keep the same open files and private stage while
 * the main loop handles the question, cancellation and window events. */
static gboolean confirm_extraction(GFile *file, const char *reason, GCancellable *cancel, gpointer data)
{
    FmActions *actions = data;
    g_autofree char *name = fm_location_label(file);
    g_autofree char *detail = g_strdup_printf("%s\n\n%s\n\nContinue without size or entry limits for this "
        "selection? Large archives can fill the destination. Free space checks will continue.", name, reason);
    g_autoptr(GAsyncQueue) reply = g_async_queue_new();
    ExtractionQuestion question = { actions->window, detail, cancel, reply };
    g_idle_add(ask_extraction_limit, &question);
    return GPOINTER_TO_INT(g_async_queue_pop(reply)) == GTK_RESPONSE_ACCEPT;
}

/* Clipboard reads and destination choosers already hold the busy state. */
static void start_worker(FmActions *actions, FmOperation *operation, GdkContentProvider *content)
{
    g_assert(actions->busy);
    actions->report(operation_text(operation->kind), actions->data);
    if (operation->kind == FM_EXTRACT) {
        operation->extraction.confirm = confirm_extraction;
        operation->extraction.data = actions;
    }
    if (operation->kind == FM_COPY || operation->kind == FM_COPY_OR_DUPLICATE || operation->kind == FM_MOVE ||
        operation->kind == FM_COMPRESS || operation->kind == FM_EXTRACT) {
        actions->transfer_kind = operation->kind;
        operation->progress = transfer_progress;
        operation->progress_data = actions;
        begin_transfer_status(actions, fm_operation_count(operation));
    }
    g_autoptr(GTask) task = g_task_new(NULL, actions->transfer_cancel, operation_done, actions);
    /* The worker accounts for completed items even if a later item is cancelled. */
    g_task_set_check_cancellable(task, FALSE);
    if (content)
        g_object_set_data_full(G_OBJECT(task), "filemote-paste-content", g_object_ref(content), g_object_unref);
    g_task_set_task_data(task, operation, (GDestroyNotify) fm_operation_free);
    g_task_run_in_thread(task, fm_operation_thread);
}

static void run_operation(FmActions *actions, FmOperation *operation, GdkContentProvider *content)
{
    if (actions->busy) {
        actions->report("A file operation is in progress.", actions->data);
        fm_operation_free(operation);
        return;
    }
    set_busy(actions, TRUE);
    start_worker(actions, operation, content);
}

static FmOperation *new_operation(FmOperationKind kind, GFile *folder, GPtrArray *files)
{
    FmOperation *operation = g_new0(FmOperation, 1);
    operation->kind = kind;
    operation->folder = folder ? g_object_ref(folder) : NULL;
    operation->files = files ? g_ptr_array_ref(files) : NULL;
    return operation;
}

static void prompt_free(Prompt *prompt)
{
    g_clear_pointer(&prompt->operation, fm_operation_free);
    g_clear_pointer(&prompt->format_target, fm_format_target_free);
    g_free(prompt);
}

static void set_prompt_valid(GtkEditable *entry, gpointer data)
{
    gtk_widget_set_sensitive(data, fm_valid_name(gtk_editable_get_text(entry)));
}

static void prompt_accept(GtkButton *button, gpointer data)
{
    (void) button;
    Prompt *prompt = data;
    if (prompt->entry) {
        const char *name = gtk_editable_get_text(GTK_EDITABLE(prompt->entry));
        if (!fm_valid_name(name))
            return;
        prompt->operation->name = g_strdup(name);
        if (prompt->format) {
            FmArchiveFormat format = gtk_drop_down_get_selected(GTK_DROP_DOWN(prompt->format));
            prompt->operation->archive_format = format;
            const char *extension = fm_archive_extension(format);
            g_autofree char *lower = g_ascii_strdown(name, -1);
            if (!g_str_has_suffix(lower, extension)) {
                g_free(prompt->operation->name);
                prompt->operation->name = g_strconcat(name, extension, NULL);
            }
        }
    }
    run_operation(prompt->actions, g_steal_pointer(&prompt->operation), NULL);
    gtk_window_destroy(prompt->window);
}

static void prompt_cancel(GtkButton *button, gpointer data)
{
    (void) button;
    gtk_window_destroy(data);
}

static gboolean prompt_key(GtkEventControllerKey *controller, guint key, guint code,
                           GdkModifierType modifiers, gpointer data)
{
    (void) controller;
    (void) code;
    (void) modifiers;
    if (key != GDK_KEY_Escape)
        return FALSE;
    gtk_window_destroy(data);
    return TRUE;
}

static Prompt *make_prompt(FmActions *actions, FmOperation *operation,
                           const char *title, const char *accept, gboolean destructive)
{
    Prompt *prompt = g_new0(Prompt, 1);
    prompt->actions = actions;
    prompt->operation = operation;
    prompt->window = GTK_WINDOW(gtk_window_new());
    g_object_set_data_full(G_OBJECT(prompt->window), "filemote-prompt", prompt,
                           (GDestroyNotify) prompt_free);
    gtk_window_set_title(prompt->window, title);
    gtk_window_set_transient_for(prompt->window, actions->window);
    gtk_window_set_modal(prompt->window, TRUE);
    gtk_window_set_destroy_with_parent(prompt->window, TRUE);
    gtk_window_set_default_size(prompt->window, 390, -1);
    gtk_window_set_resizable(prompt->window, FALSE);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_widget_add_css_class(box, "file-prompt");
    gtk_window_set_child(prompt->window, box);
    prompt->body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 7);
    gtk_box_append(GTK_BOX(box), prompt->body);

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 7);
    gtk_widget_set_halign(buttons, GTK_ALIGN_END);
    prompt->cancel = gtk_button_new_with_mnemonic("_Cancel");
    prompt->confirm = gtk_button_new_with_mnemonic(accept);
    gtk_widget_add_css_class(prompt->confirm, destructive ? "destructive-action" : "suggested-action");
    gtk_box_append(GTK_BOX(buttons), prompt->cancel);
    gtk_box_append(GTK_BOX(buttons), prompt->confirm);
    gtk_box_append(GTK_BOX(box), buttons);
    gtk_window_set_default_widget(prompt->window, destructive ? prompt->cancel : prompt->confirm);

    if (operation)
        g_signal_connect(prompt->confirm, "clicked", G_CALLBACK(prompt_accept), prompt);
    g_signal_connect(prompt->cancel, "clicked", G_CALLBACK(prompt_cancel), prompt->window);
    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(prompt_key), prompt->window);
    gtk_widget_add_controller(GTK_WIDGET(prompt->window), keys);
    return prompt;
}

static void prompt_name_entry(Prompt *prompt, const char *caption, const char *name)
{
    GtkWidget *label = gtk_label_new_with_mnemonic(caption);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    GtkWidget *entry = gtk_entry_new();
    prompt->entry = entry;
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_label_set_mnemonic_widget(GTK_LABEL(label), entry);
    if (name)
        gtk_editable_set_text(GTK_EDITABLE(entry), name);
    gtk_box_append(GTK_BOX(prompt->body), label);
    gtk_box_append(GTK_BOX(prompt->body), entry);
    g_signal_connect(entry, "changed", G_CALLBACK(set_prompt_valid), prompt->confirm);
    set_prompt_valid(GTK_EDITABLE(entry), prompt->confirm);
}

static void present_name_prompt(Prompt *prompt)
{
    gtk_window_set_focus(prompt->window, prompt->entry);
    gtk_window_present(prompt->window);
    gtk_editable_select_region(GTK_EDITABLE(prompt->entry), 0, -1);
}

void fm_actions_name(FmActions *actions, FmOperationKind kind, GFile *folder, GFile *file)
{
    if (actions->busy)
        return;

    g_autoptr(GPtrArray) item = NULL;
    if (file) {
        item = g_ptr_array_new_with_free_func(g_object_unref);
        g_ptr_array_add(item, g_object_ref(file));
    }
    const char *title = kind == FM_NEW_FOLDER ? "New Folder" : kind == FM_NEW_FILE ? "New File" : "Rename";
    const char *accept = kind == FM_RENAME ? "_Rename" : "_Create";
    Prompt *prompt = make_prompt(actions, new_operation(kind, folder, item), title, accept, FALSE);

    g_autofree char *basename = file ? g_file_get_basename(file) : NULL;
    g_autofree char *name = basename ? g_filename_display_name(basename) : NULL;
    prompt_name_entry(prompt, "_Name", name);
    present_name_prompt(prompt);
}

void fm_actions_compress(FmActions *actions, GPtrArray *files, GFile *folder)
{
    if (actions->busy || !files->len)
        return;

    Prompt *prompt = make_prompt(actions, new_operation(FM_COMPRESS, folder, files),
                                 "Compress", "_Compress", FALSE);
    g_autofree char *name = files->len == 1 ? fm_location_label(g_ptr_array_index(files, 0)) : g_strdup("Archive");
    prompt_name_entry(prompt, "Archive _name", name);

    const char *const formats[] = { "ZIP (.zip)", "Tar + gzip (.tar.gz)", NULL };
    GtkWidget *label = gtk_label_new_with_mnemonic("_Format");
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    prompt->format = gtk_drop_down_new_from_strings(formats);
    gtk_label_set_mnemonic_widget(GTK_LABEL(label), prompt->format);
    gtk_box_append(GTK_BOX(prompt->body), label);
    gtk_box_append(GTK_BOX(prompt->body), prompt->format);
    present_name_prompt(prompt);
}

static void extract_folder_chosen(GObject *object, GAsyncResult *result, gpointer data)
{
    g_autofree ExtractChoice *choice = data;
    FmActions *actions = choice->actions;
    g_autoptr(GError) error = NULL;
    GFile *folder = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(object), result, &error);
    if (!folder) {
        set_busy(actions, FALSE);
        if (!g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED) &&
            !g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_CANCELLED))
            actions->report(error->message, actions->data);
        fm_operation_free(choice->operation);
        return;
    }
    choice->operation->folder = folder;
    start_worker(actions, choice->operation, NULL);
}

void fm_actions_extract(FmActions *actions, GPtrArray *files, GFile *initial, gboolean choose_destination)
{
    if (actions->busy || !files->len)
        return;
    if (!choose_destination) {
        run_operation(actions, new_operation(FM_EXTRACT, initial, files), NULL);
        return;
    }

    set_busy(actions, TRUE);
    ExtractChoice *choice = g_new(ExtractChoice, 1);
    *choice = (ExtractChoice) { actions, new_operation(FM_EXTRACT, NULL, files) };
    g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dialog, "Extract To");
    gtk_file_dialog_set_accept_label(dialog, "Extract");
    gtk_file_dialog_set_initial_folder(dialog, initial);
    gtk_file_dialog_select_folder(dialog, actions->window, NULL, extract_folder_chosen, choice);
}

void fm_actions_delete(FmActions *actions, GPtrArray *files, gboolean permanent)
{
    if (actions->busy || !files->len)
        return;

    Prompt *prompt = make_prompt(actions, new_operation(permanent ? FM_DELETE : FM_TRASH, NULL, files),
                                 permanent ? "Delete Permanently" : "Move to Trash",
                                 permanent ? "_Delete Permanently" : "Move to _Trash", TRUE);
    g_autofree char *message = NULL;
    if (files->len == 1) {
        g_autofree char *name = fm_location_label(g_ptr_array_index(files, 0));
        message = g_strdup_printf(permanent ? "Permanently delete “%s”?" : "Move “%s” to the Trash?", name);
    } else {
        message = g_strdup_printf(permanent ? "Permanently delete %u selected items?" : "Move %u selected items to the Trash?",
                                  files->len);
    }

    GtkWidget *label = gtk_label_new(message);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_box_append(GTK_BOX(prompt->body), label);
    if (permanent) {
        GtkWidget *detail = gtk_label_new("This also deletes any contents of the selected folders.");
        gtk_label_set_xalign(GTK_LABEL(detail), 0);
        gtk_label_set_wrap(GTK_LABEL(detail), TRUE);
        gtk_box_append(GTK_BOX(prompt->body), detail);
    }
    gtk_window_set_focus(prompt->window, prompt->cancel);
    gtk_window_present(prompt->window);
}

static const char *format_name(const char *filesystem)
{
    const struct { const char *id, *name; } names[] = {
        { "btrfs", "Btrfs" }, { "exfat", "exFAT" }, { "vfat", "FAT" },
        { "ext2", "Ext2" }, { "ext3", "Ext3" }, { "ext4", "Ext4" },
        { "xfs", "XFS" }, { "f2fs", "F2FS" }, { "ntfs", "NTFS" },
        { "nilfs2", "NILFS2" }, { "udf", "UDF" },
    };
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        if (g_str_equal(filesystem, names[i].id))
            return names[i].name;
    }
    return filesystem;
}

typedef struct {
    FmFormatTarget *target;
    const char *filesystem;
    char *label;
} FormatJob;

static void format_job_free(FormatJob *job)
{
    fm_format_target_free(job->target);
    g_free(job->label);
    g_free(job);
}

static void format_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
    (void) source;
    (void) cancellable;
    FormatJob *job = data;
    g_autoptr(GError) error = NULL;
    if (fm_format_apply(job->target, job->filesystem, job->label, &error))
        g_task_return_boolean(task, TRUE);
    else
        g_task_return_error(task, g_steal_pointer(&error));
}

static void format_done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void) source;
    FmActions *actions = data;
    fm_actions_end_device_change(actions);
    FormatJob *job = g_task_get_task_data(G_TASK(result));
    g_autoptr(GError) error = NULL;
    gboolean success = g_task_propagate_boolean(G_TASK(result), &error);
    g_autofree char *message = success ?
        g_strdup_printf("%s formatted as %s.", job->target->device, format_name(job->filesystem)) :
        g_strdup_printf("Could not format %s. %s", job->target->device, error->message);
    actions->refresh(NULL, actions->data);
    actions->report(message, actions->data);
}

static const char *selected_filesystem(Prompt *prompt)
{
    guint choice = gtk_drop_down_get_selected(GTK_DROP_DOWN(prompt->format));
    if (!prompt->format_target || choice >= prompt->format_target->filesystems->len)
        return NULL;
    return g_ptr_array_index(prompt->format_target->filesystems, choice);
}

static void update_format_prompt(Prompt *prompt)
{
    const char *filesystem = selected_filesystem(prompt);
    const char *label = gtk_editable_get_text(GTK_EDITABLE(prompt->entry));
    const char *error = filesystem ? fm_format_label_error(filesystem, label) : NULL;
    gtk_label_set_text(GTK_LABEL(prompt->format_error), error ? error : "");
    gtk_widget_set_visible(prompt->format_error, error != NULL);
    gtk_widget_set_sensitive(prompt->confirm, filesystem && !error);
}

static void format_confirmed(GtkButton *button, gpointer data)
{
    (void) button;
    Prompt *prompt = data;
    FmActions *actions = prompt->actions;
    const char *filesystem = selected_filesystem(prompt);
    const char *label = gtk_editable_get_text(GTK_EDITABLE(prompt->entry));
    if (!filesystem || fm_format_label_error(filesystem, label) || !fm_actions_begin_device_change(actions))
        return;
    FormatJob *job = g_new(FormatJob, 1);
    *job = (FormatJob) { g_steal_pointer(&prompt->format_target), filesystem, g_strdup(label) };
    g_autofree char *message = g_strdup_printf("Formatting %s…", job->target->device);
    actions->report(message, actions->data);
    g_autoptr(GTask) task = g_task_new(NULL, NULL, format_done, actions);
    g_task_set_task_data(task, job, (GDestroyNotify) format_job_free);
    gtk_window_destroy(prompt->window);
    g_task_run_in_thread(task, format_thread);
}

static void inspect_format_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
    (void) source;
    (void) cancellable;
    const char *device;
    gboolean whole_drive;
    g_variant_get(data, "(&sb)", &device, &whole_drive);
    g_autoptr(GError) error = NULL;
    FmFormatTarget *target = fm_format_inspect(device, whole_drive, &error);
    if (target)
        g_task_return_pointer(task, target, (GDestroyNotify) fm_format_target_free);
    else
        g_task_return_error(task, g_steal_pointer(&error));
}

static void inspect_format_done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void) source;
    FmActions *actions = data;
    fm_actions_end_device_change(actions);
    g_autoptr(GError) error = NULL;
    FmFormatTarget *target = g_task_propagate_pointer(G_TASK(result), &error);
    if (!target) {
        actions->report(error->message, actions->data);
        return;
    }

    actions->report("", actions->data);
    Prompt *prompt = make_prompt(actions, NULL, target->whole_drive ? "Format Entire Drive" : "Format Volume",
                                 target->whole_drive ? "_Erase and Format" : "_Format", TRUE);
    prompt->format_target = target;
    g_autofree char *size = g_format_size(target->bytes);
    g_autofree char *details = g_strdup_printf("%s\n%s · %s", target->label && *target->label ?
                                               target->label : "External drive", target->device, size);
    GtkWidget *identity = gtk_label_new(details);
    gtk_label_set_xalign(GTK_LABEL(identity), 0);
    gtk_label_set_wrap(GTK_LABEL(identity), TRUE);
    gtk_box_append(GTK_BOX(prompt->body), identity);

    if (target->whole_drive) {
        guint count = g_hash_table_size(target->partitions);
        const char *table = target->table_type;
        if (!table)
            table = "No partition table";
        else if (!*table)
            table = "Unknown partition table";
        else if (g_str_equal(table, "dos"))
            table = "MBR";
        else if (g_str_equal(table, "gpt"))
            table = "GPT";
        g_autofree char *layout = g_strdup_printf("%s · %u %s", table, count, count == 1 ? "partition" : "partitions");
        GtkWidget *summary = gtk_label_new(layout);
        gtk_label_set_xalign(GTK_LABEL(summary), 0);
        gtk_box_append(GTK_BOX(prompt->body), summary);
    }

    GtkWidget *warning = gtk_label_new(target->whole_drive ?
        "This erases every partition and all files on the drive." :
        "This erases all files on the selected volume.");
    gtk_label_set_xalign(GTK_LABEL(warning), 0);
    gtk_label_set_wrap(GTK_LABEL(warning), TRUE);
    gtk_box_append(GTK_BOX(prompt->body), warning);

    GtkStringList *choices = gtk_string_list_new(NULL);
    for (guint i = 0; i < target->filesystems->len; i++)
        gtk_string_list_append(choices, format_name(g_ptr_array_index(target->filesystems, i)));
    GtkWidget *label = gtk_label_new_with_mnemonic("_Filesystem");
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    prompt->format = gtk_drop_down_new(G_LIST_MODEL(choices), NULL);
    gtk_label_set_mnemonic_widget(GTK_LABEL(label), prompt->format);
    gtk_box_append(GTK_BOX(prompt->body), label);
    gtk_box_append(GTK_BOX(prompt->body), prompt->format);

    GtkWidget *name = gtk_label_new_with_mnemonic("_Volume name (optional)");
    gtk_label_set_xalign(GTK_LABEL(name), 0);
    prompt->entry = gtk_entry_new();
    gtk_label_set_mnemonic_widget(GTK_LABEL(name), prompt->entry);
    prompt->format_error = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(prompt->format_error), 0);
    gtk_label_set_wrap(GTK_LABEL(prompt->format_error), TRUE);
    gtk_widget_add_css_class(prompt->format_error, "error");
    gtk_box_append(GTK_BOX(prompt->body), name);
    gtk_box_append(GTK_BOX(prompt->body), prompt->entry);
    gtk_box_append(GTK_BOX(prompt->body), prompt->format_error);

    g_signal_connect_swapped(prompt->entry, "changed", G_CALLBACK(update_format_prompt), prompt);
    g_signal_connect_swapped(prompt->format, "notify::selected", G_CALLBACK(update_format_prompt), prompt);
    update_format_prompt(prompt);
    g_signal_connect(prompt->confirm, "clicked", G_CALLBACK(format_confirmed), prompt);
    gtk_window_set_focus(prompt->window, prompt->cancel);
    gtk_window_present(prompt->window);
}

void fm_actions_format(FmActions *actions, const char *device, gboolean whole_drive)
{
    if (!fm_actions_begin_device_change(actions))
        return;
    actions->report(whole_drive ? "Checking the selected drive…" : "Checking the selected volume…", actions->data);
    g_autoptr(GTask) task = g_task_new(NULL, NULL, inspect_format_done, actions);
    g_task_set_task_data(task, g_variant_ref_sink(g_variant_new("(sb)", device, whole_drive)),
                         (GDestroyNotify) g_variant_unref);
    g_task_run_in_thread(task, inspect_format_thread);
}

void fm_actions_clip(FmActions *actions, GPtrArray *files, gboolean move)
{
    if (!files->len)
        return;

    GString *gnome = g_string_new(move ? "cut\n" : "copy\n");
    GString *uris = g_string_new(NULL);
    for (guint i = 0; i < files->len; i++) {
        g_autofree char *uri = g_file_get_uri(g_ptr_array_index(files, i));
        g_string_append_printf(gnome, "%s\n", uri);
        g_string_append_printf(uris, "%s\r\n", uri);
    }
    g_autoptr(GBytes) gnome_bytes = g_string_free_to_bytes(gnome);
    g_autoptr(GBytes) uri_bytes = g_string_free_to_bytes(uris);
    GdkContentProvider *formats[] = {
        gdk_content_provider_new_for_bytes(GNOME_FILES, gnome_bytes),
        gdk_content_provider_new_for_bytes(URI_LIST, uri_bytes)
    };

    GdkClipboard *clipboard = gtk_widget_get_clipboard(GTK_WIDGET(actions->window));
    g_clear_object(&actions->clipboard_content);
    actions->clipboard_content = gdk_content_provider_new_union(formats, G_N_ELEMENTS(formats));
    if (move)
        g_object_set_data_full(G_OBJECT(actions->clipboard_content), "filemote-cut-files",
                               g_ptr_array_ref(files), (GDestroyNotify) g_ptr_array_unref);
    if (!gdk_clipboard_set_content(clipboard, actions->clipboard_content)) {
        actions->report("The clipboard is unavailable.", actions->data);
        return;
    }

    g_autofree char *message = g_strdup_printf(move ? "%u ready to move" : "%u copied to clipboard", files->len);
    actions->report(message, actions->data);
}

static void paste_free(Paste *paste)
{
    g_object_unref(paste->folder);
    g_clear_object(&paste->content);
    g_free(paste);
}

static void paste_failed(Paste *paste, const char *message)
{
    FmActions *actions = paste->actions;
    set_busy(actions, FALSE);
    actions->report(message, actions->data);
    paste_free(paste);
}

static void read_clipboard_stream(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
    (void) source;
    (void) cancellable;
    GInputStream *stream = data;
    g_autoptr(GError) error = NULL;
    GString *bytes = g_string_new(NULL);
    char buffer[8192];
    gssize read;
    do {
        read = g_input_stream_read(stream, buffer, sizeof buffer, NULL, &error);
        if (read > 0)
            g_string_append_len(bytes, buffer, read);
    } while (read > 0 && bytes->len < 8 * 1024 * 1024);

    if (!error && read > 0)
        g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_NO_SPACE, "The clipboard file list is too large.");
    if (error) {
        g_string_free(bytes, TRUE);
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }
    g_task_return_pointer(task, g_string_free(bytes, FALSE), g_free);
}

static void clipboard_read(GObject *source, GAsyncResult *result, gpointer data)
{
    (void) source;
    Paste *paste = data;
    FmActions *actions = paste->actions;
    g_autoptr(GError) error = NULL;
    g_autofree char *text = g_task_propagate_pointer(G_TASK(result), &error);
    if (!text) {
        paste_failed(paste, error->message);
        return;
    }

    char *uri_text = text;
    gboolean cut = FALSE;
    if (paste->move) {
        char *line = strchr(text, '\n');
        if (line) {
            *line = '\0';
            cut = g_str_equal(g_strstrip(text), "cut");
            uri_text = line + 1;
        }
    }

    g_auto(GStrv) uris = g_uri_list_extract_uris(uri_text);
    g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_object_unref);
    for (guint i = 0; uris[i]; i++) {
        g_autofree char *scheme = g_uri_parse_scheme(uris[i]);
        if (scheme)
            g_ptr_array_add(files, g_file_new_for_uri(uris[i]));
    }
    if (!files->len) {
        paste_failed(paste, "The clipboard contains no files.");
        return;
    }
    start_worker(actions, new_operation(cut ? FM_MOVE : FM_COPY, paste->folder, files), paste->content);
    paste_free(paste);
}

static void paste_stream_open(GObject *source, GAsyncResult *result, gpointer data)
{
    Paste *paste = data;
    g_autoptr(GError) error = NULL;
    const char *mime = NULL;
    GInputStream *stream = gdk_clipboard_read_finish(GDK_CLIPBOARD(source), result, &mime, &error);
    if (!stream) {
        paste_failed(paste, "The clipboard contains no files.");
        return;
    }

    paste->move = g_strcmp0(mime, GNOME_FILES) == 0;
    g_autoptr(GTask) task = g_task_new(NULL, NULL, clipboard_read, paste);
    g_task_set_task_data(task, stream, g_object_unref);
    g_task_run_in_thread(task, read_clipboard_stream);
}

void fm_actions_paste(FmActions *actions, GFile *folder)
{
    if (actions->busy)
        return;

    GdkClipboard *clipboard = gtk_widget_get_clipboard(GTK_WIDGET(actions->window));
    /* A URI round trip would discard the identities captured at Cut. */
    GdkContentProvider *content = gdk_clipboard_get_content(clipboard);
    GPtrArray *cut = content ? g_object_get_data(G_OBJECT(content), "filemote-cut-files") : NULL;
    if (cut) {
        run_operation(actions, new_operation(FM_MOVE, folder, cut), content);
        return;
    }
    Paste *paste = g_new0(Paste, 1);
    paste->actions = actions;
    paste->folder = g_object_ref(folder);
    if (actions->clipboard_content && gdk_clipboard_get_content(clipboard) == actions->clipboard_content)
        paste->content = g_object_ref(actions->clipboard_content);
    const char *formats[] = { GNOME_FILES, URI_LIST, NULL };
    set_busy(actions, TRUE);
    gdk_clipboard_read_async(clipboard, formats, G_PRIORITY_DEFAULT, NULL, paste_stream_open, paste);
}

void fm_actions_transfer(FmActions *actions, GPtrArray *files, GFile *folder, FmTransferMode mode)
{
    FmOperationKind kind = mode == FM_TRANSFER_MOVE ? FM_MOVE :
        mode == FM_TRANSFER_COPY_OR_DUPLICATE ? FM_COPY_OR_DUPLICATE : FM_COPY;
    if (files->len)
        run_operation(actions, new_operation(kind, folder, files), NULL);
}
