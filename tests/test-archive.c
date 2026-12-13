#define _GNU_SOURCE
#include "archive-ops.h"

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <glib/gstdio.h>
#include <locale.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <zlib.h>

typedef struct {
    char *root, *destination;
    GFile *folder;
    GCancellable *cancel;
} Fixture;

static guint available_blocks;

int __real_fstatvfs(int fd, struct statvfs *space);
int __wrap_fstatvfs(int fd, struct statvfs *space)
{
    if (!available_blocks)
        return __real_fstatvfs(fd, space);
    *space = (struct statvfs) { .f_frsize = 4096, .f_blocks = 100, .f_bavail = available_blocks };
    return 0;
}

static void remove_tree(const char *path)
{
    if (!g_file_test(path, G_FILE_TEST_IS_SYMLINK) && g_file_test(path, G_FILE_TEST_IS_DIR)) {
        g_autoptr(GDir) children = g_dir_open(path, 0, NULL);
        const char *name;
        while ((name = g_dir_read_name(children))) {
            g_autofree char *child = g_build_filename(path, name, NULL);
            remove_tree(child);
        }
    }
    g_assert_cmpint(g_remove(path), ==, 0);
}

static void setup(Fixture *fixture, gconstpointer data)
{
    (void) data;
    fixture->root = g_dir_make_tmp("filemote-archive-test-XXXXXX", NULL);
    g_assert_nonnull(fixture->root);
    fixture->destination = g_build_filename(fixture->root, "output", NULL);
    g_assert_cmpint(g_mkdir(fixture->destination, 0700), ==, 0);
    fixture->folder = g_file_new_for_path(fixture->destination);
    fixture->cancel = g_cancellable_new();
}

static void no_staging(Fixture *fixture)
{
    g_autoptr(GDir) children = g_dir_open(fixture->destination, 0, NULL);
    g_assert_nonnull(children);
    const char *name;
    while ((name = g_dir_read_name(children)))
        g_assert_false(g_str_has_prefix(name, ".filemote-archive-"));
}

static void teardown(Fixture *fixture, gconstpointer data)
{
    (void) data;
    no_staging(fixture);
    remove_tree(fixture->root);
    g_object_unref(fixture->folder);
    g_object_unref(fixture->cancel);
    g_free(fixture->destination);
    g_free(fixture->root);
}

static void put(const char *path, const void *bytes, gssize count)
{
    g_autoptr(GError) error = NULL;
    g_assert_true(g_file_set_contents(path, bytes, count, &error));
    g_assert_no_error(error);
}

static void contents(const char *path, const void *expected, gsize count)
{
    g_autofree char *bytes = NULL;
    gsize length;
    g_assert_true(g_file_get_contents(path, &bytes, &length, NULL));
    g_assert_cmpmem(bytes, length, expected, count);
}

static FmTransferOutcome extract(Fixture *fixture, const char *path, FmTransferProgress progress,
                                gpointer data, GError **error)
{
    g_autoptr(GFile) archive = g_file_new_for_path(path);
    return fm_archive_extract(archive, fixture->folder, NULL, fixture->cancel, progress, data, error);
}

