#define _XOPEN_SOURCE 700
#include "files.h"
#include "uri.h"

#include <errno.h>
#include <gio/gunixmounts.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>

GPtrArray *fm_list_files(GFile *folder, GCancellable *cancellable, GError **error)
{
    g_autoptr(GFileEnumerator) enumerator =
        g_file_enumerate_children(folder, FM_FILE_ATTRIBUTES, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                  cancellable, error);
    if (!enumerator)
        return NULL;

    g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_object_unref);
    g_autoptr(GError) read_error = NULL;
    GFileInfo *info;
    while ((info = g_file_enumerator_next_file(enumerator, cancellable, &read_error))) {
        /* Display the target's type for navigation, but act on the link itself. */
        if (g_file_info_get_is_symlink(info)) {
            g_autoptr(GFile) file = g_file_enumerator_get_child(enumerator, info);
            GFileInfo *display = g_file_query_info(file, FM_FILE_ATTRIBUTES, G_FILE_QUERY_INFO_NONE,
                                                   cancellable, NULL);
            if (display) {
                g_object_set_data_full(G_OBJECT(display), "filemote-link", info, g_object_unref);
                info = display;
            }
        }
        g_ptr_array_add(files, info);
    }
    if (read_error) {
        g_propagate_error(error, g_steal_pointer(&read_error));
        return NULL;
    }
    return g_steal_pointer(&files);
}

GFileInfo *fm_entry_info(GFileInfo *row)
{
    GFileInfo *link = g_object_get_data(G_OBJECT(row), "filemote-link");
    return link ? link : row;
}

char *fm_location_label(GFile *file)
{
    g_autofree char *path = g_file_get_path(file);
    if (!path)
        return fm_display_path(file);

    const char *home = g_get_home_dir();
    if (g_str_equal(path, home))
        return g_strdup("Home");
    if (g_str_equal(path, "/"))
        return g_strdup("File System");

    g_autofree char *name = g_file_get_basename(file);
    return g_filename_display_name(name);
}

char *fm_file_type(GFileInfo *info)
{
    if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY)
        return g_strdup(g_file_info_get_is_symlink(info) ? "Folder link" : "Folder");
    if (g_file_info_get_is_symlink(info))
        return g_strdup("Symbolic link");

    const char *type = g_file_info_get_content_type(info);
    return type ? g_content_type_get_description(type) : g_strdup("File");
}

char *fm_modified_label(GFileInfo *info, const char *format)
{
    g_autoptr(GDateTime) date = g_file_info_get_modification_date_time(info);
    if (!date)
        return g_strdup("—");

    g_autoptr(GDateTime) local = g_date_time_to_local(date);
    return g_date_time_format(local, format);
}

char *fm_fold_text(const char *text)
{
    g_autofree char *folded = g_utf8_casefold(text, -1);
    return g_utf8_normalize(folded, -1, G_NORMALIZE_DEFAULT_COMPOSE);
}

gboolean fm_matches_folded(const char *text, const char *query)
{
    if (!query)
        return TRUE;

    for (; *query; query = g_utf8_next_char(query)) {
        gunichar wanted = g_utf8_get_char(query);
        if (g_unichar_isspace(wanted))
            continue;
        while (*text && g_utf8_get_char(text) != wanted)
            text = g_utf8_next_char(text);
        if (!*text)
            return FALSE;
        text = g_utf8_next_char(text);
    }
    return TRUE;
}

gboolean fm_matches(const char *text, const char *query)
{
    if (!query || !*query)
        return TRUE;

    g_autofree char *folded = fm_fold_text(text);
    return fm_matches_folded(folded, query);
}

static gboolean is_network_filesystem(const char *type)
{
    const char *const types[] = {
        "cifs", "smb3", "smbfs", "nfs", "nfs4", "sshfs", "fuse.sshfs",
        "davfs", "fuse.davfs", "ceph", "glusterfs", "fuse.glusterfs", NULL
    };
    return type && g_strv_contains(types, type);
}

