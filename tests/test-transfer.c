#define _GNU_SOURCE
#include "transfer.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <linux/fs.h>
#include <stdarg.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

typedef enum {
    NONE, CONFLICT, CANCEL, EDIT_SOURCE, DAMAGE_STAGE, IO_FAILURE, FINAL_SYNC_FAILURE, NO_SPACE,
    SHORT_WRITE, CANCEL_WRITE, WRITEBACK_FAILURE, CLOSE_FAILURE, MODE_FAILURE, SWAP_PUBLISHED, COPY_INTERRUPT,
    CROSS_MOVE, CROSS_MOVE_SYNC_FAILURE, CROSS_MOVE_RETIREMENT_FAILURE, CROSS_MOVE_EDIT, CROSS_MOVE_INTERRUPT,
    CROSS_LINK_UNSUPPORTED, CROSS_LINK_SPLIT,
    CROSS_MODE_FAILURE, CROSS_MODE_SYNC_FAILURE, FIRST_DELETE_FAILURE, LATER_DELETE_FAILURE, ROLLBACK_CONFLICT,
    EDIT_AFTER_UNLINK,
    MOUNT_BEFORE_COPY, MOUNT_WHILE_HELD, MOUNT_DURING_VERIFY, MOUNT_UNKNOWN, MOUNT_AFTER_UNLINK
} Fault;

enum { EXIT_DURING_VERIFY = 72, EXIT_AFTER_UNLINK = 74 };

typedef struct {
    char *root, *source_dir, *target_dir;
    Fault fault;
    gboolean triggered;
    GCancellable *cancel;
} Fixture;

static gboolean fail_sync, unsupported_rename, fail_retirement;
static gboolean edit_held, stop_after_unlink;
static gboolean force_cross_move;
static const char *fail_delete_name, *claim_source, *edit_after_unlink;
static Fault mount_fault;
static Fault mode_fault;
static Fault link_fault;
static int restored_fd = -1;

typedef struct {
    Fault fault;
    int fd;
    guint writes;
    gboolean synced, closed;
} Writer;

static Writer writer = { .fd = -1 };

int __real_ioctl(int fd, unsigned long request, ...);
ssize_t __real_write(int fd, const void *buffer, size_t count);
int __real_fsync(int fd);
int __real_fchmod(int fd, mode_t mode);
int __real_close(int fd);
int __real_linkat(int source, const char *from, int target, const char *to, int flags);
int __real_renameat2(int source, const char *from, int target, const char *to, unsigned int flags);
gboolean __real_g_file_delete(GFile *file, GCancellable *cancellable, GError **error);

#ifdef STATX_MNT_ID
int __real_statx(int fd, const char *path, int flags, unsigned int mask, struct statx *status);

int __wrap_statx(int fd, const char *path, int flags, unsigned int mask, struct statx *status)
{
    int result = __real_statx(fd, path, flags, mask, status);
    if (mount_fault == NONE || mount_fault == MOUNT_AFTER_UNLINK ||
        flags != AT_EMPTY_PATH || mask != STATX_MNT_ID)
        return result;

    /* Change only mount identity. Device, inode and GIO metadata stay the same. */
    g_autofree char *descriptor = g_strdup_printf("/proc/self/fd/%d", fd);
    g_autofree char *source = g_file_read_link(descriptor, NULL);
    if (!source || (mount_fault != MOUNT_BEFORE_COPY && !strstr(source, "/.filemote-move-")))
        return result;
    if (mount_fault == MOUNT_DURING_VERIFY) {
        /* The directory has already passed its check when we inspect its child. */
        if (g_str_has_suffix(source, "/tree/z/leaf"))
            mount_fault = MOUNT_WHILE_HELD;
        return result;
    }
    if (!g_str_has_suffix(source, "/tree/z"))
        return result;
    *status = (struct statx) { .stx_mask = STATX_MNT_ID,
                              .stx_mnt_id = mount_fault == MOUNT_UNKNOWN ? 0 : G_MAXUINT64 };
    return 0;
}
#endif

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    g_assert_true(request == FICLONE);
    if (writer.fault != NONE) {
        /* Exercise the write loop even on filesystems that support reflinks. */
        errno = EOPNOTSUPP;
        return -1;
    }
    va_list args;
    va_start(args, request);
    int input = va_arg(args, int);
    va_end(args);
    return __real_ioctl(fd, request, input);
}

ssize_t __wrap_write(int fd, const void *buffer, size_t count)
{
    if (writer.fault != NONE) {
        writer.fd = fd;
        writer.writes++;
        if (writer.fault == NO_SPACE && writer.writes > 1) {
            errno = ENOSPC;
            return -1;
        }
        if (writer.fault == SHORT_WRITE && writer.writes == 1) {
            errno = EINTR;
            return -1;
        }
        if (writer.fault == NO_SPACE || (writer.fault == SHORT_WRITE && writer.writes == 2))
            count = MIN(count, 3);
    }
    return __real_write(fd, buffer, count);
}

int __wrap_fchmod(int fd, mode_t mode)
{
    if (mode == 0555 && (mode_fault == MODE_FAILURE || mode_fault == CROSS_MODE_FAILURE)) {
        mode_fault = NONE;
        errno = EPERM;
        return -1;
    }
    if (mode == 0555 && mode_fault == CROSS_MODE_SYNC_FAILURE)
        restored_fd = fd;
    return __real_fchmod(fd, mode);
}