static void round_trip(Fixture *fixture, gconstpointer data)
{
    FmArchiveFormat format = GPOINTER_TO_INT(data);
    g_autofree char *source = g_build_filename(fixture->root, "project.v1", NULL);
    g_autofree char *empty = g_build_filename(source, "empty", NULL);
    g_autofree char *payload_path = g_build_filename(source, "résumé.dat", NULL);
    g_autofree char *link_path = g_build_filename(source, "link", NULL);
    g_autofree char *second = g_build_filename(fixture->root, "readme", NULL);
    g_assert_cmpint(g_mkdir(source, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(empty, 0700), ==, 0);
    g_assert_cmpint(symlink("résumé.dat", link_path), ==, 0);
    guint8 payload[200000];
    for (guint i = 0; i < sizeof payload; i++)
        payload[i] = i % 251;
    put(payload_path, payload, sizeof payload);
    put(second, "notes\n", -1);

    g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_object_unref);
    g_ptr_array_add(files, g_file_new_for_path(source));
    g_ptr_array_add(files, g_file_new_for_path(second));
    g_autofree char *name = g_strconcat("backup", fm_archive_extension(format), NULL);
    g_autoptr(GError) error = NULL;
    FmTransferOutcome compressed = fm_archive_compress(files, fixture->folder, name, format, fixture->cancel,
                                                       NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpint(compressed, ==, FM_TRANSFER_DONE);
    contents(payload_path, payload, sizeof payload);

    g_autofree char *archive = g_build_filename(fixture->destination, name, NULL);
    g_autoptr(GFile) archive_file = g_file_new_for_path(archive);
    gboolean truncated;
    g_autoptr(GPtrArray) paths = fm_archive_list_paths(archive_file, fixture->cancel, &truncated, &error);
    g_assert_no_error(error);
    g_assert_false(truncated);
    g_assert_cmpuint(paths->len, ==, 5);
    const char *expected[] = { "project.v1/", "project.v1/empty/", "project.v1/link", "project.v1/résumé.dat", "readme" };
    for (guint i = 0; i < G_N_ELEMENTS(expected); i++)
        g_assert_true(g_ptr_array_find_with_equal_func(paths, expected[i], g_str_equal, NULL));
    g_autofree char *output = g_build_filename(fixture->destination, "backup", NULL);
    g_assert_false(g_file_test(output, G_FILE_TEST_EXISTS));

    g_assert_cmpint(extract(fixture, archive, NULL, NULL, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    g_autofree char *restored = g_build_filename(fixture->destination, "backup", "project.v1", "résumé.dat", NULL);
    g_autofree char *restored_empty = g_build_filename(fixture->destination, "backup", "project.v1", "empty", NULL);
    g_autofree char *restored_link = g_build_filename(fixture->destination, "backup", "project.v1", "link", NULL);
    g_autofree char *restored_notes = g_build_filename(fixture->destination, "backup", "readme", NULL);
    contents(restored, payload, sizeof payload);
    contents(restored_notes, "notes\n", 6);
    g_assert_true(g_file_test(restored_empty, G_FILE_TEST_IS_DIR));
    g_autofree char *target = g_file_read_link(restored_link, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(target, ==, "résumé.dat");
    g_assert_true(g_file_test(archive, G_FILE_TEST_IS_REGULAR));
}

typedef struct {
    const char *path, *bytes, *link;
} Member;

static void fixture_archive(const char *path, int filter, gboolean sevenzip, gboolean zip, const Member *members)
{
    struct archive *writer = archive_write_new();
    g_assert_nonnull(writer);
    int status = sevenzip ? archive_write_set_format_7zip(writer) : zip ? archive_write_set_format_zip(writer) :
        archive_write_set_format_pax_restricted(writer);
    g_assert_cmpint(status, ==, ARCHIVE_OK);
    g_assert_cmpint(archive_write_set_bytes_in_last_block(writer, 1), ==, ARCHIVE_OK);
    g_assert_cmpint(archive_write_add_filter(writer, filter), ==, ARCHIVE_OK);
    g_assert_cmpint(archive_write_open_filename(writer, path), ==, ARCHIVE_OK);
    for (guint i = 0; members[i].path; i++) {
        const Member *member = &members[i];
        struct archive_entry *entry = archive_entry_new();
        archive_entry_set_pathname(entry, member->path);
        archive_entry_set_mode(entry, member->link ? AE_IFLNK | 0777 : AE_IFREG | 0644);
        archive_entry_set_size(entry, member->bytes ? strlen(member->bytes) : 0);
        if (member->link)
            archive_entry_set_symlink(entry, member->link);
        g_assert_cmpint(archive_write_header(writer, entry), ==, ARCHIVE_OK);
        if (member->bytes)
            g_assert_cmpint(archive_write_data(writer, member->bytes, strlen(member->bytes)), ==, strlen(member->bytes));
        archive_entry_free(entry);
    }
    g_assert_cmpint(archive_write_close(writer), ==, ARCHIVE_OK);
    g_assert_cmpint(archive_write_free(writer), ==, ARCHIVE_OK);
}

static void extra_format(Fixture *fixture, gconstpointer data)
{
    int filter = GPOINTER_TO_INT(data);
    const char *name = filter == ARCHIVE_FILTER_XZ ? "pack.tar.xz" :
        filter == ARCHIVE_FILTER_ZSTD ? "pack.tar.zst" : "pack.7z";
    g_autofree char *path = g_build_filename(fixture->root, name, NULL);
    const Member members[] = { { "subtree/item.txt", "data", NULL }, { 0 } };
    fixture_archive(path, filter, filter == ARCHIVE_FILTER_NONE, FALSE, members);
    g_autoptr(GError) error = NULL;
    g_autoptr(GFile) archive_file = g_file_new_for_path(path);
    gboolean truncated;
    g_autoptr(GPtrArray) paths = fm_archive_list_paths(archive_file, fixture->cancel, &truncated, &error);
    g_assert_no_error(error);
    g_assert_false(truncated);
    g_assert_cmpuint(paths->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(paths, 0), ==, "subtree/item.txt");

    g_assert_cmpint(extract(fixture, path, NULL, NULL, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    g_autofree char *file = g_build_filename(fixture->destination, "pack", "subtree", "item.txt", NULL);
    contents(file, "data", 4);
}

static void gzip_members(Fixture *fixture, gconstpointer data)
{
    (void) data;
    g_autofree char *path = g_build_filename(fixture->root, "notes.txt.gz", NULL);
    gzFile writer = gzopen(path, "wb");
    g_assert_nonnull(writer);
    g_assert_cmpint(gzwrite(writer, "one\n", 4), ==, 4);
    g_assert_cmpint(gzclose(writer), ==, Z_OK);
    writer = gzopen(path, "ab");
    g_assert_nonnull(writer);
    g_assert_cmpint(gzwrite(writer, "two\n", 4), ==, 4);
    g_assert_cmpint(gzclose(writer), ==, Z_OK);
    g_autoptr(GError) error = NULL;
    g_autoptr(GFile) archive_file = g_file_new_for_path(path);
    gboolean truncated;
    g_autoptr(GPtrArray) paths = fm_archive_list_paths(archive_file, fixture->cancel, &truncated, &error);
    g_assert_no_error(error);
    g_assert_false(truncated);
    g_assert_cmpuint(paths->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(paths, 0), ==, "notes.txt");

    g_assert_cmpint(extract(fixture, path, NULL, NULL, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    g_autofree char *file = g_build_filename(fixture->destination, "notes.txt", NULL);
    contents(file, "one\ntwo\n", 8);
    g_assert_cmpint(extract(fixture, path, NULL, NULL, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    contents(file, "one\ntwo\n", 8);
    g_autofree char *numbered = g_build_filename(fixture->destination, "notes (2).txt", NULL);
    contents(numbered, "one\ntwo\n", 8);
}

static void check_empty_archive(Fixture *fixture, const char *path)
{
    g_autoptr(GFile) file = g_file_new_for_path(path);
    g_autoptr(GError) error = NULL;
    gboolean truncated;
    g_autoptr(GPtrArray) paths = fm_archive_list_paths(file, fixture->cancel, &truncated, &error);
    g_assert_no_error(error);
    g_assert_false(truncated);
    g_assert_cmpuint(paths->len, ==, 0);

    FmTransferOutcome outcome = extract(fixture, path, NULL, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpint(outcome, ==, FM_TRANSFER_DONE);
    g_autofree char *output = g_build_filename(fixture->destination, "empty", NULL);
    g_autoptr(GDir) directory = g_dir_open(output, 0, &error);
    g_assert_no_error(error);
    g_assert_null(g_dir_read_name(directory));

    g_cancellable_cancel(fixture->cancel);
    g_assert_null(fm_archive_list_paths(file, fixture->cancel, &truncated, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

static void list_empty_and_cancelled(Fixture *fixture, gconstpointer data)
{
    gboolean zip = GPOINTER_TO_INT(data);
    g_autofree char *path = g_build_filename(fixture->root, zip ? "empty.zip" : "empty.tar", NULL);
    const Member members[] = { { 0 } };
    fixture_archive(path, ARCHIVE_FILTER_NONE, FALSE, zip, members);
    check_empty_archive(fixture, path);
}

static void empty_zip_comment(Fixture *fixture, gconstpointer data)
{
    gboolean truncated = GPOINTER_TO_INT(data);
    /* End of central directory with a three-byte archive comment. */
    const guint8 record[] = { 'P', 'K', 5, 6, [20] = 3, [22] = 'z', 'i', 'p' };
    gsize length = sizeof record - (truncated ? 1 : 0);
    g_autofree char *path = g_build_filename(fixture->root, "empty.zip", NULL);
    put(path, record, length);
    if (truncated) {
        g_autoptr(GError) error = NULL;
        g_assert_cmpint(extract(fixture, path, NULL, NULL, &error), ==, FM_TRANSFER_FAILED);
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
        g_autofree char *output = g_build_filename(fixture->destination, "empty", NULL);
        g_assert_false(g_file_test(output, G_FILE_TEST_EXISTS));
    } else {
        check_empty_archive(fixture, path);
    }
    contents(path, record, length);
}

static void preview_limit(Fixture *fixture, gconstpointer data)
{
    gboolean long_names = GPOINTER_TO_INT(data);
    g_autofree char *name = g_strnfill(long_names ? 2048 : 8, 'a');
    g_autofree char *path = g_build_filename(fixture->root, "many.tar", NULL);
    g_autofree Member *members = g_new0(Member, FM_PREVIEW_LIMIT + 2);
    for (guint i = 0; i < FM_PREVIEW_LIMIT; i++)
        members[i].path = name;
    g_autoptr(GFile) file = g_file_new_for_path(path);
    for (guint extra = 0; extra < 2; extra++) {
        if (extra)
            members[FM_PREVIEW_LIMIT].path = name;
        fixture_archive(path, ARCHIVE_FILTER_NONE, FALSE, FALSE, members);
        gboolean truncated;
        g_autoptr(GError) error = NULL;
        g_autoptr(GPtrArray) paths = fm_archive_list_paths(file, fixture->cancel, &truncated, &error);
        g_assert_no_error(error);
        g_assert_cmpuint(paths->len, ==, long_names ? FM_PREVIEW_NAME_BYTES / strlen(name) : FM_PREVIEW_LIMIT);
        g_assert_cmpint(truncated, ==, (long_names || extra));
    }
}

static void compressed_preview_limit(Fixture *fixture, gconstpointer data)
{
    (void) data;
    g_autofree char *path = g_build_filename(fixture->root, "large.tar.gz", NULL);
    struct archive *writer = archive_write_new();
    g_assert_cmpint(archive_write_set_format_pax_restricted(writer), ==, ARCHIVE_OK);
    g_assert_cmpint(archive_write_add_filter_gzip(writer), ==, ARCHIVE_OK);
    g_assert_cmpint(archive_write_open_filename(writer, path), ==, ARCHIVE_OK);
    struct archive_entry *entry = archive_entry_new();
    archive_entry_set_mode(entry, AE_IFREG | 0644);
    archive_entry_set_pathname(entry, "large");
    archive_entry_set_size(entry, 64 * 1024 * 1024 + 1);
    g_assert_cmpint(archive_write_header(writer, entry), ==, ARCHIVE_OK);
    /* The writer pads unwritten file data with zeros. */
    g_assert_cmpint(archive_write_finish_entry(writer), ==, ARCHIVE_OK);
    archive_entry_set_pathname(entry, "next");
    archive_entry_set_size(entry, 0);
    g_assert_cmpint(archive_write_header(writer, entry), ==, ARCHIVE_OK);
    archive_entry_free(entry);
    g_assert_cmpint(archive_write_close(writer), ==, ARCHIVE_OK);
    g_assert_cmpint(archive_write_free(writer), ==, ARCHIVE_OK);
    g_autoptr(GFile) file = g_file_new_for_path(path);
    g_autoptr(GError) error = NULL;
    gboolean truncated;
    g_autoptr(GPtrArray) paths = fm_archive_list_paths(file, fixture->cancel, &truncated, &error);
    g_assert_no_error(error);
    g_assert_true(truncated);
    g_assert_cmpuint(paths->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(paths, 0), ==, "large");
}

static gboolean approve(GFile *file, const char *reason, GCancellable *cancel, gpointer data)
{
    (void) file;
    (void) cancel;
    g_assert_nonnull(reason);
    (*(guint *) data)++;
    return TRUE;
}

typedef enum { SIZE_LIMIT, ENTRY_LIMIT, IMPLICIT_DIR, NO_SPACE, CONTINUE, VERIFY_GZIP, VERIFY_XZ } Limit;

static void extraction_limit(Fixture *fixture, gconstpointer data)
{
    Limit limit = GPOINTER_TO_INT(data);
    const Member members[] = { { "first", "1234", NULL },
                               { limit == IMPLICIT_DIR ? "dir/second" : "second", "5678", NULL }, { 0 } };
    g_autofree char *path = g_build_filename(fixture->root, "many.tar", NULL);
    int filter = limit == VERIFY_GZIP ? ARCHIVE_FILTER_GZIP :
                 limit == VERIFY_XZ ? ARCHIVE_FILTER_XZ : ARCHIVE_FILTER_NONE;
    fixture_archive(path, filter, FALSE, FALSE, members);
    g_autoptr(GFile) archive = g_file_new_for_path(path);
    FmExtractionBudget budget = { 0 };
    guint prompts = 0;
    if (limit == SIZE_LIMIT || limit == CONTINUE)
        budget.output_bytes = FM_EXTRACT_BYTE_LIMIT - 4;
    if (limit == ENTRY_LIMIT || limit == CONTINUE)
        budget.entries = FM_EXTRACT_ENTRY_LIMIT - 1;
    if (limit == IMPLICIT_DIR)
        budget.entries = FM_EXTRACT_ENTRY_LIMIT - 2;
    if (limit == VERIFY_GZIP || limit == VERIFY_XZ)
        budget.verified_bytes = FM_EXTRACT_BYTE_LIMIT - 1;
    if (limit == CONTINUE) {
        budget.confirm = approve;
        budget.data = &prompts;
    }
    if (limit == NO_SPACE) {
        budget.approved = TRUE;
        available_blocks = 1;
    }
    g_autoptr(GError) error = NULL;
    FmTransferOutcome result = fm_archive_extract(archive, fixture->folder, &budget, fixture->cancel, NULL, NULL, &error);
    available_blocks = 0;
    g_autofree char *output = g_build_filename(fixture->destination, "many", NULL);
    if (limit == CONTINUE) {
        g_assert_no_error(error);
        g_assert_cmpint(result, ==, FM_TRANSFER_DONE);
        g_assert_cmpuint(prompts, ==, 1);
        g_assert_cmpuint(budget.output_bytes, ==, FM_EXTRACT_BYTE_LIMIT + 4);
        g_autofree char *second = g_build_filename(output, "second", NULL);
        contents(second, "5678", 4);
    } else {
        g_assert_cmpint(result, ==, FM_TRANSFER_FAILED);
        if (limit == NO_SPACE)
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
        else
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
        if (limit == SIZE_LIMIT)
            g_assert_cmpuint(budget.output_bytes, ==, FM_EXTRACT_BYTE_LIMIT);
        if (limit == ENTRY_LIMIT || limit == IMPLICIT_DIR)
            g_assert_cmpuint(budget.entries, ==, FM_EXTRACT_ENTRY_LIMIT);
        g_assert_false(g_file_test(output, G_FILE_TEST_EXISTS));
    }
}

static void gzip_limit(Fixture *fixture, gconstpointer data)
{
    (void) data;
    g_autofree char *path = g_build_filename(fixture->root, "multi.gz", NULL);
    for (guint i = 0; i < 2; i++) {
        gzFile writer = gzopen(path, "ab");
        g_assert_nonnull(writer);
        g_assert_cmpint(gzwrite(writer, "data", 4), ==, 4);
        g_assert_cmpint(gzclose(writer), ==, Z_OK);
    }
    g_autoptr(GFile) file = g_file_new_for_path(path);
    FmExtractionBudget budget = { .output_bytes = FM_EXTRACT_BYTE_LIMIT - 7 };
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(fm_archive_extract(file, fixture->folder, &budget, fixture->cancel, NULL, NULL, &error),
                    ==, FM_TRANSFER_FAILED);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
    g_assert_cmpuint(budget.entries, ==, 2);
    g_autofree char *output = g_build_filename(fixture->destination, "multi", NULL);
    g_assert_false(g_file_test(output, G_FILE_TEST_EXISTS));
}

static void streaming_space(Fixture *fixture, gconstpointer data)
{
    (void) data;
    g_autofree char *path = g_build_filename(fixture->root, "stream.gz", NULL);
    gzFile writer = gzopen(path, "wb");
    g_assert_nonnull(writer);
    char bytes[8192] = { 0 };
    g_assert_cmpint(gzwrite(writer, bytes, sizeof bytes), ==, sizeof bytes);
    g_assert_cmpint(gzclose(writer), ==, Z_OK);

    /* Enough room to begin, but not for the first decoded block plus the reserve. */
    available_blocks = 2;
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(extract(fixture, path, NULL, NULL, &error), ==, FM_TRANSFER_FAILED);
    available_blocks = 0;
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
    g_autofree char *output = g_build_filename(fixture->destination, "stream", NULL);
    g_assert_false(g_file_test(output, G_FILE_TEST_EXISTS));
}

static void bad_archive(Fixture *fixture, gconstpointer data)
{
    gboolean gzip = GPOINTER_TO_INT(data);
    g_autofree char *path = g_build_filename(fixture->root, gzip ? "bad.tar.gz" : "bad.zip", NULL);
    const Member members[] = { { "item.txt", "data", NULL }, { 0 } };
    fixture_archive(path, gzip ? ARCHIVE_FILTER_GZIP : ARCHIVE_FILTER_NONE, FALSE, !gzip, members);
    g_autofree char *bytes = NULL;
    gsize length;
    g_assert_true(g_file_get_contents(path, &bytes, &length, NULL));
    if (gzip) {
        bytes[length - 8] ^= 1;
        put(path, bytes, length);
    } else {
        put(path, bytes, length - 22);
    }
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(extract(fixture, path, NULL, NULL, &error), ==, FM_TRANSFER_FAILED);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_autofree char *result = g_build_filename(fixture->destination, "bad", NULL);
    g_assert_false(g_file_test(result, G_FILE_TEST_EXISTS));
    contents(path, bytes, gzip ? length : length - 22);
}

static void blocked_member(Fixture *fixture, gconstpointer data)
{
    guint variant = GPOINTER_TO_UINT(data);
    g_autofree char *path = g_build_filename(fixture->root, "guarded.tar", NULL);
    g_autofree char *absolute = g_build_filename(fixture->destination, "guard", NULL);
    put(absolute, "keep", -1);
    const Member rejected[] = {
        { "../guard", "bad", NULL }, { absolute, "bad", NULL },
        { "link", NULL, "../guard" }, { "first.txt", "duplicate", NULL }
    };
    const Member members[] = { { "first.txt", "first", NULL }, rejected[variant], { 0 } };
    fixture_archive(path, ARCHIVE_FILTER_NONE, FALSE, FALSE, members);
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(extract(fixture, path, NULL, NULL, &error), ==, FM_TRANSFER_FAILED);
    g_assert_nonnull(error);
    g_autofree char *result = g_build_filename(fixture->destination, "guarded", NULL);
    g_assert_false(g_file_test(result, G_FILE_TEST_EXISTS));
    contents(absolute, "keep", 4);
}

static void cancel_during_copy(GFile *file, FmTransferPhase phase, goffset current, goffset total, gpointer data)
{
    (void) file;
    (void) total;
    if (phase == FM_TRANSFER_COPYING && current > 0)
        g_cancellable_cancel(data);
}

static void claim_at_publish(GFile *file, FmTransferPhase phase, goffset current, goffset total, gpointer data)
{
    (void) file;
    (void) current;
    (void) total;
    if (phase == FM_TRANSFER_FINISHING)
        put(data, "claimed", -1);
}

static void interrupted(Fixture *fixture, gconstpointer data)
{
    gboolean cancel = GPOINTER_TO_INT(data);
    g_autofree char *file = g_build_filename(fixture->root, "package.zip", NULL);
    g_autofree char *result = g_build_filename(fixture->destination, "package", NULL);
    const Member members[] = { { "data", "payload", NULL }, { 0 } };
    fixture_archive(file, ARCHIVE_FILTER_NONE, FALSE, TRUE, members);
    g_autoptr(GError) error = NULL;
    FmTransferProgress cb = cancel ? cancel_during_copy : claim_at_publish;
    gpointer cb_data = cancel ? (gpointer) fixture->cancel : result;
    FmTransferOutcome extracted = extract(fixture, file, cb, cb_data, &error);
    if (cancel) {
        g_assert_cmpint(extracted, ==, FM_TRANSFER_FAILED);
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_false(g_file_test(result, G_FILE_TEST_EXISTS));
    } else {
        g_assert_cmpint(extracted, ==, FM_TRANSFER_DONE);
        g_assert_no_error(error);
        contents(result, "claimed", 7);
        g_autofree char *numbered = g_build_filename(fixture->destination, "package (2)", "data", NULL);
        contents(numbered, "payload", 7);
    }
    g_assert_true(g_file_test(file, G_FILE_TEST_IS_REGULAR));
}

int main(int argc, char **argv)
{
    setlocale(LC_CTYPE, "C.UTF-8");
    g_test_init(&argc, &argv, NULL);
    g_test_add("/archive/preview-limit", Fixture, NULL, setup, preview_limit, teardown);
    g_test_add("/archive/preview-compressed-limit", Fixture, NULL, setup, compressed_preview_limit, teardown);
    g_test_add("/archive/preview-name-bytes", Fixture, GINT_TO_POINTER(TRUE), setup, preview_limit, teardown);
    g_test_add("/archive/output-limit", Fixture, GINT_TO_POINTER(SIZE_LIMIT), setup, extraction_limit, teardown);
    g_test_add("/archive/entry-limit", Fixture, GINT_TO_POINTER(ENTRY_LIMIT), setup, extraction_limit, teardown);
    g_test_add("/archive/implicit-directory-limit", Fixture, GINT_TO_POINTER(IMPLICIT_DIR), setup, extraction_limit, teardown);
    g_test_add("/archive/low-space", Fixture, GINT_TO_POINTER(NO_SPACE), setup, extraction_limit, teardown);
    g_test_add("/archive/continue", Fixture, GINT_TO_POINTER(CONTINUE), setup, extraction_limit, teardown);
    g_test_add("/archive/verify-gzip-limit", Fixture, GINT_TO_POINTER(VERIFY_GZIP), setup, extraction_limit, teardown);
    g_test_add("/archive/verify-xz-limit", Fixture, GINT_TO_POINTER(VERIFY_XZ), setup, extraction_limit, teardown);
    g_test_add("/archive/gzip-output-limit", Fixture, NULL, setup, gzip_limit, teardown);
    g_test_add("/archive/gzip-space", Fixture, NULL, setup, streaming_space, teardown);
    g_test_add("/archive/zip", Fixture, GINT_TO_POINTER(FM_ARCHIVE_ZIP), setup, round_trip, teardown);
    g_test_add("/archive/tar-gzip", Fixture, GINT_TO_POINTER(FM_ARCHIVE_TAR_GZIP), setup, round_trip, teardown);
    g_test_add("/archive/tar-xz", Fixture, GINT_TO_POINTER(ARCHIVE_FILTER_XZ), setup, extra_format, teardown);
    g_test_add("/archive/tar-zstd", Fixture, GINT_TO_POINTER(ARCHIVE_FILTER_ZSTD), setup, extra_format, teardown);
    g_test_add("/archive/7zip", Fixture, GINT_TO_POINTER(ARCHIVE_FILTER_NONE), setup, extra_format, teardown);
    g_test_add("/archive/gzip-members", Fixture, NULL, setup, gzip_members, teardown);
    g_test_add("/archive/list-empty-tar", Fixture, NULL, setup, list_empty_and_cancelled, teardown);
    g_test_add("/archive/list-empty-zip", Fixture, GINT_TO_POINTER(TRUE), setup, list_empty_and_cancelled, teardown);
    g_test_add("/archive/empty-zip-comment", Fixture, NULL, setup, empty_zip_comment, teardown);
    g_test_add("/archive/truncated-zip-comment", Fixture, GINT_TO_POINTER(TRUE), setup, empty_zip_comment, teardown);
    g_test_add("/archive/corrupt-gzip", Fixture, GINT_TO_POINTER(TRUE), setup, bad_archive, teardown);
    g_test_add("/archive/truncated-zip", Fixture, NULL, setup, bad_archive, teardown);
    g_test_add("/archive/parent-path", Fixture, GUINT_TO_POINTER(0), setup, blocked_member, teardown);
    g_test_add("/archive/absolute-path", Fixture, GUINT_TO_POINTER(1), setup, blocked_member, teardown);
    g_test_add("/archive/unsafe-link", Fixture, GUINT_TO_POINTER(2), setup, blocked_member, teardown);
    g_test_add("/archive/duplicate-member", Fixture, GUINT_TO_POINTER(3), setup, blocked_member, teardown);
    g_test_add("/archive/cancel", Fixture, GINT_TO_POINTER(TRUE), setup, interrupted, teardown);
    g_test_add("/archive/late-conflict", Fixture, NULL, setup, interrupted, teardown);
    return g_test_run();
}