GHashTable *fm_network_mount_paths(void)
{
    g_autoptr(GHashTable) configured = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GList *points = g_unix_mount_points_get(NULL);
    for (GList *item = points; item; item = item->next) {
        GUnixMountPoint *point = item->data;
        if (is_network_filesystem(g_unix_mount_point_get_fs_type(point))) {
            const char *path = g_unix_mount_point_get_mount_path(point);
            g_hash_table_add(configured, g_canonicalize_filename(path, NULL));
        }
    }
    g_list_free_full(points, (GDestroyNotify) g_unix_mount_point_free);

    GHashTable *paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
#if GLIB_CHECK_VERSION(2, 84, 0)
    GList *mounts = g_unix_mount_entries_get(NULL);
#else
    GList *mounts = g_unix_mounts_get(NULL);
#endif
    for (GList *item = mounts; item; item = item->next) {
        GUnixMountEntry *mount = item->data;
#if GLIB_CHECK_VERSION(2, 84, 0)
        const char *type = g_unix_mount_entry_get_fs_type(mount);
        const char *path = g_unix_mount_entry_get_mount_path(mount);
#else
        const char *type = g_unix_mount_get_fs_type(mount);
        const char *path = g_unix_mount_get_mount_path(mount);
#endif
        if (g_str_equal(path, "/"))
            continue;

        /* An idle systemd automount appears as autofs until its path is opened. */
        if (is_network_filesystem(type) ||
            (g_strcmp0(type, "autofs") == 0 && g_hash_table_contains(configured, path)))
            g_hash_table_add(paths, g_strdup(path));
    }
#if GLIB_CHECK_VERSION(2, 84, 0)
    g_list_free_full(mounts, (GDestroyNotify) g_unix_mount_entry_free);
#else
    g_list_free_full(mounts, (GDestroyNotify) g_unix_mount_free);
#endif
    return paths;
}

static gboolean perform_operation(FmOperation *operation, GFile *file, GError **error)
{
    switch (operation->kind) {
    case FM_NEW_FOLDER:
    case FM_NEW_FILE: {
        g_autoptr(GFile) child =
            g_file_get_child_for_display_name(operation->folder, operation->name, error);
        if (!child)
            return FALSE;
        if (operation->kind == FM_NEW_FOLDER)
            return g_file_make_directory(child, NULL, error);

        g_autoptr(GFileOutputStream) stream = g_file_create(child, G_FILE_CREATE_NONE, NULL, error);
        return stream && g_output_stream_close(G_OUTPUT_STREAM(stream), NULL, error);
    }
    case FM_RENAME:
        return fm_rename_selected(file, operation->name, error);
    case FM_COPY:
    case FM_COPY_OR_DUPLICATE:
    case FM_MOVE:
    case FM_COMPRESS:
    case FM_EXTRACT:
        g_assert_not_reached();
    case FM_TRASH:
        return fm_check_selection(file, error) && g_file_trash(file, NULL, error);
    case FM_DELETE:
        return fm_delete_permanently(file, error);
    }

    g_assert_not_reached();
}

/* Include attempted paths even on failure. A batch may have partially succeeded. */
gboolean fm_operation_affects_folder(const FmOperation *operation, GFile *folder)
{
    if (!folder)
        return FALSE;
    if (operation->folder && g_file_equal(operation->folder, folder))
        return TRUE;

    if (operation->kind == FM_TRASH && g_file_has_uri_scheme(folder, "trash"))
        return TRUE;
    if (operation->kind != FM_RENAME && operation->kind != FM_MOVE &&
        operation->kind != FM_TRASH && operation->kind != FM_DELETE)
        return FALSE;

    /* A pane can be inside the folder being removed or moved. */
    for (guint i = 0; i < operation->files->len; i++) {
        GFile *source = g_ptr_array_index(operation->files, i);
        if (g_file_has_parent(source, folder) || g_file_equal(folder, source) || g_file_has_prefix(folder, source))
            return TRUE;
    }
    return FALSE;
}

void fm_operation_free(FmOperation *operation)
{
    g_clear_object(&operation->folder);
    g_clear_pointer(&operation->files, g_ptr_array_unref);
    g_free(operation->name);
    g_free(operation);
}