int __wrap_fsync(int fd)
{
    if (fd == restored_fd && mode_fault == CROSS_MODE_SYNC_FAILURE) {
        mode_fault = NONE;
        errno = EIO;
        return -1;
    }
    if (fd == writer.fd) {
        writer.synced = TRUE;
        if (writer.fault == WRITEBACK_FAILURE) {
            errno = EIO;
            return -1;
        }
    }
    if (fail_sync && (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY) {
        fail_sync = FALSE;
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

int __wrap_close(int fd)
{
    int result = __real_close(fd);
    if (fd == writer.fd) {
        writer.fd = -1;
        writer.closed = TRUE;
        if (writer.fault == CLOSE_FAILURE) {
            errno = EIO;
            return -1;
        }
    }
    return result;
}

int __wrap_linkat(int source, const char *from, int target, const char *to, int flags)
{
    if (link_fault == CROSS_LINK_UNSUPPORTED) {
        errno = EOPNOTSUPP;
        return -1;
    }
    int status = __real_linkat(source, from, target, to, flags);
    if (status == 0 && link_fault == CROSS_LINK_SPLIT) {
        /* Replace the new name with independent, byte-identical data. */
        g_assert_cmpint(unlinkat(target, to, 0), ==, 0);
        g_assert_true(g_file_set_contents(to, "shared", -1, NULL));
    }
    return status;
}

int __wrap_renameat2(int source, const char *from, int target, const char *to, unsigned int flags)
{
    if (mode_fault == SWAP_PUBLISHED) {
        int status = __real_renameat2(source, from, target, to, flags);
        if (status == 0) {
            mode_fault = NONE;
            g_assert_cmpint(renameat(target, to, target, "displaced"), ==, 0);
            g_assert_cmpint(mkdirat(target, to, 0700), ==, 0);
        }
        return status;
    }
    if (force_cross_move && source == AT_FDCWD) {
        errno = EXDEV;
        return -1;
    }
    if ((fail_retirement || edit_held) && source != AT_FDCWD) {
        g_autofree char *descriptor = g_strdup_printf("/proc/self/fd/%d", target);
        g_autofree char *path = g_file_read_link(descriptor, NULL);
        if (path && strstr(path, "/.filemote-move-")) {
            if (fail_retirement) {
                errno = EACCES;
                return -1;
            }
            int status = __real_renameat2(source, from, target, to, flags);
            if (status == 0) {
                g_autofree char *child = g_build_filename(path, to, "z", NULL);
                g_assert_true(g_file_set_contents(child, "edited after publish", -1, NULL));
            }
            return status;
        }
    }
    if (!unsupported_rename)
        return __real_renameat2(source, from, target, to, flags);
    errno = EOPNOTSUPP;
    return -1;
}

gboolean __wrap_g_file_delete(GFile *file, GCancellable *cancellable, GError **error)
{
    if (fail_delete_name) {
        g_autofree char *name = g_file_get_basename(file);
        if (g_str_equal(name, fail_delete_name)) {
            fail_delete_name = NULL;
            if (claim_source)
                g_assert_cmpint(g_mkdir(claim_source, 0700), ==, 0);
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Simulated deletion failure");
            return FALSE;
        }
    }
    gboolean removed = __real_g_file_delete(file, cancellable, error);
    if (removed && (stop_after_unlink || edit_after_unlink || mount_fault == MOUNT_AFTER_UNLINK)) {
        g_autofree char *name = g_file_get_basename(file);
        if (g_strcmp0(name, "a") == 0) {
            if (stop_after_unlink)
                _exit(EXIT_AFTER_UNLINK);
            if (edit_after_unlink) {
                g_assert_true(g_file_set_contents(edit_after_unlink, "changed", -1, NULL));
                edit_after_unlink = NULL;
            } else {
                mount_fault = MOUNT_WHILE_HELD;
            }
        }
    }
    return removed;
}

static void write_file(const char *path, const char *contents)
{
    g_assert_true(g_file_set_contents(path, contents, -1, NULL));
}

static void assert_contents(const char *path, const char *expected)
{
    g_autofree char *actual = NULL;
    g_assert_true(g_file_get_contents(path, &actual, NULL, NULL));
    g_assert_cmpstr(actual, ==, expected);
}

static void remove_fixture(const char *path)
{
    g_autoptr(GDir) children = g_file_test(path, G_FILE_TEST_IS_SYMLINK) ? NULL : g_dir_open(path, 0, NULL);
    if (children)
        g_assert_cmpint(g_chmod(path, 0700), ==, 0);
    const char *name;
    while (children && (name = g_dir_read_name(children))) {
        g_autofree char *child = g_build_filename(path, name, NULL);
        remove_fixture(child);
    }
    g_assert_cmpint(g_remove(path), ==, 0);
}

static void setup(Fixture *fixture, gconstpointer data)
{
    fixture->root = g_dir_make_tmp("filemote-transfer-test-XXXXXX", NULL);
    g_assert_nonnull(fixture->root);
    fixture->source_dir = g_build_filename(fixture->root, "source", NULL);
    g_assert_cmpint(g_mkdir(fixture->source_dir, 0700), ==, 0);
    const char *cross = GPOINTER_TO_INT(data) >= CROSS_MOVE ? g_getenv("FILEMOTE_TEST_DEST_ROOT") : NULL;
    fixture->target_dir = g_build_filename(cross ? cross : fixture->root, "filemote-target-XXXXXX", NULL);
    g_assert_nonnull(g_mkdtemp(fixture->target_dir));
    fixture->cancel = g_cancellable_new();
}

static void teardown(Fixture *fixture, gconstpointer data)
{
    (void) data;
    remove_fixture(fixture->target_dir);
    remove_fixture(fixture->root);
    g_free(fixture->root);
    g_free(fixture->source_dir);
    g_free(fixture->target_dir);
    g_object_unref(fixture->cancel);
    fail_sync = unsupported_rename = fail_retirement = FALSE;
    writer = (Writer) { .fd = -1 };
    edit_held = stop_after_unlink = FALSE;
    force_cross_move = FALSE;
    fail_delete_name = claim_source = edit_after_unlink = NULL;
    mount_fault = NONE;
    mode_fault = NONE;
    link_fault = NONE;
    restored_fd = -1;
}

static char *staged_path(Fixture *fixture, const char *name)
{
    g_autoptr(GDir) entries = g_dir_open(fixture->target_dir, 0, NULL);
    g_assert_nonnull(entries);
    const char *stage = g_dir_read_name(entries);
    g_assert_true(stage && g_str_has_prefix(stage, ".filemote-copy-"));
    return g_build_filename(fixture->target_dir, stage, name, NULL);
}

static void progress(GFile *file, FmTransferPhase phase, goffset current, goffset total, gpointer data)
{
    (void) total;
    Fixture *fixture = data;
    g_autofree char *name = g_file_get_basename(file);
    g_autofree char *target = g_build_filename(fixture->target_dir, name, NULL);

    if (phase != FM_TRANSFER_FINISHING)
        g_assert_false(g_file_test(target, G_FILE_TEST_EXISTS));
    if (writer.fault == WRITEBACK_FAILURE || writer.fault == CLOSE_FAILURE)
        g_assert_cmpint(phase, ==, FM_TRANSFER_COPYING);
    if (fixture->triggered)
        return;

    if (phase == FM_TRANSFER_VERIFYING && fixture->fault == COPY_INTERRUPT)
        _exit(EXIT_DURING_VERIFY);
    if (phase == FM_TRANSFER_FINISHING && fixture->fault == CONFLICT) {
        write_file(target, "another application's file");
    } else if ((phase == FM_TRANSFER_VERIFYING && fixture->fault == CANCEL) ||
               (phase == FM_TRANSFER_COPYING && current > 0 && fixture->fault == CANCEL_WRITE)) {
        g_cancellable_cancel(fixture->cancel);
    } else if (phase == FM_TRANSFER_COPYING && fixture->fault == IO_FAILURE) {
        fail_sync = TRUE;
    } else if (phase == FM_TRANSFER_COPYING && (fixture->fault == NO_SPACE ||
               fixture->fault == WRITEBACK_FAILURE || fixture->fault == CLOSE_FAILURE)) {
        writer.fault = fixture->fault;
    } else if (phase == FM_TRANSFER_FINISHING &&
               (fixture->fault == FINAL_SYNC_FAILURE || fixture->fault == CROSS_MOVE_SYNC_FAILURE)) {
        fail_sync = TRUE;
    } else if (phase == FM_TRANSFER_VERIFYING && fixture->fault == EDIT_SOURCE) {
        g_autofree char *path = g_file_get_path(file);
        write_file(path, "edited during the copy");
    } else if (phase == FM_TRANSFER_VERIFYING && fixture->fault == DAMAGE_STAGE) {
        g_autofree char *staged = staged_path(fixture, name);
        int fd = g_open(staged, O_WRONLY | O_CLOEXEC, 0);
        g_assert_cmpint(fd, >=, 0);
        g_assert_cmpint(write(fd, "x", 1), ==, 1);
        g_assert_cmpint(close(fd), ==, 0);
    } else {
        return;
    }
    fixture->triggered = TRUE;
}

static FmTransferOutcome transfer(Fixture *fixture, const char *name, gboolean move, GError **error)
{
    g_autofree char *source = g_build_filename(fixture->source_dir, name, NULL);
    g_autoptr(GFile) file = g_file_new_for_path(source);
    g_autoptr(GFile) folder = g_file_new_for_path(fixture->target_dir);
    FmTransferOutcome outcome = fm_transfer_file(file, folder, move ? FM_TRANSFER_MOVE : FM_TRANSFER_COPY,
                                                fixture->cancel, progress, fixture, error);
    if (error && *error)
        g_test_message("%s", (*error)->message);
    return outcome;
}

static void assert_no_stage(Fixture *fixture)
{
    g_autoptr(GDir) root = g_dir_open(fixture->target_dir, 0, NULL);
    const char *name;
    while ((name = g_dir_read_name(root)))
        g_assert_false(g_str_has_prefix(name, ".filemote-copy-"));
}

static void copy_tree(Fixture *fixture, gconstpointer data)
{
    (void) data;
    g_autofree char *directory = g_build_filename(fixture->source_dir, "tree", NULL);
    g_assert_cmpint(g_mkdir(directory, 0750), ==, 0);
    g_autofree char *file = g_build_filename(directory, "data", NULL);
    g_autofree char *empty = g_build_filename(directory, "empty", NULL);
    g_autofree char *link = g_build_filename(directory, "dangling", NULL);
    write_file(file, "verified contents");
    write_file(empty, "");
    g_assert_cmpint(g_chmod(file, 0640), ==, 0);
    g_assert_cmpint(symlink("missing", link), ==, 0);

    g_autoptr(GError) error = NULL;
    g_assert_cmpint(transfer(fixture, "tree", FALSE, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    g_autofree char *copied = g_build_filename(fixture->target_dir, "tree", "data", NULL);
    g_autofree char *copied_empty = g_build_filename(fixture->target_dir, "tree", "empty", NULL);
    g_autofree char *copied_link = g_build_filename(fixture->target_dir, "tree", "dangling", NULL);
    g_autofree char *target = g_file_read_link(copied_link, NULL);
    assert_contents(copied, "verified contents");
    assert_contents(copied_empty, "");
    assert_contents(file, "verified contents");
    g_assert_cmpstr(target, ==, "missing");
    struct stat info;
    g_assert_cmpint(g_stat(copied, &info), ==, 0);
    g_assert_cmpuint(info.st_mode & 0777, ==, 0640);
    assert_no_stage(fixture);
}

static void assert_mode(const char *path, mode_t expected)
{
    struct stat status;
    g_assert_cmpint(g_stat(path, &status), ==, 0);
    g_assert_cmpuint(status.st_mode & 07777, ==, expected);
}

static void readonly_directory(Fixture *fixture, gconstpointer data)
{
    fixture->fault = GPOINTER_TO_INT(data);
    g_autofree char *source = g_build_filename(fixture->source_dir, "tree", NULL);
    g_autofree char *child = g_build_filename(source, "nested", NULL);
    g_autofree char *file = g_build_filename(child, "data", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "tree", NULL);
    g_assert_cmpint(g_mkdir_with_parents(child, 0700), ==, 0);
    write_file(file, "read only");
    g_assert_cmpint(g_chmod(child, 0500), ==, 0);
    g_assert_cmpint(g_chmod(source, 0555), ==, 0);

    g_autoptr(GError) error = NULL;
    FmTransferOutcome outcome = transfer(fixture, "tree", FALSE, &error);
    assert_mode(source, 0555);
    assert_mode(child, 0500);
    assert_contents(file, "read only");
    assert_no_stage(fixture);
    if (fixture->fault == CONFLICT) {
        g_assert_cmpint(outcome, ==, FM_TRANSFER_FAILED);
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS);
        assert_contents(target, "another application's file");
        return;
    }
    g_assert_no_error(error);
    g_assert_cmpint(outcome, ==, FM_TRANSFER_DONE);
    g_autofree char *nested = g_build_filename(target, "nested", NULL);
    g_autofree char *copied = g_build_filename(nested, "data", NULL);
    assert_mode(target, 0555);
    assert_mode(nested, 0500);
    assert_contents(copied, "read only");
}

static void directory_mode_failure(Fixture *fixture, gconstpointer data)
{
    mode_fault = GPOINTER_TO_INT(data);
    Fault fault = mode_fault;
    gboolean move = fault == CROSS_MODE_FAILURE || fault == CROSS_MODE_SYNC_FAILURE;
    force_cross_move = move;
    g_autofree char *source = g_build_filename(fixture->source_dir, "tree", NULL);
    g_autofree char *file = g_build_filename(source, "data", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "tree", NULL);
    g_assert_cmpint(g_mkdir(source, 0700), ==, 0);
    write_file(file, "preserve");
    g_assert_cmpint(g_chmod(source, 0555), ==, 0);

    g_autoptr(GError) error = NULL;
    FmTransferOutcome outcome = transfer(fixture, "tree", move, &error);
    g_assert_cmpint(mode_fault, ==, NONE);
    g_assert_cmpint(outcome, ==, move ? FM_TRANSFER_FAILED : FM_TRANSFER_DONE);
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, target));
    assert_mode(source, 0555);
    assert_contents(file, "preserve");
    g_assert_false(fm_transfer_has_pending_moves());
    assert_no_stage(fixture);
    if (fault == SWAP_PUBLISHED) {
        g_autofree char *displaced = g_build_filename(fixture->target_dir, "displaced", NULL);
        assert_mode(displaced, 0555);
        assert_mode(target, 0700);
    } else {
        g_autofree char *copy = g_build_filename(target, "data", NULL);
        assert_contents(copy, "preserve");
        assert_mode(target, fault == CROSS_MODE_SYNC_FAILURE ? 0555 : 0700);
    }
}

static void transfer_fault(Fixture *fixture, gconstpointer data)
{
    fixture->fault = GPOINTER_TO_INT(data);
    g_autofree char *source = g_build_filename(fixture->source_dir, "item", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "item", NULL);
    write_file(source, "original bytes");

    g_autoptr(GError) error = NULL;
    FmTransferOutcome outcome = transfer(fixture, "item", FALSE, &error);
    g_assert_nonnull(error);
    g_assert_true(fixture->triggered);
    assert_contents(source, fixture->fault == EDIT_SOURCE ? "edited during the copy" : "original bytes");
    if (fixture->fault == FINAL_SYNC_FAILURE) {
        g_assert_cmpint(outcome, ==, FM_TRANSFER_DONE);
        assert_contents(target, "original bytes");
    } else {
        g_assert_cmpint(outcome, ==, FM_TRANSFER_FAILED);
        if (fixture->fault == CONFLICT) {
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS);
            assert_contents(target, "another application's file");
        } else {
            g_assert_false(g_file_test(target, G_FILE_TEST_EXISTS));
        }
    }
    if (fixture->fault == CANCEL || fixture->fault == CANCEL_WRITE)
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    if (fixture->fault == WRITEBACK_FAILURE || fixture->fault == CLOSE_FAILURE) {
        g_assert_error(error, G_IO_ERROR, (int) g_io_error_from_errno(EIO));
        g_assert_true(writer.synced);
        g_assert_true(writer.closed);
    }
    if (fixture->fault == NO_SPACE)
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
    assert_no_stage(fixture);
}

static void writer_failure(Fixture *fixture, gconstpointer data)
{
    writer.fault = GPOINTER_TO_INT(data);
    force_cross_move = TRUE;
    g_autofree char *source = g_build_filename(fixture->source_dir, "tree", "item", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "tree", NULL);
    g_autofree char *directory = g_path_get_dirname(source);
    g_assert_cmpint(g_mkdir(directory, 0700), ==, 0);
    write_file(source, "original bytes");

    g_autoptr(GError) error = NULL;
    g_assert_cmpint(transfer(fixture, "tree", TRUE, &error), ==, FM_TRANSFER_FAILED);
    g_assert_error(error, G_IO_ERROR, (int) g_io_error_from_errno(EIO));
    g_assert_true(writer.synced);
    g_assert_true(writer.closed);
    assert_contents(source, "original bytes");
    g_assert_false(g_file_test(target, G_FILE_TEST_EXISTS));
    g_assert_false(fm_transfer_has_pending_moves());
    assert_no_stage(fixture);
}

static void short_write(Fixture *fixture, gconstpointer data)
{
    (void) data;
    writer.fault = SHORT_WRITE;
    g_autofree char *source = g_build_filename(fixture->source_dir, "item", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "item", NULL);
    g_autofree char *contents = g_strnfill(300000, 'x');
    for (gsize i = 0; contents[i]; i++)
        contents[i] = 'a' + i % 26;
    write_file(source, contents);
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(transfer(fixture, "item", FALSE, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    g_assert_cmpuint(writer.writes, >=, 3);
    g_assert_true(writer.synced);
    g_assert_true(writer.closed);
    assert_contents(target, contents);
    assert_no_stage(fixture);
}

static void move_item(Fixture *fixture, gconstpointer data)
{
    fixture->fault = GPOINTER_TO_INT(data);
    gboolean cross = data != NULL;
    struct stat before, target_directory, after;
    g_autofree char *source = g_build_filename(fixture->source_dir, "item", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "item", NULL);
    write_file(source, "original bytes");
    g_assert_cmpint(g_stat(source, &before), ==, 0);
    g_assert_cmpint(g_stat(fixture->target_dir, &target_directory), ==, 0);
    if (cross && before.st_dev == target_directory.st_dev) {
        g_test_skip("Set TMPDIR and FILEMOTE_TEST_DEST_ROOT to different filesystems.");
        return;
    }

    g_autoptr(GError) error = NULL;
    fail_retirement = fixture->fault == CROSS_MOVE_RETIREMENT_FAILURE;
    FmTransferOutcome outcome = transfer(fixture, "item", TRUE, &error);
    if (fixture->fault == CROSS_MOVE_SYNC_FAILURE || fixture->fault == CROSS_MOVE_RETIREMENT_FAILURE) {
        g_assert_cmpint(outcome, ==, FM_TRANSFER_FAILED);
        g_assert_nonnull(error);
            assert_contents(source, "original bytes");
        assert_contents(target, "original bytes");
        assert_no_stage(fixture);
        return;
    }
    g_assert_cmpint(outcome, ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    g_assert_false(g_file_test(source, G_FILE_TEST_EXISTS));
    assert_contents(target, "original bytes");
    if (!cross) {
        g_assert_cmpint(g_stat(target, &after), ==, 0);
        g_assert_cmpuint(after.st_ino, ==, before.st_ino);
    }
    g_autoptr(GDir) entries = g_dir_open(fixture->source_dir, 0, NULL);
    g_assert_null(g_dir_read_name(entries));
    g_assert_false(fm_transfer_has_pending_moves());
    assert_no_stage(fixture);
}

static void move_optional_error(Fixture *fixture, gconstpointer data)
{
    (void) data;
    g_autofree char *source = g_build_filename(fixture->source_dir, "item", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "item", NULL);
    write_file(source, "original bytes");
    force_cross_move = TRUE;
    fail_retirement = TRUE;
    g_assert_cmpint(transfer(fixture, "item", TRUE, NULL), ==, FM_TRANSFER_FAILED);
    assert_contents(source, "original bytes");
    assert_contents(target, "original bytes");
    g_assert_false(fm_transfer_has_pending_moves());
    assert_no_stage(fixture);
}

static void rename_fallback(Fixture *fixture, gconstpointer data)
{
    (void) data;
    g_autofree char *source = g_build_filename(fixture->source_dir, "item", NULL);
    g_autofree char *directory = g_build_filename(fixture->source_dir, "tree", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "item", NULL);
    g_autofree char *target_directory = g_build_filename(fixture->target_dir, "tree", NULL);
    write_file(source, "original bytes");
    g_assert_cmpint(g_mkdir(directory, 0700), ==, 0);
    unsupported_rename = TRUE;
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(transfer(fixture, "item", FALSE, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    assert_contents(target, "original bytes");
    g_assert_cmpint(transfer(fixture, "tree", FALSE, &error), ==, FM_TRANSFER_FAILED);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    g_assert_false(g_file_test(target_directory, G_FILE_TEST_EXISTS));
    assert_no_stage(fixture);
}

/* Only the parent creates and removes the fixture and XDG_STATE_HOME. The
 * fresh process exits at the fault site without running transfer cleanup. */
static int interruption_worker(const char *point, char *source_dir, char *target_dir)
{
    /* A stalled worker must fail the test instead of blocking the suite. */
    alarm(30);
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    Fixture fixture = { .source_dir = source_dir, .target_dir = target_dir, .cancel = cancel };
    g_autoptr(GError) error = NULL;
    if (g_str_equal(point, "copy-verify")) {
        fixture.fault = COPY_INTERRUPT;
        transfer(&fixture, "item", FALSE, &error);
    } else if (g_str_equal(point, "move-unlink")) {
        stop_after_unlink = TRUE;
        transfer(&fixture, "tree", TRUE, &error);
    } else {
        g_printerr("Unknown interruption point: %s\n", point);
        return 1;
    }
    g_printerr("Transfer missed %s: %s\n", point, error ? error->message : "completed normally");
    return 1;
}

static void expect_interruption(Fixture *fixture, const char *point, int expected)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) child = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, &error,
        "/proc/self/exe", "--interrupt", point, fixture->source_dir, fixture->target_dir, NULL);
    g_assert_no_error(error);
    g_subprocess_wait(child, NULL, &error);
    g_assert_no_error(error);
    if (g_subprocess_get_if_signaled(child))
        g_error("%s worker terminated by signal %d", point, g_subprocess_get_term_sig(child));
    g_assert_true(g_subprocess_get_if_exited(child));
    g_assert_cmpint(g_subprocess_get_exit_status(child), ==, expected);
}

static void interrupted_copy(Fixture *fixture, gconstpointer data)
{
    (void) data;
    g_autofree char *source = g_build_filename(fixture->source_dir, "item", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "item", NULL);
    write_file(source, "original bytes");
    expect_interruption(fixture, "copy-verify", EXIT_DURING_VERIFY);
    assert_contents(source, "original bytes");
    g_assert_false(g_file_test(target, G_FILE_TEST_EXISTS));
    g_autofree char *staged = staged_path(fixture, "item");
    assert_contents(staged, "original bytes");

    g_autoptr(GError) error = NULL;
    g_assert_cmpint(transfer(fixture, "item", FALSE, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    assert_contents(target, "original bytes");
}

static gboolean same_file(const char *first, const char *second)
{
    struct stat a, b;
    g_assert_cmpint(g_stat(first, &a), ==, 0);
    g_assert_cmpint(g_stat(second, &b), ==, 0);
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

static void move_directory(Fixture *fixture, gconstpointer data)
{
    struct stat source_stat, target_stat;
    g_assert_cmpint(g_stat(fixture->source_dir, &source_stat), ==, 0);
    g_assert_cmpint(g_stat(fixture->target_dir, &target_stat), ==, 0);
    if (source_stat.st_dev == target_stat.st_dev) {
        g_test_skip("Set TMPDIR and FILEMOTE_TEST_DEST_ROOT to different filesystems.");
        return;
    }

    g_autofree char *source = g_build_filename(fixture->source_dir, "tree", NULL);
    g_autofree char *first = g_build_filename(source, "a", NULL);
    g_autofree char *last = g_build_filename(source, "z", NULL);
    g_autofree char *first_copy = g_build_filename(fixture->target_dir, "tree", "a", NULL);
    g_autofree char *last_copy = g_build_filename(fixture->target_dir, "tree", "z", NULL);
    g_assert_cmpint(g_mkdir(source, 0700), ==, 0);
    write_file(first, "first contents");
    g_assert_cmpint(link(first, last), ==, 0);
    g_autoptr(GError) error = NULL;

    Fault fault = GPOINTER_TO_INT(data);
    if (fault == CROSS_MOVE_INTERRUPT) {
        expect_interruption(fixture, "move-unlink", EXIT_AFTER_UNLINK);
        g_assert_true(fm_transfer_has_pending_moves());
        g_autoptr(GDir) entries = g_dir_open(fixture->source_dir, 0, NULL);
        g_assert_nonnull(entries);
        const char *holding = g_dir_read_name(entries);
        g_assert_true(holding && g_str_has_prefix(holding, ".filemote-move-"));
        g_autofree char *held_first = g_build_filename(fixture->source_dir, holding, "tree", "a", NULL);
        g_autofree char *held_last = g_build_filename(fixture->source_dir, holding, "tree", "z", NULL);
        g_assert_false(g_file_test(held_first, G_FILE_TEST_EXISTS));
        assert_contents(held_last, "first contents");
        g_assert_true(same_file(first_copy, last_copy));

        /* The original a has already been removed. A changed destination a
         * must prevent removal of even the unchanged, still-held z. */
        write_file(first_copy, "damaged contents");
        g_autofree char *held = fm_transfer_resume_moves(NULL);
        g_assert_nonnull(strstr(held, "1 still pending"));
        g_assert_true(fm_transfer_has_pending_moves());
        assert_contents(held_last, "first contents");

        write_file(first_copy, "first contents");
        g_assert_false(same_file(first_copy, last_copy));
        g_autofree char *split = fm_transfer_resume_moves(NULL);
        g_assert_nonnull(strstr(split, "1 still pending"));
        assert_contents(held_last, "first contents");

        g_assert_cmpint(g_remove(first_copy), ==, 0);
        g_assert_cmpint(link(last_copy, first_copy), ==, 0);
        g_autofree char *finished = fm_transfer_resume_moves(NULL);
        g_assert_nonnull(strstr(finished, "1 item(s), 0 still pending"));
        g_assert_false(g_file_test(held_last, G_FILE_TEST_EXISTS));
    } else if (fault == CROSS_MOVE_EDIT) {
        edit_held = TRUE;
        g_assert_cmpint(transfer(fixture, "tree", TRUE, &error), ==, FM_TRANSFER_FAILED);
        g_assert_nonnull(error);
        assert_contents(first, "first contents");
        assert_contents(last, "edited after publish");
    } else {
        g_assert_cmpint(transfer(fixture, "tree", TRUE, &error), ==, FM_TRANSFER_DONE);
        g_assert_no_error(error);
    }

    assert_contents(first_copy, "first contents");
    assert_contents(last_copy, "first contents");
    g_assert_true(same_file(first_copy, last_copy));
    if (fault != CROSS_MOVE_EDIT)
        g_assert_false(g_file_test(source, G_FILE_TEST_EXISTS));
    g_assert_false(fm_transfer_has_pending_moves());
    assert_no_stage(fixture);
}

static void move_nested_links(Fixture *fixture, gconstpointer data)
{
    g_autofree char *tree = g_build_filename(fixture->source_dir, "tree", NULL);
    g_autofree char *nested = g_build_filename(tree, "nested", NULL);
    g_autofree char *first = g_build_filename(tree, "a", NULL);
    g_autofree char *second = g_build_filename(nested, "b", NULL);
    g_autofree char *other = g_build_filename(tree, "other", NULL);
    g_autofree char *other_link = g_build_filename(nested, "other", NULL);
    g_autofree char *external = g_build_filename(fixture->source_dir, "external", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "tree", NULL);
    g_assert_cmpint(g_mkdir_with_parents(nested, 0700), ==, 0);
    write_file(first, "shared");
    g_assert_cmpint(link(first, second), ==, 0);
    g_assert_cmpint(link(first, external), ==, 0);
    write_file(other, "shared");
    g_assert_cmpint(link(other, other_link), ==, 0);

    force_cross_move = TRUE;
    link_fault = GPOINTER_TO_INT(data);
    g_autoptr(GError) error = NULL;
    FmTransferOutcome outcome = transfer(fixture, "tree", TRUE, &error);
    if (link_fault == NONE) {
        g_assert_no_error(error);
        g_assert_cmpint(outcome, ==, FM_TRANSFER_DONE);
        g_assert_false(g_file_test(tree, G_FILE_TEST_EXISTS));
        g_autofree char *a = g_build_filename(target, "a", NULL);
        g_autofree char *b = g_build_filename(target, "nested", "b", NULL);
        g_autofree char *independent = g_build_filename(target, "other", NULL);
        g_autofree char *linked = g_build_filename(target, "nested", "other", NULL);
        g_assert_true(same_file(a, b));
        g_assert_true(same_file(independent, linked));
        g_assert_false(same_file(a, independent));
        g_assert_false(same_file(a, external));
        assert_contents(a, "shared");
    } else {
        g_assert_cmpint(outcome, ==, FM_TRANSFER_FAILED);
        g_assert_nonnull(error);
        g_assert_nonnull(strstr(error->message, "hard link"));
        g_assert_false(g_file_test(target, G_FILE_TEST_EXISTS));
        g_assert_true(same_file(first, second));
        g_assert_true(same_file(first, external));
        g_assert_true(same_file(other, other_link));
        assert_contents(other, "shared");
    }
    assert_contents(external, "shared");
    g_assert_false(fm_transfer_has_pending_moves());
    assert_no_stage(fixture);
}

static void move_cleanup_failure(Fixture *fixture, gconstpointer data)
{
    Fault fault = GPOINTER_TO_INT(data);
    g_autofree char *source = g_build_filename(fixture->source_dir, "tree", NULL);
    g_autofree char *first = g_build_filename(source, "a", NULL);
    g_autofree char *last = g_build_filename(source, "z", NULL);
    g_autofree char *first_copy = g_build_filename(fixture->target_dir, "tree", "a", NULL);
    g_autofree char *last_copy = g_build_filename(fixture->target_dir, "tree", "z", NULL);
    g_assert_cmpint(g_mkdir(source, 0700), ==, 0);
    write_file(first, "first");
    write_file(last, "last");

    force_cross_move = TRUE;
    if (fault == EDIT_AFTER_UNLINK) {
        /* Ignore diagnostics while the next destination changes during cleanup. */
        edit_after_unlink = last_copy;
        g_assert_cmpint(transfer(fixture, "tree", TRUE, NULL), ==, FM_TRANSFER_FAILED);
        g_assert_null(edit_after_unlink);
        assert_contents(last_copy, "changed");
        write_file(last_copy, "last");
    } else {
        fail_delete_name = fault == LATER_DELETE_FAILURE ? "z" : "a";
        if (fault == ROLLBACK_CONFLICT)
            claim_source = source;
        g_autoptr(GError) error = NULL;
        g_assert_cmpint(transfer(fixture, "tree", TRUE, &error), ==, FM_TRANSFER_FAILED);
        g_assert_null(fail_delete_name);
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    }
    assert_contents(first_copy, "first");
    assert_contents(last_copy, "last");
    assert_no_stage(fixture);

    g_autoptr(GDir) entries = g_dir_open(fixture->source_dir, 0, NULL);
    if (fault == FIRST_DELETE_FAILURE) {
        assert_contents(first, "first");
        assert_contents(last, "last");
        g_assert_cmpstr(g_dir_read_name(entries), ==, "tree");
        g_assert_null(g_dir_read_name(entries));
    } else {
        g_assert_true(fm_transfer_has_pending_moves());
        const char *holding;
        do {
            holding = g_dir_read_name(entries);
            g_assert_nonnull(holding);
        } while (!g_str_has_prefix(holding, ".filemote-move-"));
        g_autofree char *held = g_build_filename(fixture->source_dir, holding, "tree", NULL);
        g_autofree char *held_first = g_build_filename(held, "a", NULL);
        g_autofree char *held_last = g_build_filename(held, "z", NULL);
        assert_contents(held_last, "last");
        if (fault == LATER_DELETE_FAILURE || fault == EDIT_AFTER_UNLINK) {
            g_assert_false(g_file_test(source, G_FILE_TEST_EXISTS));
            g_assert_false(g_file_test(held_first, G_FILE_TEST_EXISTS));
        } else {
            assert_contents(held_first, "first");
            g_assert_false(g_file_test(first, G_FILE_TEST_EXISTS));
        }
        g_autofree char *finished = fm_transfer_resume_moves(NULL);
        g_assert_nonnull(strstr(finished, "1 item(s), 0 still pending"));
        g_assert_false(g_file_test(held, G_FILE_TEST_EXISTS));
        if (fault == ROLLBACK_CONFLICT)
            g_assert_true(g_file_test(source, G_FILE_TEST_IS_DIR));
    }
    g_assert_false(fm_transfer_has_pending_moves());
}

#ifdef STATX_MNT_ID
static void move_mount_boundary(Fixture *fixture, gconstpointer data)
{
    Fault fault = GPOINTER_TO_INT(data);
    force_cross_move = TRUE;
    mount_fault = fault;
    g_autofree char *source = g_build_filename(fixture->source_dir, "tree", NULL);
    g_autofree char *first = g_build_filename(source, "a", NULL);
    g_autofree char *nested = g_build_filename(source, "z", NULL);
    g_autofree char *leaf = g_build_filename(nested, "leaf", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "tree", NULL);
    g_assert_cmpint(g_mkdir_with_parents(nested, 0700), ==, 0);
    write_file(first, "first");
    write_file(leaf, "preserve");

    g_autoptr(GError) error = NULL;
    g_assert_cmpint(transfer(fixture, "tree", TRUE, &error), ==, FM_TRANSFER_FAILED);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    assert_no_stage(fixture);
    if (fault == MOUNT_BEFORE_COPY) {
        g_assert_false(g_file_test(target, G_FILE_TEST_EXISTS));
    } else {
        g_autofree char *copy = g_build_filename(target, "z", "leaf", NULL);
        assert_contents(copy, "preserve");
    }
    if (fault == MOUNT_AFTER_UNLINK) {
        g_assert_true(fm_transfer_has_pending_moves());
        g_autoptr(GDir) entries = g_dir_open(fixture->source_dir, 0, NULL);
        const char *holding = g_dir_read_name(entries);
        g_assert_true(holding && g_str_has_prefix(holding, ".filemote-move-"));
        g_autofree char *remaining = g_build_filename(fixture->source_dir, holding, "tree", "z", "leaf", NULL);
        assert_contents(remaining, "preserve");
        g_autofree char *blocked = fm_transfer_resume_moves(NULL);
        g_assert_nonnull(strstr(blocked, "1 still pending"));
        assert_contents(remaining, "preserve");
        mount_fault = NONE;
        g_autofree char *finished = fm_transfer_resume_moves(NULL);
        g_assert_nonnull(strstr(finished, "1 item(s), 0 still pending"));
        g_assert_false(g_file_test(remaining, G_FILE_TEST_EXISTS));
    } else {
        /* Even the sibling before the mount in deletion order must survive. */
        assert_contents(first, "first");
        assert_contents(leaf, "preserve");
    }
    g_assert_false(fm_transfer_has_pending_moves());
}
#endif

static void move_link(Fixture *fixture, gconstpointer data)
{
    (void) data;
    force_cross_move = TRUE;
    g_autofree char *source = g_build_filename(fixture->source_dir, "link", NULL);
    g_autofree char *target = g_build_filename(fixture->target_dir, "link", NULL);
    g_assert_cmpint(symlink("/proc/self", source), ==, 0);
    g_autoptr(GError) error = NULL;
    g_assert_cmpint(transfer(fixture, "link", TRUE, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    g_assert_false(g_file_test(source, G_FILE_TEST_IS_SYMLINK));
    g_autofree char *link_target = g_file_read_link(target, NULL);
    g_assert_cmpstr(link_target, ==, "/proc/self");
}

static void claim_copy_name(GFile *file, FmTransferPhase phase, goffset current, goffset total, gpointer data)
{
    (void) file;
    (void) current;
    (void) total;
    if (phase == FM_TRANSFER_FINISHING)
        write_file(data, "claimed while copying");
}

static void duplicate_in_place(Fixture *fixture, gconstpointer data)
{
    (void) data;
    g_autoptr(GFile) folder = g_file_new_for_path(fixture->source_dir);
    g_autoptr(GFile) report = g_file_get_child(folder, "report.txt");
    g_autoptr(GFile) directory = g_file_get_child(folder, "project.v1");
    g_autofree char *report_path = g_file_get_path(report);
    g_autofree char *directory_path = g_file_get_path(directory);
    g_autofree char *busy_name = g_build_filename(fixture->source_dir, "report (copy).txt", NULL);
    g_autofree char *second = g_build_filename(fixture->source_dir, "report (copy 2).txt", NULL);
    g_autofree char *third = g_build_filename(fixture->source_dir, "report (copy 3).txt", NULL);
    g_autofree char *contents = g_build_filename(directory_path, "child", NULL);
    g_autofree char *new_contents = g_build_filename(fixture->source_dir, "project.v1 (copy)", "child", NULL);
    write_file(report_path, "report data");
    g_assert_cmpint(g_mkdir(directory_path, 0700), ==, 0);
    write_file(contents, "directory data");
    g_assert_cmpint(g_chmod(directory_path, 0550), ==, 0);

    g_autoptr(GError) error = NULL;
    g_assert_cmpint(fm_transfer_file(report, folder, FM_TRANSFER_COPY_OR_DUPLICATE, fixture->cancel,
                                    claim_copy_name, busy_name, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    assert_contents(report_path, "report data");
    assert_contents(busy_name, "claimed while copying");
    assert_contents(second, "report data");
    g_assert_cmpint(fm_transfer_file(report, folder, FM_TRANSFER_COPY_OR_DUPLICATE, fixture->cancel,
                                    NULL, NULL, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    assert_contents(third, "report data");

    g_assert_cmpint(fm_transfer_file(directory, folder, FM_TRANSFER_COPY_OR_DUPLICATE, fixture->cancel,
                                    NULL, NULL, &error), ==, FM_TRANSFER_DONE);
    g_assert_no_error(error);
    assert_contents(contents, "directory data");
    assert_contents(new_contents, "directory data");
    g_autofree char *duplicate = g_path_get_dirname(new_contents);
    assert_mode(directory_path, 0550);
    assert_mode(duplicate, 0550);

    g_autoptr(GFile) elsewhere = g_file_new_for_path(fixture->target_dir);
    g_autofree char *conflict = g_build_filename(fixture->target_dir, "report.txt", NULL);
    write_file(conflict, "existing destination");
    g_assert_cmpint(fm_transfer_file(report, elsewhere, FM_TRANSFER_COPY_OR_DUPLICATE, fixture->cancel,
                                    NULL, NULL, &error), ==, FM_TRANSFER_FAILED);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS);
    assert_contents(conflict, "existing destination");
}

static void delete_tree(Fixture *fixture, gconstpointer data)
{
    (void) data;
    g_autofree char *tree = g_build_filename(fixture->source_dir, "delete-me", NULL);
    g_autofree char *nested = g_build_filename(tree, "nested", NULL);
    g_autofree char *contents = g_build_filename(nested, "contents", NULL);
    g_autofree char *protected = g_build_filename(fixture->target_dir, "keep", NULL);
    g_autofree char *link = g_build_filename(nested, "link-outside", NULL);
    g_assert_cmpint(g_mkdir_with_parents(nested, 0700), ==, 0);
    write_file(contents, "remove this");
    write_file(protected, "keep this");
    g_assert_cmpint(symlink(fixture->target_dir, link), ==, 0);

    g_autoptr(GFile) folder = g_file_new_for_path(fixture->source_dir);
    g_autoptr(GFile) entry = g_file_new_for_path(tree);
    g_autoptr(GFileInfo) info = g_file_query_info(entry, FM_ITEM_ATTRIBUTES,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
    g_autoptr(GFile) selected = fm_selected_file(folder, info);
    g_autoptr(GError) error = NULL;
    g_assert_true(fm_delete_permanently(selected, &error));
    g_assert_no_error(error);
    g_assert_false(g_file_test(tree, G_FILE_TEST_EXISTS));
    assert_contents(protected, "keep this");
}

int main(int argc, char **argv)
{
    if (argc == 5 && g_str_equal(argv[1], "--interrupt"))
        return interruption_worker(argv[2], argv[3], argv[4]);

    g_autofree char *state = g_dir_make_tmp("filemote-test-state-XXXXXX", NULL);
    g_assert_nonnull(state);
    g_assert_true(g_setenv("XDG_STATE_HOME", state, TRUE));
    g_test_init(&argc, &argv, NULL);
    g_test_add("/transfer/copy-tree", Fixture, NULL, setup, copy_tree, teardown);
    g_test_add("/transfer/readonly-directory", Fixture, NULL, setup, readonly_directory, teardown);
    g_test_add("/transfer/readonly-conflict", Fixture, GINT_TO_POINTER(CONFLICT), setup, readonly_directory, teardown);
    g_test_add("/transfer/copy-mode-failed", Fixture, GINT_TO_POINTER(MODE_FAILURE), setup, directory_mode_failure, teardown);
    g_test_add("/transfer/copy-mode-replaced", Fixture, GINT_TO_POINTER(SWAP_PUBLISHED), setup, directory_mode_failure, teardown);
    g_test_add("/transfer/move-mode-failed", Fixture, GINT_TO_POINTER(CROSS_MODE_FAILURE), setup, directory_mode_failure, teardown);
    g_test_add("/transfer/move-mode-sync-failed", Fixture, GINT_TO_POINTER(CROSS_MODE_SYNC_FAILURE), setup, directory_mode_failure, teardown);
    g_test_add("/transfer/same-filesystem-move", Fixture, NULL, setup, move_item, teardown);
    g_test_add("/transfer/cross-filesystem-move", Fixture, GINT_TO_POINTER(CROSS_MOVE), setup, move_item, teardown);
    g_test_add("/transfer/cross-filesystem-sync-failed", Fixture, GINT_TO_POINTER(CROSS_MOVE_SYNC_FAILURE), setup, move_item, teardown);
    g_test_add("/transfer/cross-filesystem-retirement-failed", Fixture, GINT_TO_POINTER(CROSS_MOVE_RETIREMENT_FAILURE), setup, move_item, teardown);
    g_test_add("/transfer/no-rename-support", Fixture, NULL, setup, rename_fallback, teardown);
    g_test_add("/transfer/move-optional-error", Fixture, NULL, setup, move_optional_error, teardown);
    g_test_add("/transfer/late-conflict", Fixture, GINT_TO_POINTER(CONFLICT), setup, transfer_fault, teardown);
    g_test_add("/transfer/cancel", Fixture, GINT_TO_POINTER(CANCEL), setup, transfer_fault, teardown);
    g_test_add("/transfer/source-edited", Fixture, GINT_TO_POINTER(EDIT_SOURCE), setup, transfer_fault, teardown);
    g_test_add("/transfer/staging-corrupted", Fixture, GINT_TO_POINTER(DAMAGE_STAGE), setup, transfer_fault, teardown);
    g_test_add("/transfer/staging-sync-failed", Fixture, GINT_TO_POINTER(IO_FAILURE), setup, transfer_fault, teardown);
    g_test_add("/transfer/final-sync-failed", Fixture, GINT_TO_POINTER(FINAL_SYNC_FAILURE), setup, transfer_fault, teardown);
    g_test_add("/transfer/partial-copy-no-space", Fixture, GINT_TO_POINTER(NO_SPACE), setup, transfer_fault, teardown);
    g_test_add("/transfer/short-write", Fixture, NULL, setup, short_write, teardown);
    g_test_add("/transfer/cancel-write", Fixture, GINT_TO_POINTER(CANCEL_WRITE), setup, transfer_fault, teardown);
    g_test_add("/transfer/copy-writeback-failed", Fixture, GINT_TO_POINTER(WRITEBACK_FAILURE), setup, transfer_fault, teardown);
    g_test_add("/transfer/copy-close-failed", Fixture, GINT_TO_POINTER(CLOSE_FAILURE), setup, transfer_fault, teardown);
    g_test_add("/transfer/move-writeback-failed", Fixture, GINT_TO_POINTER(WRITEBACK_FAILURE), setup, writer_failure, teardown);
    g_test_add("/transfer/move-close-failed", Fixture, GINT_TO_POINTER(CLOSE_FAILURE), setup, writer_failure, teardown);
    g_test_add("/transfer/interrupted-copy-retry", Fixture, NULL, setup, interrupted_copy, teardown);
    g_test_add("/transfer/cross-filesystem-directory", Fixture, GINT_TO_POINTER(CROSS_MOVE), setup, move_directory, teardown);
    g_test_add("/transfer/cross-filesystem-late-edit", Fixture, GINT_TO_POINTER(CROSS_MOVE_EDIT), setup, move_directory, teardown);
    g_test_add("/transfer/restart-revalidates-published-tree", Fixture, GINT_TO_POINTER(CROSS_MOVE_INTERRUPT), setup, move_directory, teardown);
    g_test_add("/transfer/move-nested-hard-links", Fixture, NULL, setup, move_nested_links, teardown);
    g_test_add("/transfer/move-hard-links-unsupported", Fixture, GINT_TO_POINTER(CROSS_LINK_UNSUPPORTED), setup, move_nested_links, teardown);
    g_test_add("/transfer/move-hard-links-split", Fixture, GINT_TO_POINTER(CROSS_LINK_SPLIT), setup, move_nested_links, teardown);
    g_test_add("/transfer/first-delete-failed", Fixture, GINT_TO_POINTER(FIRST_DELETE_FAILURE), setup, move_cleanup_failure, teardown);
    g_test_add("/transfer/later-delete-failed", Fixture, GINT_TO_POINTER(LATER_DELETE_FAILURE), setup, move_cleanup_failure, teardown);
    g_test_add("/transfer/cleanup-optional-error", Fixture, GINT_TO_POINTER(EDIT_AFTER_UNLINK), setup, move_cleanup_failure, teardown);
    g_test_add("/transfer/rollback-conflict", Fixture, GINT_TO_POINTER(ROLLBACK_CONFLICT), setup, move_cleanup_failure, teardown);
#ifdef STATX_MNT_ID
    g_test_add("/transfer/mount-before-copy", Fixture, GINT_TO_POINTER(MOUNT_BEFORE_COPY), setup, move_mount_boundary, teardown);
    g_test_add("/transfer/mount-while-held", Fixture, GINT_TO_POINTER(MOUNT_WHILE_HELD), setup, move_mount_boundary, teardown);
    g_test_add("/transfer/mount-during-verification", Fixture, GINT_TO_POINTER(MOUNT_DURING_VERIFY), setup, move_mount_boundary, teardown);
    g_test_add("/transfer/mount-unknown", Fixture, GINT_TO_POINTER(MOUNT_UNKNOWN), setup, move_mount_boundary, teardown);
    g_test_add("/transfer/mount-after-unlink", Fixture, GINT_TO_POINTER(MOUNT_AFTER_UNLINK), setup, move_mount_boundary, teardown);
#endif
    g_test_add("/transfer/move-link-across-mounts", Fixture, NULL, setup, move_link, teardown);
    g_test_add("/transfer/duplicate-in-place", Fixture, NULL, setup, duplicate_in_place, teardown);
    g_test_add("/delete/tree-preserves-link-target", Fixture, NULL, setup, delete_tree, teardown);
    int status = g_test_run();
    remove_fixture(state);
    return status;
}
