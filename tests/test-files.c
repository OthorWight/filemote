#define _GNU_SOURCE
#include "files.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    GFile *folder;
    char *root, *item, *other, *target;
} Fixture;

static guint trashed;
static gboolean claim_rename, unsupported_rename;
static guint fail_read;
static enum { NORMAL_ATTRIBUTES, NO_ATTRIBUTES, ATTRIBUTE_ERROR } attributes;

GFileInfo *__real_g_file_enumerator_next_file(GFileEnumerator *, GCancellable *, GError **);
char *__real_g_file_build_attribute_list_for_copy(GFile *, GFileCopyFlags, GCancellable *, GError **);

GFileInfo *__wrap_g_file_enumerator_next_file(GFileEnumerator *dir, GCancellable *cancel, GError **error)
{
    if (fail_read && --fail_read == 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Simulated directory read failure");
        return NULL;
    }
    return __real_g_file_enumerator_next_file(dir, cancel, error);
}

char *__wrap_g_file_build_attribute_list_for_copy(GFile *file, GFileCopyFlags flags,
                                                  GCancellable *cancel, GError **error)
{
    if (attributes == NORMAL_ATTRIBUTES)
        return __real_g_file_build_attribute_list_for_copy(file, flags, cancel, error);
    if (attributes == ATTRIBUTE_ERROR)
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Simulated metadata failure");
    attributes = NORMAL_ATTRIBUTES;
    return NULL;
}

int __real_renameat2(int source, const char *from, int target, const char *to, unsigned int flags);