guint fm_operation_count(const FmOperation *operation)
{
    return operation->files && operation->kind != FM_COMPRESS ? operation->files->len : 1;
}

void fm_operation_result_free(FmOperationResult *result)
{
    g_ptr_array_unref(result->failed);
    g_free(result->message);
    g_free(result);
}

typedef struct {
    FmOperation *operation;
    guint current, count;
} OperationProgress;

static void operation_progress(GFile *file, FmTransferPhase phase, goffset current, goffset total, gpointer data)
{
    OperationProgress *progress = data;
    FmOperation *operation = progress->operation;
    if (operation->progress)
        operation->progress(progress->current, progress->count, file, phase, current, total, operation->progress_data);
}

void fm_operation_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
    (void) source;
    FmOperation *operation = data;
    FmOperationResult *result = g_new0(FmOperationResult, 1);
    result->failed = g_ptr_array_new_with_free_func(g_object_unref);
    guint count = fm_operation_count(operation);
    gboolean transfer = operation->kind == FM_COPY || operation->kind == FM_COPY_OR_DUPLICATE || operation->kind == FM_MOVE;
    FmTransferMode mode = operation->kind == FM_MOVE ? FM_TRANSFER_MOVE :
        operation->kind == FM_COPY_OR_DUPLICATE ? FM_TRANSFER_COPY_OR_DUPLICATE : FM_TRANSFER_COPY;
    g_autoptr(GString) issues = g_string_new(NULL);
    guint issue_count = 0;

    for (guint i = 0; i < count; i++) {
        GFile *file = operation->files && operation->kind != FM_COMPRESS ?
            g_ptr_array_index(operation->files, i) : NULL;
        g_autoptr(GError) error = NULL;
        if (g_cancellable_is_cancelled(cancellable)) {
            result->cancelled += count - i;
            if (operation->files)
                for (; i < count; i++)
                    g_ptr_array_add(result->failed, g_object_ref(g_ptr_array_index(operation->files, i)));
            break;
        }
        gboolean done;
        OperationProgress progress = { operation, i + 1, count };
        if (operation->kind == FM_COMPRESS) {
            done = fm_archive_compress(operation->files, operation->folder, operation->name, operation->archive_format,
                                       cancellable, operation_progress, &progress, &error) == FM_TRANSFER_DONE;
        } else if (operation->kind == FM_EXTRACT) {
            done = fm_archive_extract(file, operation->folder, &operation->extraction, cancellable,
                                      operation_progress, &progress, &error) == FM_TRANSFER_DONE;
        } else if (transfer) {
            done = fm_transfer_file(file, operation->folder, mode, cancellable,
                                    operation_progress, &progress, &error) == FM_TRANSFER_DONE;
        } else {
            done = perform_operation(operation, file, &error);
        }
        result->completed += done;
        if (!error)
            continue;

        result->warnings += done;
        if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            result->cancelled++;
        if (file && !done)
            g_ptr_array_add(result->failed, g_object_ref(file));
        if (issue_count++ < 12) {
            g_autofree char *name = file ? fm_location_label(file) : g_strdup(operation->name);
            if (issues->len)
                g_string_append_c(issues, '\n');
            g_string_append_printf(issues, "%s — %s", name, error->message);
        }
    }
    if (issue_count > 12)
        g_string_append_printf(issues, "\n%u more items", issue_count - 12);
    if (issues->len)
        result->message = g_string_free(g_steal_pointer(&issues), FALSE);

    g_task_return_pointer(task, result, (GDestroyNotify) fm_operation_result_free);
}

void fm_preview_free(FmPreview *preview)
{
    g_clear_object(&preview->image);
    g_free(preview->text);
    g_clear_pointer(&preview->paths, g_ptr_array_unref);
    g_free(preview);
}

static gint compare_preview_paths(gconstpointer a, gconstpointer b)
{
    return g_utf8_collate(*(const char *const *) a, *(const char *const *) b);
}

static GPtrArray *folder_preview_paths(GFile *folder, gboolean show_hidden,
                                       GCancellable *cancellable, gboolean *truncated, GError **error)
{
    g_autoptr(GFileEnumerator) files = g_file_enumerate_children(folder,
        "standard::display-name,standard::type,standard::is-hidden",
        G_FILE_QUERY_INFO_NONE, cancellable, error);
    if (!files)
        return NULL;

    g_autoptr(GPtrArray) paths = g_ptr_array_new_with_free_func(g_free);
    gsize remaining = FM_PREVIEW_NAME_BYTES;
    for (guint scanned = 0; ; scanned++) {
        GFileInfo *info;
        if (!g_file_enumerator_iterate(files, &info, NULL, cancellable, error))
            return NULL;
        if (!info)
            break;
        /* Hidden entries still cost a lookup. Bound the scan as well as the list. */
        if (scanned == 10 * FM_PREVIEW_LIMIT) {
            *truncated = TRUE;
            break;
        }
        if (!show_hidden && g_file_info_get_is_hidden(info))
            continue;
        const char *name = g_file_info_get_display_name(info);
        if (!name) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Could not read a folder entry name.");
            return NULL;
        }
        gboolean directory = g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY;
        gsize length = strlen(name) + directory;
        if (paths->len == FM_PREVIEW_LIMIT || length > remaining) {
            *truncated = TRUE;
            break;
        }
        remaining -= length;
        g_ptr_array_add(paths, directory ? g_strconcat(name, "/", NULL) : g_strdup(name));
    }
    if (!g_file_enumerator_close(files, cancellable, error))
        return NULL;
    g_ptr_array_sort(paths, compare_preview_paths);
    return g_steal_pointer(&paths);
}

static gboolean text_content_type(const char *type)
{
    if (!type)
        return FALSE;

    return g_content_type_is_a(type, "text/plain") ||
           g_content_type_is_a(type, "application/json") ||
           g_content_type_is_a(type, "application/xml") ||
           g_str_equal(type, "application/x-zerosize");
}

void fm_preview_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
    GFile *file = G_FILE(source);
    const FmPreviewOptions *options = data;
    g_autoptr(GError) error = NULL;
    FmPreview *preview = g_new0(FmPreview, 1);
    if (options->kind != FM_PREVIEW_FILE) {
        preview->paths = options->kind == FM_PREVIEW_ARCHIVE ?
            fm_archive_list_paths(file, cancellable, &preview->truncated, &error) :
            folder_preview_paths(file, options->show_hidden, cancellable, &preview->truncated, &error);
        if (preview->paths)
            g_task_return_pointer(task, preview, (GDestroyNotify) fm_preview_free);
        else {
            fm_preview_free(preview);
            g_task_return_error(task, g_steal_pointer(&error));
        }
        return;
    }

    g_autoptr(GFileInfo) info = g_file_query_info(file,
        G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE,
        G_FILE_QUERY_INFO_NONE, cancellable, &error);
    const char *type = info ? g_file_info_get_content_type(info) : NULL;
    if (type && g_file_info_get_file_type(info) == G_FILE_TYPE_REGULAR) {
        g_autofree char *mime = g_content_type_get_mime_type(type);
        gboolean image = mime && g_str_has_prefix(mime, "image/");
        gboolean text = text_content_type(type);
        preview->video = mime && g_str_has_prefix(mime, "video/");

        if (image || text) {
            g_autoptr(GFileInputStream) stream = g_file_read(file, cancellable, NULL);
            if (stream && image) {
                preview->image = gdk_pixbuf_new_from_stream_at_scale(G_INPUT_STREAM(stream),
                                                                     560, 420, TRUE, cancellable, NULL);
            } else if (stream) {
                const gsize limit = 32 * 1024;
                g_autofree char *buffer = g_malloc(limit + 1);
                gsize size;
                if (g_input_stream_read_all(G_INPUT_STREAM(stream), buffer, limit + 1,
                                            &size, cancellable, NULL) &&
                    !memchr(buffer, 0, MIN(limit, size))) {
                    preview->text = g_utf8_make_valid(buffer, (gssize) MIN(limit, size));
                    preview->truncated = size > limit;
                }
            }
        }
    }

    g_task_return_pointer(task, preview, (GDestroyNotify) fm_preview_free);
}