int __wrap_renameat2(int source, const char *from, int target, const char *to, unsigned int flags)
{
    if (claim_rename) {
        claim_rename = FALSE;
        /* Another process claims the destination at the last possible moment. */
        int fd = openat(target, to, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        g_assert_cmpint(fd, >=, 0);
        g_assert_cmpint(write(fd, "claimed", 7), ==, 7);
        g_assert_cmpint(close(fd), ==, 0);
    }
    if (unsupported_rename) {
        unsupported_rename = FALSE;
        errno = EOPNOTSUPP;
        return -1;
    }
    return __real_renameat2(source, from, target, to, flags);
}

/* Keep even a regression out of the user's real Trash. */
gboolean __wrap_g_file_trash(GFile *file, GCancellable *cancel, GError **error)
{
    (void) file;
    (void) cancel;
    (void) error;
    trashed++;
    return TRUE;
}

static void setup(Fixture *f, gconstpointer data)
{
    (void) data;
    trashed = 0;
    f->root = g_dir_make_tmp("filemote-selection-XXXXXX", NULL);
    g_assert_nonnull(f->root);
    f->folder = g_file_new_for_path(f->root);
    f->item = g_build_filename(f->root, "item", NULL);
    f->other = g_build_filename(f->root, "other", NULL);
    f->target = g_build_filename(f->root, "target", NULL);
}

static void teardown(Fixture *f, gconstpointer data)
{
    (void) data;
    g_remove(f->item);
    g_remove(f->other);
    g_remove(f->target);
    g_assert_cmpint(g_rmdir(f->root), ==, 0);
    g_free(f->item);
    g_free(f->other);
    g_free(f->target);
    g_free(f->root);
    g_object_unref(f->folder);
}

static void list_optional_error(Fixture *f, gconstpointer data)
{
    (void) data;
    g_assert_true(g_file_set_contents(f->item, "one", -1, NULL));
    g_assert_true(g_file_set_contents(f->other, "two", -1, NULL));
    g_autoptr(GPtrArray) entries = fm_list_files(f->folder, NULL, NULL);
    g_assert_nonnull(entries);
    g_assert_cmpuint(entries->len, ==, 2);

    /* A failure after the first entry must discard the partial listing. */
    fail_read = 2;
    g_assert_null(fm_list_files(f->folder, NULL, NULL));
    g_assert_cmpuint(fail_read, ==, 0);
    g_autoptr(GError) error = NULL;
    fail_read = 2;
    g_assert_null(fm_list_files(f->folder, NULL, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
}

static void copy_optional_error(Fixture *f, gconstpointer data)
{
    (void) data;
    g_autoptr(GFile) source = g_file_new_for_path(f->item);
    g_autoptr(GFile) folder = g_file_new_for_path(f->target);
    g_autofree char *file = g_build_filename(f->item, "leaf", NULL);
    g_autofree char *copy = g_build_filename(f->target, "item", NULL);
    g_autofree char *leaf = g_build_filename(copy, "leaf", NULL);
    g_assert_true(g_file_make_directory(source, NULL, NULL));
    g_assert_true(g_file_make_directory(folder, NULL, NULL));
    g_assert_true(g_file_set_contents(file, "contents", -1, NULL));

    /* One entry then EOF in each pass. Replace EOF with a read error while
     * copying, enumerating the staged tree and rechecking the source. */
    const struct { guint read; int code; } cases[] = {
        { 2, G_IO_ERROR_FAILED }, { 4, G_IO_ERROR_FAILED }, { 6, G_IO_ERROR_FAILED },
        { 0, G_IO_ERROR_PERMISSION_DENIED }
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        for (guint report = 0; report < 2; report++) {
            fail_read = cases[i].read;
            if (!fail_read)
                attributes = ATTRIBUTE_ERROR;
            g_autoptr(GError) error = NULL;
            FmTransferOutcome result = fm_transfer_file(source, folder, FM_TRANSFER_COPY,
                NULL, NULL, NULL, report ? &error : NULL);
            g_assert_cmpint(result, ==, FM_TRANSFER_FAILED);
            g_assert_cmpuint(fail_read, ==, 0);
            g_assert_cmpint(attributes, ==, NORMAL_ATTRIBUTES);
            if (report)
                g_assert_error(error, G_IO_ERROR, cases[i].code);
            g_autoptr(GDir) target = g_dir_open(f->target, 0, NULL);
            g_assert_nonnull(target);
            g_assert_null(g_dir_read_name(target));
        }
    }
    attributes = NO_ATTRIBUTES;
    g_assert_cmpint(fm_transfer_file(source, folder, FM_TRANSFER_COPY, NULL, NULL, NULL, NULL),
                    ==, FM_TRANSFER_DONE);
    g_assert_cmpint(attributes, ==, NORMAL_ATTRIBUTES);
    g_autofree char *contents = NULL;
    g_assert_true(g_file_get_contents(leaf, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "contents");
    g_assert_cmpint(g_remove(leaf), ==, 0);
    g_assert_cmpint(g_rmdir(copy), ==, 0);
    g_assert_cmpint(g_remove(file), ==, 0);
}

static GFileInfo *row(Fixture *f, const char *name)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) files = fm_list_files(f->folder, NULL, &error);
    g_assert_no_error(error);
    for (guint i = 0; i < files->len; i++) {
        GFileInfo *info = g_ptr_array_index(files, i);
        if (g_str_equal(g_file_info_get_name(info), name))
            return g_object_ref(info);
    }
    g_assert_not_reached();
}

static GFile *select_file(Fixture *f, const char *name)
{
    g_autoptr(GFileInfo) info = row(f, name);
    return fm_selected_file(f->folder, fm_entry_info(info));
}

static FmOperationResult *run_operation(Fixture *f, FmOperationKind kind, GFile *file, GFile *second)
{
    g_autoptr(GPtrArray) files = g_ptr_array_new();
    g_ptr_array_add(files, file);
    if (second)
        g_ptr_array_add(files, second);
    g_autoptr(GFile) target = g_file_new_for_path(f->target);
    FmOperation operation = { .kind = kind, .folder = target, .name = "other", .files = files };
    g_autoptr(GTask) task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_task_data(task, &operation, NULL);
    g_task_run_in_thread_sync(task, fm_operation_thread);
    return g_task_propagate_pointer(task, NULL);
}

static void operate(Fixture *f, FmOperationKind kind, GFile *file, GFile *second, guint failed)
{
    FmOperationResult *result = run_operation(f, kind, file, second);
    g_assert_cmpuint(result->failed->len, ==, failed);
    g_assert_cmpuint(result->completed, ==, (second ? 2 : 1) - failed);
    if (failed)
        g_assert_nonnull(g_strstr_len(result->message, -1, "select it again"));
    else
        g_assert_null(result->message);
    fm_operation_result_free(result);
}

static void rename_conflict(Fixture *f, gconstpointer data)
{
    (void) data;
    g_assert_true(g_file_set_contents(f->item, "original", -1, NULL));
    g_autoptr(GFile) selected = select_file(f, "item");
    claim_rename = TRUE;
    FmOperationResult *result = run_operation(f, FM_RENAME, selected, NULL);
    g_assert_false(claim_rename);
    g_assert_cmpuint(result->completed, ==, 0);
    g_assert_cmpuint(result->failed->len, ==, 1);
    g_assert_nonnull(result->message);
    fm_operation_result_free(result);

    g_autofree char *original = NULL;
    g_autofree char *claimed = NULL;
    g_assert_true(g_file_get_contents(f->item, &original, NULL, NULL));
    g_assert_true(g_file_get_contents(f->other, &claimed, NULL, NULL));
    g_assert_cmpstr(original, ==, "original");
    g_assert_cmpstr(claimed, ==, "claimed");
}

static void rename_unsupported(Fixture *f, gconstpointer data)
{
    (void) data;
    g_assert_true(g_file_set_contents(f->item, "original", -1, NULL));
    g_autoptr(GFile) selected = select_file(f, "item");
    g_autoptr(GError) error = NULL;
    unsupported_rename = TRUE;
    g_assert_false(fm_rename_selected(selected, "other", &error));
    g_assert_false(unsupported_rename);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    g_assert_true(g_file_test(f->item, G_FILE_TEST_IS_REGULAR));
    g_assert_false(g_file_test(f->other, G_FILE_TEST_EXISTS));
}

static void rename_links(Fixture *f, gconstpointer data)
{
    (void) data;
    g_assert_cmpint(symlink("target", f->item), ==, 0);
    g_assert_cmpint(symlink("missing", f->other), ==, 0);
    g_autoptr(GFile) selected = select_file(f, "item");
    g_autoptr(GError) error = NULL;
    g_assert_false(fm_rename_selected(selected, "other", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS);
    g_autofree char *existing = g_file_read_link(f->other, NULL);
    g_assert_cmpstr(existing, ==, "missing");
    g_assert_cmpint(g_remove(f->other), ==, 0);
    operate(f, FM_RENAME, selected, NULL, 0);
    g_autofree char *renamed = g_file_read_link(f->other, NULL);
    g_assert_cmpstr(renamed, ==, "target");
    g_assert_false(g_file_test(f->item, G_FILE_TEST_IS_SYMLINK));
}

static void rename_directory(Fixture *f, gconstpointer data)
{
    (void) data;
    g_assert_cmpint(g_mkdir(f->item, 0700), ==, 0);
    g_autoptr(GFile) selected = select_file(f, "item");
    const char *invalid[] = { "", ".", "..", "item/child" };
    for (guint i = 0; i < G_N_ELEMENTS(invalid); i++) {
        g_autoptr(GError) error = NULL;
        g_assert_false(fm_rename_selected(selected, invalid[i], &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME);
    }
    g_assert_true(fm_rename_selected(selected, "item", NULL));
    g_assert_true(fm_rename_selected(selected, "Café", NULL));
    g_autoptr(GFile) renamed = g_file_get_child_for_display_name(f->folder, "Café", NULL);
    g_assert_false(g_file_test(f->item, G_FILE_TEST_EXISTS));
    g_assert_cmpint(g_rmdir(g_file_peek_path(renamed)), ==, 0);
}

static void replace_item(Fixture *f)
{
    struct stat original, replacement;
    g_assert_cmpint(g_stat(f->item, &original), ==, 0);
    g_assert_true(g_file_set_contents(f->other, "text B", -1, NULL));
    struct timespec times[] = { original.st_atim, original.st_mtim };
    g_assert_cmpint(utimensat(AT_FDCWD, f->other, times, 0), ==, 0);
    g_assert_cmpint(g_rename(f->other, f->item), ==, 0);
    g_assert_cmpint(g_stat(f->item, &replacement), ==, 0);
    g_assert_cmpuint(original.st_ino, !=, replacement.st_ino);
}

static void replacement(Fixture *f, gconstpointer data)
{
    FmOperationKind kind = GPOINTER_TO_INT(data);
    g_assert_true(g_file_set_contents(f->item, "text A", -1, NULL));
    g_assert_cmpint(g_mkdir(f->target, 0700), ==, 0);
    g_autoptr(GFile) selected = select_file(f, "item");
    g_assert_true(fm_check_selection(selected, NULL));
    replace_item(f);
    g_autoptr(GFileInfo) fresh = row(f, "item");
    g_assert_false(fm_selection_matches(selected, fresh));
    operate(f, kind, selected, NULL, 1);
    g_assert_cmpuint(trashed, ==, 0);
    g_assert_false(g_file_test(f->other, G_FILE_TEST_EXISTS));
    g_autofree char *contents = NULL;
    g_assert_true(g_file_get_contents(f->item, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "text B");

    /* A new selection and confirmation authorize the replacement. */
    g_autoptr(GFile) confirmed = fm_selected_file(f->folder, fresh);
    operate(f, kind, confirmed, NULL, 0);
    if (kind == FM_TRASH)
        g_assert_cmpuint(trashed, ==, 1);
    else
        g_assert_false(g_file_test(f->item, G_FILE_TEST_EXISTS));
    if (kind == FM_MOVE) {
        g_autofree char *moved = g_build_filename(f->target, "item", NULL);
        g_assert_cmpint(g_remove(moved), ==, 0);
    }
}

static void link_identity(Fixture *f, gconstpointer data)
{
    (void) data;
    g_assert_cmpint(g_mkdir(f->target, 0700), ==, 0);
    g_assert_cmpint(symlink("target", f->item), ==, 0);
    g_autoptr(GFileInfo) display = row(f, "item");
    g_assert_cmpint(g_file_info_get_file_type(display), ==, G_FILE_TYPE_DIRECTORY);
    g_autoptr(GFile) selected = select_file(f, "item");
    g_assert_true(fm_check_selection(selected, NULL));
    g_assert_cmpint(symlink("target", f->other), ==, 0);
    g_assert_cmpint(g_rename(f->other, f->item), ==, 0);
    operate(f, FM_DELETE, selected, NULL, 1);
    g_assert_true(g_file_test(f->item, G_FILE_TEST_IS_SYMLINK));
    g_autoptr(GFile) fresh = select_file(f, "item");
    operate(f, FM_DELETE, fresh, NULL, 0);
    g_assert_true(g_file_test(f->target, G_FILE_TEST_IS_DIR));
}

static void directory_replacement(Fixture *f, gconstpointer data)
{
    (void) data;
    g_assert_cmpint(g_mkdir(f->item, 0700), ==, 0);
    g_autoptr(GFile) selected = select_file(f, "item");
    g_assert_cmpint(g_rename(f->item, f->other), ==, 0);
    g_assert_cmpint(g_mkdir(f->item, 0700), ==, 0);
    g_autofree char *child = g_build_filename(f->item, "keep", NULL);
    g_assert_true(g_file_set_contents(child, "preserve", -1, NULL));
    operate(f, FM_DELETE, selected, NULL, 1);
    g_assert_cmpint(g_remove(child), ==, 0);
}

static void change_metadata(Fixture *f, gconstpointer data)
{
    (void) data;
    g_assert_true(g_file_set_contents(f->item, "text A", -1, NULL));
    g_autoptr(GFile) selected = select_file(f, "item");
    g_autoptr(GFileInfo) current = row(f, "item");
    g_assert_true(fm_selection_matches(selected, current));
    guint64 changed = g_file_info_get_attribute_uint64(current, G_FILE_ATTRIBUTE_TIME_CHANGED);
    g_file_info_set_attribute_uint64(current, G_FILE_ATTRIBUTE_TIME_CHANGED, changed + 1);
    g_assert_false(fm_selection_matches(selected, current));
    g_file_info_set_attribute_uint64(current, G_FILE_ATTRIBUTE_TIME_CHANGED, changed);
    g_file_info_remove_attribute(current, G_FILE_ATTRIBUTE_UNIX_INODE);
    g_assert_false(fm_selection_matches(selected, current));

    /* A bare pathname must not be sufficient for a confirmed deletion. */
    g_autoptr(GFile) bare = g_file_new_for_path(f->item);
    operate(f, FM_DELETE, bare, NULL, 1);
    g_assert_true(g_file_test(f->item, G_FILE_TEST_EXISTS));
}

static void batch(Fixture *f, gconstpointer data)
{
    gboolean replace = GPOINTER_TO_INT(data);
    g_assert_true(g_file_set_contents(f->item, "text A", -1, NULL));
    if (replace)
        g_assert_true(g_file_set_contents(f->target, "another", -1, NULL));
    else
        g_assert_cmpint(link(f->item, f->target), ==, 0);
    g_autoptr(GFile) first = select_file(f, "target");
    g_autoptr(GFile) second = select_file(f, "item");
    if (replace)
        replace_item(f);
    operate(f, FM_DELETE, first, second, replace ? 1 : 0);
    g_assert_false(g_file_test(f->target, G_FILE_TEST_EXISTS));
    g_assert_cmpint(g_file_test(f->item, G_FILE_TEST_EXISTS), ==, replace);
}

static void extraction_batch(Fixture *f, gconstpointer data)
{
    (void) data;
    g_assert_true(g_file_set_contents(f->item, "data", -1, NULL));
    g_autoptr(GPtrArray) input = g_ptr_array_new_with_free_func(g_object_unref);
    g_ptr_array_add(input, select_file(f, "item"));
    g_autoptr(GPtrArray) archives = g_ptr_array_new_with_free_func(g_object_unref);
    const char *names[] = { "first.zip", "second.zip" };
    g_autoptr(GError) error = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        g_assert_cmpint(fm_archive_compress(input, f->folder, names[i], FM_ARCHIVE_ZIP, NULL, NULL, NULL, &error),
                        ==, FM_TRANSFER_DONE);
        g_assert_no_error(error);
        g_ptr_array_add(archives, g_file_get_child(f->folder, names[i]));
    }
    FmOperation operation = { .kind = FM_EXTRACT, .folder = f->folder, .files = archives,
                              .extraction.output_bytes = FM_EXTRACT_BYTE_LIMIT - 4 };
    g_autoptr(GTask) task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_task_data(task, &operation, NULL);
    g_task_run_in_thread_sync(task, fm_operation_thread);
    FmOperationResult *result = g_task_propagate_pointer(task, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(result->completed, ==, 1);
    g_assert_cmpuint(result->failed->len, ==, 1);
    g_assert_true(g_file_equal(g_ptr_array_index(result->failed, 0), g_ptr_array_index(archives, 1)));
    fm_operation_result_free(result);
    g_autoptr(GFile) first = g_file_get_child(f->folder, "first");
    g_autoptr(GFile) item = g_file_get_child(first, "item");
    g_assert_true(g_file_delete(item, NULL, NULL));
    g_assert_true(g_file_delete(first, NULL, NULL));
    for (guint i = 0; i < archives->len; i++)
        g_assert_true(g_file_delete(g_ptr_array_index(archives, i), NULL, NULL));
}

static FmPreview *preview(GFile *file, FmPreviewKind kind, gboolean hidden)
{
    FmPreviewOptions options = { .kind = kind, .show_hidden = hidden };
    g_autoptr(GTask) task = g_task_new(file, NULL, NULL, NULL);
    g_task_set_task_data(task, &options, NULL);
    g_task_run_in_thread_sync(task, fm_preview_thread);
    g_autoptr(GError) error = NULL;
    FmPreview *preview = g_task_propagate_pointer(task, &error);
    g_assert_no_error(error);
    return preview;
}

static FmPreview *preview_folder(Fixture *f, gboolean hidden)
{
    return preview(f->folder, FM_PREVIEW_FOLDER, hidden);
}

static void text_preview(Fixture *f, gconstpointer data)
{
    (void) data;
    g_autoptr(GFile) file = g_file_get_child(f->folder, "sample.txt");
    const gsize limit = 32 * 1024;
    g_autofree char *text = g_strnfill(limit + 1, 'a');
    const gsize sizes[] = { 0, limit, limit + 1 };
    for (guint i = 0; i < G_N_ELEMENTS(sizes); i++) {
        g_assert_true(g_file_set_contents(g_file_peek_path(file), text, sizes[i], NULL));
        FmPreview *result = preview(file, FM_PREVIEW_FILE, FALSE);
        g_assert_nonnull(result->text);
        g_assert_cmpuint(strlen(result->text), ==, MIN(limit, sizes[i]));
        g_assert_cmpint(result->truncated, ==, sizes[i] > limit);
        fm_preview_free(result);
    }
    memcpy(text + limit - 1, "é", 2);
    g_assert_true(g_file_set_contents(g_file_peek_path(file), text, limit + 1, NULL));
    FmPreview *result = preview(file, FM_PREVIEW_FILE, FALSE);
    g_assert_true(result->truncated);
    g_assert_true(g_utf8_validate(result->text, -1, NULL));
    g_assert_true(g_str_has_suffix(result->text, "\uFFFD"));
    fm_preview_free(result);
    g_assert_true(g_file_set_contents(g_file_peek_path(file), "ab\0cd", 5, NULL));
    result = preview(file, FM_PREVIEW_FILE, FALSE);
    g_assert_null(result->text);
    fm_preview_free(result);
    g_assert_true(g_file_delete(file, NULL, NULL));
}

static void valid_names(void)
{
    const char *invalid[] = { NULL, "", ".", "..", "../item", "/abs", "sub/file", "dir/" };
    for (guint i = 0; i < G_N_ELEMENTS(invalid); i++)
        g_assert_false(fm_valid_name(invalid[i]));
    g_assert_true(fm_valid_name(".hidden"));
    g_assert_true(fm_valid_name("Résumé 2.txt"));
}

static void folder_preview_limit(Fixture *f, gconstpointer data)
{
    (void) data;
    g_assert_cmpint(g_mkdir(f->target, 0700), ==, 0);
    g_assert_cmpint(symlink("target", f->item), ==, 0);
    g_autofree char *hidden = g_build_filename(f->root, ".hidden", NULL);
    g_assert_true(g_file_set_contents(hidden, "", 0, NULL));
    FmPreview *preview = preview_folder(f, FALSE);
    g_assert_cmpuint(preview->paths->len, ==, 2);
    g_assert_cmpstr(g_ptr_array_index(preview->paths, 0), ==, "item/");
    g_assert_cmpstr(g_ptr_array_index(preview->paths, 1), ==, "target/");
    fm_preview_free(preview);

    for (guint i = 2; i < FM_PREVIEW_LIMIT; i++) {
        g_autofree char *name = g_strdup_printf("%s/file%u", f->root, i);
        g_assert_cmpint(link(hidden, name), ==, 0);
    }
    preview = preview_folder(f, FALSE);
    g_assert_cmpuint(preview->paths->len, ==, FM_PREVIEW_LIMIT);
    g_assert_false(preview->truncated);
    fm_preview_free(preview);
    preview = preview_folder(f, TRUE);
    g_assert_true(preview->truncated);
    g_assert_cmpuint(preview->paths->len, ==, FM_PREVIEW_LIMIT);
    fm_preview_free(preview);
    g_assert_cmpint(g_remove(hidden), ==, 0);
    for (guint i = 2; i < FM_PREVIEW_LIMIT; i++) {
        g_autofree char *name = g_strdup_printf("%s/file%u", f->root, i);
        g_assert_cmpint(g_remove(name), ==, 0);
    }
}

static void backend_identity(void)
{
    g_autoptr(GFile) folder = g_file_new_for_uri("resource:///folder");
    g_autoptr(GFileInfo) info = g_file_info_new();
    g_file_info_set_name(info, "item");
    g_file_info_set_file_type(info, G_FILE_TYPE_REGULAR);
    g_file_info_set_size(info, 100);
    g_autoptr(GFile) unknown = fm_selected_file(folder, info);
    g_assert_false(fm_selection_matches(unknown, info));
    g_autoptr(GFileInfo) version = g_file_info_dup(info);
    g_file_info_set_attribute_string(version, G_FILE_ATTRIBUTE_ETAG_VALUE, "version-1");
    g_autoptr(GFile) selected = fm_selected_file(folder, version);
    g_autoptr(GFileInfo) current = g_file_info_dup(version);
    g_assert_true(fm_selection_matches(selected, current));
    g_file_info_set_attribute_string(current, G_FILE_ATTRIBUTE_ETAG_VALUE, "version-2");
    g_assert_false(fm_selection_matches(selected, current));
}

static void filename_matching(void)
{
    const struct {
        const char *name, *query;
        gboolean expected;
    } cases[] = {
        { "", NULL, TRUE },
        { "file", "", TRUE },
        { "", " \t", TRUE },
        { "a", "a\u2003", TRUE },
        { "résumé", "resume", FALSE },
        { "Cafe\u0301", "CAFÉ", TRUE },
        { "Straße", "SS", TRUE },
        { "東京旅行", "東 行", TRUE },
        { "abc", "ca", FALSE },
        { "ana", "aaa", FALSE },
        { "Open Home", "oh", TRUE }
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autofree char *name = fm_fold_text(cases[i].name);
        g_autofree char *query = cases[i].query ? fm_fold_text(cases[i].query) : NULL;
        g_assert_cmpint(fm_matches_folded(name, query), ==, cases[i].expected);
        g_assert_cmpint(fm_matches(cases[i].name, query), ==, cases[i].expected);
    }
}

static void affected_folders(void)
{
    g_autoptr(GFile) left = g_file_new_for_path("/left");
    g_autoptr(GFile) other = g_file_new_for_path("/other");
    g_autoptr(GFile) target = g_file_new_for_path("/target");
    g_autoptr(GFile) trash = g_file_new_for_uri("trash:///");
    g_autoptr(GFile) nested = g_file_new_for_path("/left/item/nested");
    g_autoptr(GFile) sibling = g_file_new_for_path("/left/item-other");
    g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_object_unref);
    g_ptr_array_add(files, g_file_get_child(left, "item"));
    g_ptr_array_add(files, g_file_get_child(other, "second"));
    FmOperation op = { .files = files };
    const FmOperationKind writes[] = { FM_COPY, FM_COPY_OR_DUPLICATE, FM_COMPRESS, FM_EXTRACT,
                                       FM_NEW_FILE, FM_NEW_FOLDER, FM_MOVE };
    for (guint i = 0; i < G_N_ELEMENTS(writes); i++) {
        op.kind = writes[i];
        op.folder = target;
        g_assert_true(fm_operation_affects_folder(&op, target));
        g_assert_cmpint(fm_operation_affects_folder(&op, left), ==, op.kind == FM_MOVE);
        g_assert_false(fm_operation_affects_folder(&op, sibling));
    }
    const FmOperationKind removals[] = { FM_RENAME, FM_MOVE, FM_TRASH, FM_DELETE };
    for (guint i = 0; i < G_N_ELEMENTS(removals); i++) {
        op.kind = removals[i];
        op.folder = NULL;
        g_assert_true(fm_operation_affects_folder(&op, left));
        g_assert_true(fm_operation_affects_folder(&op, other));
        g_assert_true(fm_operation_affects_folder(&op, g_ptr_array_index(files, 0)));
        g_assert_true(fm_operation_affects_folder(&op, nested));
        g_assert_false(fm_operation_affects_folder(&op, sibling));
        g_assert_cmpint(fm_operation_affects_folder(&op, trash), ==, op.kind == FM_TRASH);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add("/files/list-optional-error", Fixture, NULL, setup, list_optional_error, teardown);
    g_test_add("/files/copy-optional-error", Fixture, NULL, setup, copy_optional_error, teardown);
    g_test_add("/files/folder-preview-limit", Fixture, NULL, setup, folder_preview_limit, teardown);
    g_test_add("/files/extraction-batch", Fixture, NULL, setup, extraction_batch, teardown);
    g_test_add("/files/rename-late-conflict", Fixture, NULL, setup, rename_conflict, teardown);
    g_test_add("/files/rename-unsupported", Fixture, NULL, setup, rename_unsupported, teardown);
    g_test_add("/files/rename-links", Fixture, NULL, setup, rename_links, teardown);
    g_test_add("/files/rename-directory", Fixture, NULL, setup, rename_directory, teardown);
    g_test_add("/files/rename-replacement", Fixture, GINT_TO_POINTER(FM_RENAME), setup, replacement, teardown);
    g_test_add("/files/trash-replacement", Fixture, GINT_TO_POINTER(FM_TRASH), setup, replacement, teardown);
    g_test_add("/files/delete-replacement", Fixture, GINT_TO_POINTER(FM_DELETE), setup, replacement, teardown);
    g_test_add("/files/move-replacement", Fixture, GINT_TO_POINTER(FM_MOVE), setup, replacement, teardown);
    g_test_add("/files/link-identity", Fixture, NULL, setup, link_identity, teardown);
    g_test_add("/files/directory-replacement", Fixture, NULL, setup, directory_replacement, teardown);
    g_test_add("/files/change-metadata", Fixture, NULL, setup, change_metadata, teardown);
    g_test_add("/files/batch-replacement", Fixture, GINT_TO_POINTER(TRUE), setup, batch, teardown);
    g_test_add("/files/batch-hard-links", Fixture, NULL, setup, batch, teardown);
    g_test_add_func("/files/affected-folders", affected_folders);
    g_test_add_func("/files/backend-identity", backend_identity);
    g_test_add_func("/files/filename-matching", filename_matching);
    g_test_add_func("/files/valid-names", valid_names);
    g_test_add("/files/text-preview", Fixture, NULL, setup, text_preview, teardown);
    return g_test_run();
}
