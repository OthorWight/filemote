#define _GNU_SOURCE
#include "transfer.h"
#include "uri.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gio/gfiledescriptorbased.h>
#include <glib/gstdio.h>
#include <limits.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define SNAPSHOT_ATTRIBUTES FM_ITEM_ATTRIBUTES ",unix::is-mountpoint"
#define COPY_FLAGS (G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_ALL_METADATA)

typedef struct {
    GCancellable *cancellable;
    FmTransferProgress progress;
    gpointer data;
    GFileInfo *staging;
    guint64 source_mount; /* Source parent's mount for staged native moves. */
} Transfer;

typedef struct {
    Transfer *transfer;
    GFile *file;
} CopyProgress;

typedef struct {
    GFile *source, *destination;
    GFileInfo *original, *copied;
} VerifiedItem;

typedef struct {
    GChecksum *checksum;
    GPtrArray *items;
    gboolean allow_removed;
    GHashTable *source_links, *destination_links;
    guint regular_index;
} Verification;

static void verified_item_free(gpointer data)
{
    VerifiedItem *item = data;
    g_object_unref(item->source);
    g_object_unref(item->destination);
    g_object_unref(item->original);
    g_object_unref(item->copied);
    g_free(item);
}

static void close_fd(int *fd)
{
    if (*fd >= 0)
        close(*fd);
}

typedef int FileDescriptor;
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(FileDescriptor, close_fd)

static void report_progress(Transfer *transfer, GFile *file, FmTransferPhase phase,
                            goffset current, goffset total)
{
    if (transfer->progress)
        transfer->progress(file, phase, current, total, transfer->data);
}

static void copy_progress(goffset current, goffset total, gpointer data)
{
    CopyProgress *copy = data;
    report_progress(copy->transfer, copy->file, FM_TRANSFER_COPYING, current, total);
}

static gboolean io_error(GError **error, int code, const char *action)
{
    g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), "%s: %s", action, g_strerror(code));
    return FALSE;
}

static guint64 mount_id(int fd)
{
#ifdef STATX_MNT_ID
    struct statx status;
    if (statx(fd, "", AT_EMPTY_PATH, STATX_MNT_ID, &status) == 0 && (status.stx_mask & STATX_MNT_ID))
        return status.stx_mnt_id;
#endif
    g_autofree char *path = g_strdup_printf("/proc/self/fdinfo/%d", fd);
    g_autofree char *contents = NULL;
    if (!g_file_get_contents(path, &contents, NULL, NULL))
        return 0;
    const char *field = strstr(contents, "\nmnt_id:");
    return field ? g_ascii_strtoull(field + strlen("\nmnt_id:"), NULL, 10) : 0;
}

static gboolean check_move_mount(int fd, guint64 expected, GError **error)
{
    guint64 actual = mount_id(fd);
    if (expected && actual == expected)
        return TRUE;
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                        expected && actual ? "The source contains a mount point. The move was stopped."
                                           : "Could not verify the source mount. The move was stopped.");
    return FALSE;
}

static gboolean check_source_mount(GFile *source, guint64 expected, GError **error)
{
    /* O_PATH with O_NOFOLLOW inspects a link itself, even if its target is on another mount. */
    g_auto(FileDescriptor) fd = open(g_file_peek_path(source), O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return io_error(error, errno, "Could not inspect the source mount");
    return check_move_mount(fd, expected, error);
}

static gboolean source_changed(GError **error)
{
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "An item changed during transfer.");
    return FALSE;
}

static GFileInfo *snapshot(Transfer *transfer, GFile *file, GError **error)
{
    return g_file_query_info(file, SNAPSHOT_ATTRIBUTES, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                             transfer->cancellable, error);
}

static const char *item_id(GFileInfo *info)
{
    return g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_ID_FILE);
}

static gboolean matches_snapshot(GFileInfo *before, GFileInfo *after, gboolean link_removed)
{
    const char *const attributes[] = {
        "standard::type", "standard::size", "standard::symlink-target", "id::file", "unix::mode",
        "time::modified", "time::modified-usec", "time::modified-nsec"
    };
    for (guint i = 0; i < G_N_ELEMENTS(attributes); i++) {
        g_autofree char *left = g_file_info_get_attribute_as_string(before, attributes[i]);
        g_autofree char *right = g_file_info_get_attribute_as_string(after, attributes[i]);
        if (g_strcmp0(left, right) != 0)
            return FALSE;
    }
    /* Unlinking a sibling hard link updates ctime and can also change the etag. */
    return link_removed ||
           (g_strcmp0(g_file_info_get_attribute_string(before, G_FILE_ATTRIBUTE_ETAG_VALUE),
                      g_file_info_get_attribute_string(after, G_FILE_ATTRIBUTE_ETAG_VALUE)) == 0 &&
            g_file_info_get_attribute_uint64(before, "time::changed") == g_file_info_get_attribute_uint64(after, "time::changed") &&
            g_file_info_get_attribute_uint32(before, "time::changed-usec") == g_file_info_get_attribute_uint32(after, "time::changed-usec") &&
            g_file_info_get_attribute_uint32(before, "time::changed-nsec") == g_file_info_get_attribute_uint32(after, "time::changed-nsec"));
}

GFile *fm_selected_file(GFile *folder, GFileInfo *entry)
{
    GFile *file = g_file_get_child(folder, g_file_info_get_name(entry));
    g_object_set_data_full(G_OBJECT(file), "filemote-selection", g_object_ref(entry), g_object_unref);
    return file;
}

static GFileInfo *selected_info(GFile *file)
{
    return g_object_get_data(G_OBJECT(file), "filemote-selection");
}

static gboolean same_inode(GFileInfo *entry, guint64 device, guint64 inode)
{
    return g_file_info_has_attribute(entry, G_FILE_ATTRIBUTE_UNIX_DEVICE) &&
           g_file_info_has_attribute(entry, G_FILE_ATTRIBUTE_UNIX_INODE) &&
           g_file_info_get_attribute_uint32(entry, G_FILE_ATTRIBUTE_UNIX_DEVICE) == device &&
           g_file_info_get_attribute_uint64(entry, G_FILE_ATTRIBUTE_UNIX_INODE) == inode;
}

gboolean fm_selection_matches(GFile *selected, GFileInfo *current)
{
    GFileInfo *before = selected_info(selected);
    if (!before || !current)
        return FALSE;

    const char *id = g_file_info_get_attribute_string(before, G_FILE_ATTRIBUTE_ID_FILE);
    const char *etag = g_file_info_get_attribute_string(before, G_FILE_ATTRIBUTE_ETAG_VALUE);
    gboolean native = g_file_is_native(selected);
    if (native) {
        if (!g_file_info_has_attribute(current, G_FILE_ATTRIBUTE_UNIX_DEVICE) ||
            !g_file_info_has_attribute(current, G_FILE_ATTRIBUTE_UNIX_INODE) ||
            !same_inode(before, g_file_info_get_attribute_uint32(current, G_FILE_ATTRIBUTE_UNIX_DEVICE),
                        g_file_info_get_attribute_uint64(current, G_FILE_ATTRIBUTE_UNIX_INODE)))
            return FALSE;
    } else if ((!id || !*id) && (!etag || !*etag)) {
        /* A name, size and timestamp alone do not identify a remote object. */
        return FALSE;
    }
    if (g_strcmp0(g_file_info_get_attribute_string(before, G_FILE_ATTRIBUTE_ID_FILESYSTEM),
                  g_file_info_get_attribute_string(current, G_FILE_ATTRIBUTE_ID_FILESYSTEM)) != 0 ||
        g_file_info_get_attribute_uint64(before, G_FILE_ATTRIBUTE_TIME_CREATED) !=
            g_file_info_get_attribute_uint64(current, G_FILE_ATTRIBUTE_TIME_CREATED) ||
        g_file_info_get_attribute_uint32(before, G_FILE_ATTRIBUTE_TIME_CREATED_NSEC) !=
            g_file_info_get_attribute_uint32(current, G_FILE_ATTRIBUTE_TIME_CREATED_NSEC))
        return FALSE;

    /* Batch removal can change ctime on another selected hard link. */
    guint32 links = g_file_info_get_attribute_uint32(current, G_FILE_ATTRIBUTE_UNIX_NLINK);
    gboolean fewer_links = native && links && g_file_info_get_file_type(before) == G_FILE_TYPE_REGULAR &&
        g_file_info_get_attribute_uint32(before, G_FILE_ATTRIBUTE_UNIX_NLINK) > links;
    return matches_snapshot(before, current, fewer_links);
}

static gboolean selection_changed(GError **error)
{
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                        "The selected item changed or its identity could not be verified. Refresh and select it again.");
    return FALSE;
}

static gboolean check_selection_at(GFile *selected, GFile *entry, GError **error)
{
    g_autoptr(GFileInfo) current = g_file_query_info(entry, FM_ITEM_ATTRIBUTES,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, error);
    return current && (fm_selection_matches(selected, current) || selection_changed(error));
}

gboolean fm_check_selection(GFile *selected, GError **error)
{
    return check_selection_at(selected, selected, error);
}

static gboolean unchanged(Transfer *transfer, GFile *file, GFileInfo *before, GError **error)
{
    g_autoptr(GFileInfo) after = snapshot(transfer, file, error);
    return after && (matches_snapshot(before, after, FALSE) || source_changed(error));
}

static gboolean sync_fd(int fd, GError **error)
{
    int status;
    do {
        status = fsync(fd);
    } while (status < 0 && errno == EINTR);
    return status == 0 || io_error(error, errno, "Could not sync the transfer to storage");
}

static gboolean copy_data(GFileInputStream *input, int fd, goffset size, CopyProgress *progress, GError **error)
{
    GCancellable *cancel = progress->transfer->cancellable;
    /* Keep the local copy-on-write fast path when both files support it. */
    if (G_IS_FILE_DESCRIPTOR_BASED(input)) {
        int source_fd = g_file_descriptor_based_get_fd(G_FILE_DESCRIPTOR_BASED(input));
        if (ioctl(fd, FICLONE, source_fd) == 0) {
            copy_progress(size, size, progress);
            return TRUE;
        }
        if (errno != EOPNOTSUPP && errno != EXDEV && errno != ENOTTY && errno != EINVAL &&
            errno != ENOSYS && errno != EPERM)
            return io_error(error, errno, "Could not clone the file");
    }

    char buffer[128 * 1024];
    goffset copied = 0;
    for (;;) {
        gssize count = g_input_stream_read(G_INPUT_STREAM(input), buffer, sizeof buffer, cancel, error);
        if (count <= 0)
            return count == 0;
        for (gssize offset = 0; offset < count;) {
            if (g_cancellable_set_error_if_cancelled(cancel, error))
                return FALSE;
            ssize_t written = write(fd, buffer + offset, count - offset);
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0)
                return io_error(error, written ? errno : EIO, "Could not write the staged file");
            offset += written;
        }
        copied += count;
        copy_progress(copied, size, progress);
    }
}

static gboolean copy_regular(CopyProgress *progress, GFile *destination, goffset size, GError **error)
{
    GCancellable *cancel = progress->transfer->cancellable;
    g_autoptr(GFileInputStream) input = g_file_read(progress->file, cancel, error);
    if (!input)
        return FALSE;
    g_auto(FileDescriptor) fd = open(g_file_peek_path(destination),
                                     O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return io_error(error, errno, "Could not create the staged file");
    if (!copy_data(input, fd, size, progress, error) ||
        !g_input_stream_close(G_INPUT_STREAM(input), cancel, error))
        return FALSE;

    /* Match GIO's best-effort metadata copy, including attributes such as
     * ownership that the destination may not allow us to set. */
    g_file_copy_attributes(progress->file, destination, COPY_FLAGS, cancel, NULL);
    /* A descriptor reopened for verification can miss earlier writeback
     * errors. Sync and check close on the writer before leaving this stage. */
    if (g_cancellable_set_error_if_cancelled(cancel, error) || !sync_fd(fd, error))
        return FALSE;
    int status = close(fd);
    fd = -1;
    return status == 0 || io_error(error, errno, "Could not close the staged file");
}

/* Only the root crosses a directory boundary at publication. Keep a handle
 * to that directory so a later name replacement cannot redirect chmod. */
typedef struct {
    int fd;
    mode_t mode;
} DirectoryMode;

static gboolean copy_directory_attributes(Transfer *transfer, GFile *source, GFile *destination,
                                          DirectoryMode *root, GError **error)
{
    g_autoptr(GError) failure = NULL;
    g_autofree char *attributes = g_file_build_attribute_list_for_copy(destination, G_FILE_COPY_NONE,
        transfer->cancellable, &failure);
    if (failure) {
        g_propagate_error(error, g_steal_pointer(&failure));
        return FALSE;
    }
    if (!attributes)
        return TRUE;

    g_autoptr(GFileInfo) info = g_file_query_info(source, attributes, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
        transfer->cancellable, error);
    if (!info)
        return FALSE;
    /* GIO includes size for copy progress, even though directory size is read-only. */
    g_file_info_remove_attribute(info, G_FILE_ATTRIBUTE_STANDARD_SIZE);
    if (root && g_file_info_has_attribute(info, G_FILE_ATTRIBUTE_UNIX_MODE)) {
        mode_t mode = g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_MODE);
        if (!(mode & S_IWUSR)) {
            root->fd = open(g_file_peek_path(destination), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (root->fd < 0)
                return io_error(error, errno, "Could not open the staged folder");
            root->mode = mode & 07777;
            /* Linux can require write access to update ".." during rename. */
            g_file_info_set_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_MODE, 0700);
        }
    }
    return g_file_set_attributes_from_info(destination, info, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
        transfer->cancellable, error);
}

static gboolean stage_regular(CopyProgress *progress, GFileInfo *info, GFile *destination,
                              GHashTable *links, GError **error)
{
    goffset size = g_file_info_get_size(info);
    if (!links || g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_NLINK) < 2)
        return copy_regular(progress, destination, size, error);

    /* Native GIO file IDs identify the device and inode. Only link within
     * this private stage, even when the source has names outside the move. */
    const char *id = item_id(info);
    if (!id) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Cannot identify a hard-linked file.");
        return FALSE;
    }
    GFile *first = g_hash_table_lookup(links, id);
    if (!first) {
        if (!copy_regular(progress, destination, size, error))
            return FALSE;
        g_hash_table_insert(links, g_strdup(id), g_object_ref(destination));
        return TRUE;
    }
    if (g_cancellable_set_error_if_cancelled(progress->transfer->cancellable, error))
        return FALSE;
    if (linkat(AT_FDCWD, g_file_peek_path(first), AT_FDCWD, g_file_peek_path(destination), 0) != 0)
        return io_error(error, errno, "Could not preserve a hard link at the destination");
    copy_progress(size, size, progress);
    return TRUE;
}

static gboolean copy_tree(Transfer *transfer, GFile *source, GFile *destination, DirectoryMode *root,
                          GHashTable *links, GError **error)
{
    if (transfer->source_mount && !check_source_mount(source, transfer->source_mount, error))
        return FALSE;
    g_autoptr(GFileInfo) info = snapshot(transfer, source, error);
    if (!info)
        return FALSE;

    CopyProgress progress = { transfer, source };
    GFileType type = g_file_info_get_file_type(info);
    if (type == G_FILE_TYPE_REGULAR || type == G_FILE_TYPE_SYMBOLIC_LINK) {
        goffset size = g_file_info_get_size(info);
        copy_progress(0, size, &progress);
        gboolean copied = type == G_FILE_TYPE_REGULAR ?
            stage_regular(&progress, info, destination, links, error) :
            g_file_copy(source, destination, COPY_FLAGS, transfer->cancellable, copy_progress, &progress, error);
        return copied && unchanged(transfer, source, info, error);
    }
    if (type != G_FILE_TYPE_DIRECTORY) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "This type of file cannot be copied safely.");
        return FALSE;
    }

    const char *id = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_ID_FILE);
    const char *staging_id = g_file_info_get_attribute_string(transfer->staging, G_FILE_ATTRIBUTE_ID_FILE);
    /* The same NAS share can be exposed through two backends with different IDs. */
    if ((id && g_strcmp0(id, staging_id) == 0) ||
        g_strcmp0(g_file_info_get_name(info), g_file_info_get_name(transfer->staging)) == 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE, "The destination is inside the source folder.");
        return FALSE;
    }

    g_autoptr(GFileEnumerator) children = g_file_enumerate_children(source, G_FILE_ATTRIBUTE_STANDARD_NAME,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, transfer->cancellable, error);
    if (!children || !g_file_make_directory(destination, transfer->cancellable, error))
        return FALSE;

    g_autoptr(GError) read_error = NULL;
    GFileInfo *child;
    while ((child = g_file_enumerator_next_file(children, transfer->cancellable, &read_error))) {
        g_autoptr(GFileInfo) child_info = child;
        const char *name = g_file_info_get_name(child_info);
        g_autoptr(GFile) from = g_file_get_child(source, name);
        g_autoptr(GFile) to = g_file_get_child(destination, name);
        if (!copy_tree(transfer, from, to, NULL, links, error))
            return FALSE;
    }

    if (read_error) {
        g_propagate_error(error, g_steal_pointer(&read_error));
        return FALSE;
    }
    return g_file_enumerator_close(children, transfer->cancellable, error) &&
           copy_directory_attributes(transfer, source, destination, root, error) &&
           unchanged(transfer, source, info, error);
}

static gboolean sync_directory(GFile *directory, GError **error)
{
    g_autofree char *path = g_file_get_path(directory);
    int fd = g_open(path, O_RDONLY | O_CLOEXEC | O_DIRECTORY, 0);
    if (fd < 0)
        return io_error(error, errno, "Could not open the folder for syncing");
    gboolean synced = sync_fd(fd, error);
    close(fd);
    return synced;
}

static void hash_text(GChecksum *checksum, const char *text)
{
    if (!checksum)
        return;
    const gsize length = strlen(text);
    guint64 encoded = GUINT64_TO_BE(length);
    g_checksum_update(checksum, (const guchar *) &encoded, sizeof encoded);
    g_checksum_update(checksum, (const guchar *) text, length);
}

static gboolean compare_contents(Transfer *transfer, GFile *source, GFile *destination, goffset total,
                                 Verification *verification, GError **error)
{
    GChecksum *checksum = verification->checksum;
    g_autoptr(GFileInputStream) from = source ? g_file_read(source, transfer->cancellable, error) : NULL;
    if (source && !from)
        return FALSE;
    g_autoptr(GFileInputStream) to = g_file_read(destination, transfer->cancellable, error);
    if (!to)
        return FALSE;

    /* Re-sync published files before removing originals, including on restart. */
    if (verification->items) {
        if (!G_IS_FILE_DESCRIPTOR_BASED(to)) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "The destination cannot confirm writes to storage.");
            return FALSE;
        }
        if (!sync_fd(g_file_descriptor_based_get_fd(G_FILE_DESCRIPTOR_BASED(to)), error))
            return FALSE;
    }

    char left[128 * 1024], right[128 * 1024];
    goffset verified = 0;
    gsize ncopy;
    do {
        report_progress(transfer, source ? source : destination, FM_TRANSFER_VERIFYING, verified, total);
        if (!g_input_stream_read_all(G_INPUT_STREAM(to), right, sizeof right, &ncopy, transfer->cancellable, error))
            return FALSE;
        if (from) {
            gsize nread;
            if (!g_input_stream_read_all(G_INPUT_STREAM(from), left, sizeof left, &nread, transfer->cancellable, error))
                return FALSE;
            if (nread != ncopy || memcmp(left, right, nread) != 0) {
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Verification found different file contents.");
                return FALSE;
            }
        }
        if (checksum)
            g_checksum_update(checksum, (const guchar *) right, ncopy);
        verified += ncopy;
    } while (ncopy);

    return (!from || g_input_stream_close(G_INPUT_STREAM(from), transfer->cancellable, error)) &&
           g_input_stream_close(G_INPUT_STREAM(to), transfer->cancellable, error);
}

static gboolean verify_tree(Transfer *transfer, GFile *source, GFile *destination,
                            Verification *verification, GError **error);

static gint compare_names(gconstpointer a, gconstpointer b)
{
    return strcmp(*(char *const *) a, *(char *const *) b);
}

static gboolean verify_children(Transfer *transfer, GFile *source, GFile *destination,
                                Verification *verification, GError **error)
{
    g_autoptr(GFileEnumerator) children = g_file_enumerate_children(destination, G_FILE_ATTRIBUTE_STANDARD_NAME,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, transfer->cancellable, error);
    if (!children)
        return FALSE;

    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GError) read_error = NULL;
    GFileInfo *child;
    while ((child = g_file_enumerator_next_file(children, transfer->cancellable, &read_error))) {
        g_autoptr(GFileInfo) child_info = child;
        g_ptr_array_add(names, g_strdup(g_file_info_get_name(child_info)));
    }
    if (read_error) {
        g_propagate_error(error, g_steal_pointer(&read_error));
        return FALSE;
    }
    if (!g_file_enumerator_close(children, transfer->cancellable, error))
        return FALSE;

    g_ptr_array_sort(names, compare_names);
    g_autoptr(GHashTable) matched_names = g_hash_table_new(g_str_hash, g_str_equal);
    for (guint i = 0; i < names->len; i++) {
        const char *name = g_ptr_array_index(names, i);
        g_hash_table_add(matched_names, (gpointer) name);
        g_autoptr(GFile) from = source ? g_file_get_child(source, name) : NULL;
        g_autoptr(GFile) to = g_file_get_child(destination, name);
        if (!verify_tree(transfer, from, to, verification, error))
            return FALSE;
    }
    if (!source)
        return sync_directory(destination, error);

    /* A new source entry may have appeared after the copy pass. */
    g_autoptr(GFileEnumerator) originals = g_file_enumerate_children(source, G_FILE_ATTRIBUTE_STANDARD_NAME,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, transfer->cancellable, error);
    if (!originals)
        return FALSE;
    while ((child = g_file_enumerator_next_file(originals, transfer->cancellable, &read_error))) {
        g_autoptr(GFileInfo) child_info = child;
        if (!g_hash_table_contains(matched_names, g_file_info_get_name(child_info)))
            return source_changed(error);
    }
    if (read_error) {
        g_propagate_error(error, g_steal_pointer(&read_error));
        return FALSE;
    }
    return g_file_enumerator_close(originals, transfer->cancellable, error) &&
           sync_directory(destination, error);
}

/* Use the first name's position in the sorted walk. Inodes differ across
 * filesystems and a restart may find some original names already removed. */
static guint previous_link(GHashTable *links, GFileInfo *info, guint index)
{
    const char *id = item_id(info);
    if (!id || g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_UNIX_NLINK) < 2)
        return 0;
    guint first = GPOINTER_TO_UINT(g_hash_table_lookup(links, id));
    if (!first)
        g_hash_table_insert(links, g_strdup(id), GUINT_TO_POINTER(index));
    return first;
}

static gboolean verify_tree(Transfer *transfer, GFile *source, GFile *destination,
                            Verification *verification, GError **error)
{
    g_autoptr(GError) source_error = NULL;
    g_autoptr(GFileInfo) original = source ? snapshot(transfer, source, &source_error) : NULL;
    if (source && !original) {
        if (!verification->allow_removed || !g_error_matches(source_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)) {
            g_propagate_error(error, g_steal_pointer(&source_error));
            return FALSE;
        }
        source = NULL;
    }
    if (source && transfer->source_mount && !check_source_mount(source, transfer->source_mount, error))
        return FALSE;
    g_autoptr(GFileInfo) copied = snapshot(transfer, destination, error);
    if (!copied)
        return FALSE;

    GFileType type = g_file_info_get_file_type(copied);
    if (original && (type != g_file_info_get_file_type(original) ||
        (type == G_FILE_TYPE_REGULAR && g_file_info_get_size(original) != g_file_info_get_size(copied)) ||
        (type == G_FILE_TYPE_SYMBOLIC_LINK && g_strcmp0(g_file_info_get_symlink_target(original),
                                                     g_file_info_get_symlink_target(copied)) != 0))) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Verification found a different file type, size, or link target.");
        return FALSE;
    }

    GChecksum *checksum = verification->checksum;
    if (checksum) {
        g_autofree char *name = g_file_get_basename(destination);
        hash_text(checksum, name);
    }
    switch (type) {
    case G_FILE_TYPE_DIRECTORY:
        hash_text(checksum, "directory");
        if (!verify_children(transfer, source, destination, verification, error))
            return FALSE;
        hash_text(checksum, "");
        break;
    case G_FILE_TYPE_REGULAR: {
        goffset size = g_file_info_get_size(copied);
        if (checksum) {
            guint index = ++verification->regular_index;
            guint first = previous_link(verification->destination_links, copied, index);
            if (verification->source_links && first != previous_link(verification->source_links, original, index)) {
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                    "The destination hard links do not match the source.");
                return FALSE;
            }
            /* Preserve the old journal digest when no two names share an inode. */
            if (first) {
                hash_text(checksum, "hardlink");
                guint64 position = GUINT64_TO_BE(first);
                g_checksum_update(checksum, (const guchar *) &position, sizeof position);
            }
            hash_text(checksum, "file");
            guint64 encoded = GUINT64_TO_BE(size);
            g_checksum_update(checksum, (const guchar *) &encoded, sizeof encoded);
        }
        if (!compare_contents(transfer, source, destination, size, verification, error))
            return FALSE;
        break;
    }
    case G_FILE_TYPE_SYMBOLIC_LINK: {
        const char *target = g_file_info_get_symlink_target(copied);
        if (!target) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Could not verify the link target.");
            return FALSE;
        }
        hash_text(checksum, "link");
        hash_text(checksum, target);
        break;
    }
    default:
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "This file type cannot be verified.");
        return FALSE;
    }
    if (!unchanged(transfer, destination, copied, error)) {
        g_prefix_error(error, "The destination copy changed during verification. ");
        return FALSE;
    }
    if (!source)
        return TRUE;
    if (!unchanged(transfer, source, original, error))
        return FALSE;
    if (verification->items) {
        VerifiedItem *item = g_new(VerifiedItem, 1);
        *item = (VerifiedItem) { g_object_ref(source), g_object_ref(destination),
                                g_steal_pointer(&original), g_steal_pointer(&copied) };
        g_ptr_array_add(verification->items, item);
    }
    return TRUE;
}

static gboolean verify_transfer(Transfer *transfer, GFile *source, GFile *destination, GChecksum *checksum,
                                GPtrArray *items, gboolean resume, GError **error)
{
    g_autoptr(GHashTable) originals = transfer->source_mount && !resume ?
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL) : NULL;
    g_autoptr(GHashTable) copies = checksum ? g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL) : NULL;
    Verification verification = { checksum, items, resume, originals, copies, 0 };
    return verify_tree(transfer, source, destination, &verification, error);
}

static gboolean cleanup_stage(GFile *file)
{
    if (g_file_query_file_type(file, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL) == G_FILE_TYPE_DIRECTORY) {
        g_autofree char *path = g_file_get_path(file);
        int fd = g_open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
        if (fd >= 0) {
            fchmod(fd, 0700);
            close(fd);
        }
        g_autoptr(GFileEnumerator) children = g_file_enumerate_children(file, G_FILE_ATTRIBUTE_STANDARD_NAME,
            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
        GFileInfo *child;
        while (children && (child = g_file_enumerator_next_file(children, NULL, NULL))) {
            g_autoptr(GFileInfo) child_info = child;
            g_autoptr(GFile) descendant = g_file_enumerator_get_child(children, child_info);
            cleanup_stage(descendant);
        }
    }
    g_autoptr(GError) error = NULL;
    return g_file_delete(file, NULL, &error) || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
}

static gboolean inside_source(GFile *source, GFile *folder, const char *source_path, const char *folder_path)
{
    if (g_file_equal(source, folder) || g_file_has_prefix(folder, source))
        return TRUE;
    if (!source_path)
        return FALSE;

    g_autofree char *actual_source = realpath(source_path, NULL);
    g_autofree char *actual_folder = realpath(folder_path, NULL);
    if (!actual_source || !actual_folder)
        return FALSE;
    g_autoptr(GFile) from = g_file_new_for_path(actual_source);
    g_autoptr(GFile) to = g_file_new_for_path(actual_folder);
    return g_file_equal(from, to) || g_file_has_prefix(to, from);
}

static gboolean unsupported_rename(int code)
{
    return code == EINVAL || code == ENOSYS || code == EOPNOTSUPP;
}

static gboolean publish_output(int staging_fd, int folder_fd, const char *name, const char *target,
                               GFileType type, GError **error)
{
    if (renameat2(staging_fd, name, folder_fd, target, RENAME_NOREPLACE) == 0)
        return TRUE;

    int code = errno;
    if (unsupported_rename(code)) {
        /* Linking a verified regular file publishes it exclusively on filesystems
         * that support hard links but cannot do a no-replace rename. */
        if (type != G_FILE_TYPE_REGULAR) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                "The destination cannot publish this item without risking an overwrite.");
            return FALSE;
        }
        if (linkat(staging_fd, name, folder_fd, target, 0) == 0)
            return TRUE;
        code = errno;
    }
    return io_error(error, code, "Could not publish the finished item");
}

static char *publish_numbered(int staging_fd, const char *staged, int folder_fd, const char *name, GFileType type,
                              gboolean copy_suffix, GCancellable *cancellable, GError **error)
{
    long limit = fpathconf(folder_fd, _PC_NAME_MAX);
    gsize name_limit = limit > 0 ? (gsize) limit : NAME_MAX;
    const char *extension = type == G_FILE_TYPE_DIRECTORY ? NULL : strrchr(name, '.');
    if (!extension || extension == name || !extension[1])
        extension = name + strlen(name);
    gboolean utf8 = g_utf8_validate(name, -1, NULL);

    for (guint index = copy_suffix ? 1 : 2; index != 0; index++) {
        if (g_cancellable_set_error_if_cancelled(cancellable, error))
            return NULL;

        g_autofree char *suffix = !copy_suffix ? g_strdup_printf(" (%u)", index) :
            index == 1 ? g_strdup(" (copy)") : g_strdup_printf(" (copy %u)", index);
        gsize suffix_length = strlen(suffix);
        if (suffix_length >= name_limit) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FILENAME_TOO_LONG, "The output name is too long.");
            return NULL;
        }
        const char *end = strlen(extension) < name_limit - suffix_length ? extension : name + strlen(name);
        gsize kept = MIN((gsize) (end - name), name_limit - suffix_length - strlen(end));
        if (utf8) {
            while (kept && ((guchar) name[kept] & 0xc0) == 0x80)
                kept--;
        }
        g_autofree char *stem = g_strndup(name, kept);
        g_autofree char *target = g_strconcat(stem, suffix, end, NULL);
        g_autoptr(GError) failure = NULL;
        if (publish_output(staging_fd, folder_fd, staged, target, type, &failure))
            return g_steal_pointer(&target);
        /* Use the publish result, since another process can claim the name at any time. */
        if (!g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_EXISTS)) {
            g_propagate_error(error, g_steal_pointer(&failure));
            return NULL;
        }
    }
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "No unused output name was available.");
    return NULL;
}

static gboolean directory_matches(int parent, const char *name, int fd, int flags)
{
    struct stat expected, found;
    return fstat(fd, &expected) == 0 && fstatat(parent, name, &found, flags) == 0 &&
           expected.st_dev == found.st_dev && expected.st_ino == found.st_ino;
}

static gboolean clear_stage(GFile *staged, int folder_fd, const char *stage_name, int staging_fd,
                            const char *folder_path, GError **error)
{
    if (cleanup_stage(staged) && directory_matches(folder_fd, stage_name, staging_fd, AT_SYMLINK_NOFOLLOW) &&
        unlinkat(folder_fd, stage_name, AT_REMOVEDIR) == 0)
        return TRUE;

    g_autofree char *visible = g_build_filename(folder_path, stage_name, NULL);
    if (error && *error)
        g_prefix_error(error, "Staging could not be cleaned up at %s. ", visible);
    else
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Staging could not be cleaned up at %s.", visible);
    return FALSE;
}

typedef struct {
    char *folder_path, *path;
    const char *name;
    int folder_fd, fd;
} OutputStage;

static void output_stage_close(OutputStage *stage)
{
    close_fd(&stage->fd);
    close_fd(&stage->folder_fd);
    g_free(stage->path);
    g_free(stage->folder_path);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(OutputStage, output_stage_close)

static gboolean open_destination(OutputStage *stage, GError **error)
{
    if (!stage->folder_path) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "Open the destination through its mounted filesystem path to write it safely.");
        return FALSE;
    }
    stage->folder_fd = g_open(stage->folder_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    return stage->folder_fd >= 0 || io_error(error, errno, "Could not open the destination folder");
}

static gboolean open_stage(OutputStage *stage, const char *prefix, GError **error)
{
    stage->path = g_strdup_printf("/proc/self/fd/%d/%sXXXXXX", stage->folder_fd, prefix);
    if (!g_mkdtemp(stage->path))
        return io_error(error, errno, "Could not create a private staging folder");

    stage->name = strrchr(stage->path, '/') + 1;
    stage->fd = openat(stage->folder_fd, stage->name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (stage->fd >= 0)
        return TRUE;

    int code = errno;
    unlinkat(stage->folder_fd, stage->name, AT_REMOVEDIR);
    return io_error(error, code, "Could not open the private staging folder");
}

#define MOVE_STATE "moves-v1"
#define MOVE_PREFIX ".filemote-move-"

static char *move_state_path(void)
{
    return g_build_filename(g_get_user_state_dir(), "filemote", MOVE_STATE, NULL);
}

static gboolean move_record_name(const char *name)
{
    if (strlen(name) != 40 || !g_str_has_suffix(name, ".ini"))
        return FALSE;
    g_autofree char *token = g_strndup(name, 36);
    return g_uuid_string_is_valid(token);
}

static char *holding_name(const char *record)
{
    return g_strdup_printf(MOVE_PREFIX "%.36s", record);
}

static GFile *file_at(int fd, const char *name)
{
    g_autofree char *path = g_strdup_printf("/proc/self/fd/%d/%s", fd, name);
    return g_file_new_for_path(path);
}

gboolean fm_valid_name(const char *name)
{
    return name && *name && !strchr(name, '/') &&
           !g_str_equal(name, ".") && !g_str_equal(name, "..");
}

gboolean fm_rename_selected(GFile *file, const char *display_name, GError **error)
{
    if (!fm_valid_name(display_name)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "Invalid rename destination.");
        return FALSE;
    }
    if (!g_file_is_native(file)) {
        if (!fm_check_selection(file, error))
            return FALSE;
        g_autoptr(GFile) renamed = g_file_set_display_name(file, display_name, NULL, error);
        return renamed != NULL;
    }

    g_autoptr(GFile) parent = g_file_get_parent(file);
    if (!parent) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "The root folder cannot be renamed.");
        return FALSE;
    }
    g_autoptr(GFile) target = g_file_get_child_for_display_name(parent, display_name, error);
    if (!target)
        return FALSE;
    g_autofree char *from = g_file_get_basename(file);
    g_autofree char *to = g_file_get_basename(target);
    if (!fm_valid_name(from) || !fm_valid_name(to) || !g_file_has_parent(target, parent)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "Invalid name for rename.");
        return FALSE;
    }

    /* Check the selection and rename within the same open directory. */
    g_auto(FileDescriptor) fd = open(g_file_peek_path(parent), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return io_error(error, errno, "Could not open the containing folder");
    g_autoptr(GFile) pinned = file_at(fd, from);
    if (!check_selection_at(file, pinned, error))
        return FALSE;
    if (g_str_equal(from, to) || renameat2(fd, from, fd, to, RENAME_NOREPLACE) == 0)
        return TRUE;

    int code = errno;
    if (unsupported_rename(code)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "This filesystem cannot rename the item without risking an overwrite.");
        return FALSE;
    }
    return io_error(error, code, "Could not rename the item");
}

FmTransferOutcome fm_transfer_generate(GFile *folder, const char *name, GFileType type, gboolean number_conflicts,
                                       FmBuildOutput build, gpointer data, GCancellable *cancellable,
                                       FmTransferProgress progress, gpointer progress_data, GError **error)
{
    if (!fm_valid_name(name)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "Invalid output name.");
        return FM_TRANSFER_FAILED;
    }

    g_auto(OutputStage) stage = { .folder_path = g_file_get_path(folder), .folder_fd = -1, .fd = -1 };
    if (g_cancellable_set_error_if_cancelled(cancellable, error) || !open_destination(&stage, error))
        return FM_TRANSFER_FAILED;
    if (!number_conflicts) {
        struct stat existing;
        if (fstatat(stage.folder_fd, name, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
            io_error(error, EEXIST, "An item with the output name already exists");
            return FM_TRANSFER_FAILED;
        }
        if (errno != ENOENT) {
            io_error(error, errno, "Could not check the output name");
            return FM_TRANSFER_FAILED;
        }
    }
    if (!open_stage(&stage, ".filemote-archive-", error))
        return FM_TRANSFER_FAILED;

    g_autoptr(GFile) staged = file_at(stage.fd, "output");
    g_autoptr(GFile) destination = g_file_get_child(folder, name);
    gboolean published = FALSE;
    if (build(stage.fd, "output", data, error) && sync_fd(stage.fd, error) &&
        !g_cancellable_set_error_if_cancelled(cancellable, error)) {
        if (progress)
            progress(destination, FM_TRANSFER_FINISHING, 0, 0, progress_data);
        if (!directory_matches(AT_FDCWD, stage.folder_path, stage.folder_fd, 0)) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "The destination folder moved during the operation.");
        } else {
            g_autoptr(GError) failure = NULL;
            published = publish_output(stage.fd, stage.folder_fd, "output", name, type, &failure);
            if (!published && number_conflicts && g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_EXISTS)) {
                g_autofree char *unused = publish_numbered(stage.fd, "output", stage.folder_fd, name, type,
                                                            FALSE, cancellable, error);
                if (unused) {
                    g_clear_object(&destination);
                    destination = g_file_get_child(folder, unused);
                    published = TRUE;
                }
            } else if (!published) {
                g_propagate_error(error, g_steal_pointer(&failure));
            }
        }
    }
    gboolean clean = clear_stage(staged, stage.folder_fd, stage.name, stage.fd, stage.folder_path, error);
    if (published) {
        g_autoptr(GError) sync_error = NULL;
        if (sync_fd(stage.folder_fd, &sync_error)) {
            if (clean && !directory_matches(AT_FDCWD, stage.folder_path, stage.folder_fd, 0))
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                                    "The destination folder moved while the result was being finalized.");
        } else if (clean) {
            g_autofree char *path = fm_display_path(destination);
            g_prefix_error(&sync_error, "The result is visible at %s, but saving it to storage could not be confirmed. ", path);
            g_propagate_error(error, g_steal_pointer(&sync_error));
        }
    }
    return published ? FM_TRANSFER_DONE : FM_TRANSFER_FAILED;
}

static char *descriptor_id(int fd)
{
    struct stat info;
    if (fstat(fd, &info) != 0)
        return NULL;
    return g_strdup_printf("%" G_GUINT64_FORMAT "/%" G_GUINT64_FORMAT,
                           (guint64) info.st_dev, (guint64) info.st_ino);
}

static gboolean check_descriptor(int fd, const char *expected, GError **error)
{
    g_autofree char *actual = descriptor_id(fd);
    return (actual && g_strcmp0(actual, expected) == 0) || source_changed(error);
}

static gboolean make_state_directory(const char *path, GError **error)
{
    if (g_file_test(path, G_FILE_TEST_IS_DIR))
        return TRUE;
    g_autofree char *parent = g_path_get_dirname(path);
    if (g_str_equal(path, parent))
        return io_error(error, ENOENT, "Could not find the move journal's parent folder");
    if (!make_state_directory(parent, error))
        return FALSE;
    if (g_mkdir(path, 0700) != 0 && errno != EEXIST)
        return io_error(error, errno, "Could not create the move journal directory");
    g_autoptr(GFile) directory = g_file_new_for_path(parent);
    return sync_directory(directory, error);
}

static int open_move_state(gboolean create, GError **error)
{
    g_autofree char *path = move_state_path();
    if (create && !make_state_directory(path, error))
        return -1;
    g_auto(FileDescriptor) fd = g_open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
    if (fd < 0) {
        io_error(error, errno, "Could not open the move journal directory");
        return -1;
    }
    struct stat info;
    if (fstat(fd, &info) != 0 || info.st_uid != geteuid() || (info.st_mode & 0077)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "The move journal directory must be private.");
        return -1;
    }
    int status;
    do {
        status = flock(fd, create ? LOCK_EX : LOCK_EX | LOCK_NB);
    } while (status < 0 && errno == EINTR);
    if (status < 0) {
        io_error(error, errno, "Could not lock the move journal");
        return -1;
    }
    int result = fd;
    fd = -1;
    return result;
}

static gboolean clear_move_record(int state_fd, const char *record, GError **error)
{
    if (unlinkat(state_fd, record, 0) != 0 && errno != ENOENT)
        return io_error(error, errno, "Could not clear the move journal");
    return sync_fd(state_fd, error);
}

static gboolean discard_move(int state_fd, const char *record, int parent_fd,
                             const char *holding, int holding_fd, GError **error)
{
    if (!directory_matches(parent_fd, holding, holding_fd, AT_SYMLINK_NOFOLLOW))
        return source_changed(error);
    if (unlinkat(parent_fd, holding, AT_REMOVEDIR) != 0)
        return io_error(error, errno, "Could not remove the move staging folder");
    return sync_fd(parent_fd, error) && clear_move_record(state_fd, record, error);
}

static gboolean remove_verified(Transfer *transfer, GPtrArray *items, gboolean *removed_any, GError **error)
{
    VerifiedItem *root = g_ptr_array_index(items, items->len - 1);
    guint32 device = g_file_info_get_attribute_uint32(root->original, G_FILE_ATTRIBUTE_UNIX_DEVICE);
    /* Byte verification can take a long time. Recheck the whole tree before
     * removing even the first sibling of a newly mounted item. */
    for (guint i = 0; i < items->len; i++) {
        VerifiedItem *item = g_ptr_array_index(items, i);
        if (g_cancellable_set_error_if_cancelled(transfer->cancellable, error) ||
            !check_source_mount(item->source, transfer->source_mount, error))
            return FALSE;
        if (g_file_info_get_attribute_uint32(item->original, G_FILE_ATTRIBUTE_UNIX_DEVICE) != device ||
            g_file_info_get_attribute_boolean(item->original, G_FILE_ATTRIBUTE_UNIX_IS_MOUNTPOINT)) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                "The source contains a mounted filesystem. Its contents were preserved.");
            return FALSE;
        }
    }
    /* Directories are last in the verification order. Removing children changes
     * the original directory's timestamps, so check its identity and use rmdir. */
    g_autoptr(GHashTable) unlinked_ids = g_hash_table_new(g_str_hash, g_str_equal);
    for (guint i = 0; i < items->len; i++) {
        VerifiedItem *item = g_ptr_array_index(items, i);
        const char *id = item_id(item->original);
        if (!id)
            return source_changed(error);
        if (!unchanged(transfer, item->destination, item->copied, error))
            return FALSE;
        /* Pin the parent for both the identity check and deletion. A mount added
         * after verification must not redirect the delete into another tree.
         * The held root's parent is itself a /proc/self/fd link. */
        g_autoptr(GFile) parent = g_file_get_parent(item->source);
        int flags = O_PATH | O_DIRECTORY | O_CLOEXEC | (item == root ? 0 : O_NOFOLLOW);
        g_auto(FileDescriptor) parent_fd = open(g_file_peek_path(parent), flags);
        if (parent_fd < 0)
            return io_error(error, errno, "Could not open the source folder for cleanup");
        if (!check_move_mount(parent_fd, transfer->source_mount, error))
            return FALSE;
        g_autofree char *name = g_file_get_basename(item->source);
        g_autoptr(GFile) pinned = file_at(parent_fd, name);
        g_autoptr(GFileInfo) current = snapshot(transfer, pinned, error);
        if (!current)
            return FALSE;
        if (g_strcmp0(id, item_id(current)) != 0)
            return source_changed(error);
        if (g_file_info_get_file_type(item->original) != G_FILE_TYPE_DIRECTORY &&
            !matches_snapshot(item->original, current, g_hash_table_contains(unlinked_ids, id)))
            return source_changed(error);
        if (g_cancellable_set_error_if_cancelled(transfer->cancellable, error))
            return FALSE;
        if (!g_file_delete(pinned, NULL, error))
            return FALSE;
        *removed_any = TRUE;
        g_hash_table_add(unlinked_ids, (gpointer) id);
    }
    return TRUE;
}

static gboolean finish_removal(Transfer *transfer, GFile *held, GFile *destination, GFile *visible_destination,
                               const char *source_id, const char *destination_id, const char *digest,
                               gboolean resume, gboolean *removed_any, GError **error)
{
    g_autoptr(GFileInfo) original = snapshot(transfer, held, error);
    if (!original)
        return FALSE;
    g_autoptr(GFileInfo) published = snapshot(transfer, destination, error);
    if (!published)
        return FALSE;
    if (g_strcmp0(item_id(original), source_id) != 0 || g_strcmp0(item_id(published), destination_id) != 0)
        return source_changed(error);

    g_autoptr(GChecksum) checksum = g_checksum_new(G_CHECKSUM_SHA256);
    g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(verified_item_free);
    if (!verify_transfer(transfer, held, destination, checksum, items, resume, error))
        return FALSE;
    if (items->len == 0)
        return source_changed(error);
    VerifiedItem *root = g_ptr_array_index(items, items->len - 1);
    if (g_strcmp0(item_id(root->original), source_id) != 0 || g_strcmp0(item_id(root->copied), destination_id) != 0)
        return source_changed(error);
    if (g_strcmp0(digest, g_checksum_get_string(checksum)) != 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "The published copy no longer matches the verified transfer.");
        return FALSE;
    }
    if (!unchanged(transfer, visible_destination, published, error))
        return FALSE;
    return remove_verified(transfer, items, removed_any, error);
}

static gboolean retire_source(GFile *source, GFileInfo *original, GFile *destination, int destination_fd,
                              const char *name, const char *destination_id, const char *digest, GError **error)
{
    g_autofree char *source_path = g_file_get_path(source);
    const char *source_id = item_id(original);
    if (!source_path || !source_id || !destination_id) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "The filesystem cannot confirm the identities needed to remove the original.");
        return FALSE;
    }

    g_auto(FileDescriptor) state_fd = open_move_state(TRUE, error);
    if (state_fd < 0)
        return FALSE;
    g_autofree char *parent = g_path_get_dirname(source_path);
    g_auto(FileDescriptor) parent_fd = g_open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (parent_fd < 0)
        return io_error(error, errno, "Could not open the original folder");
    Transfer verify = { .source_mount = mount_id(parent_fd) };
    g_autoptr(GFile) pinned_source = file_at(parent_fd, name);
    g_autoptr(GFile) pinned_destination = file_at(destination_fd, name);
    if (!unchanged(&verify, pinned_source, original, error))
        return FALSE;

    g_autofree char *token = g_uuid_string_random();
    g_autofree char *record = g_strconcat(token, ".ini", NULL);
    g_autofree char *holding = holding_name(record);
    if (mkdirat(parent_fd, holding, 0700) != 0)
        return io_error(error, errno, "Could not create the temporary move staging folder");
    g_auto(FileDescriptor) holding_fd = openat(parent_fd, holding, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (holding_fd < 0) {
        int code = errno;
        unlinkat(parent_fd, holding, AT_REMOVEDIR);
        return io_error(error, code, "Could not open the temporary move staging folder");
    }

    g_autofree char *parent_id = descriptor_id(parent_fd);
    g_autofree char *holding_id = descriptor_id(holding_fd);
    g_autofree char *source_uri = g_file_get_uri(source);
    g_autofree char *destination_uri = g_file_get_uri(destination);
    g_autoptr(GKeyFile) entry = g_key_file_new();
    g_key_file_set_string(entry, "Move", "source", source_uri);
    g_key_file_set_string(entry, "Move", "destination", destination_uri);
    g_key_file_set_string(entry, "Move", "source-id", source_id);
    g_key_file_set_string(entry, "Move", "destination-id", destination_id);
    g_key_file_set_string(entry, "Move", "parent-id", parent_id ? parent_id : "");
    g_key_file_set_string(entry, "Move", "holding-id", holding_id ? holding_id : "");
    g_key_file_set_string(entry, "Move", "sha256", digest);
    gsize length;
    g_autofree char *encoded = g_key_file_to_data(entry, &length, NULL);
    g_autofree char *journal_path = g_strdup_printf("/proc/self/fd/%d/%s", state_fd, record);

    /* Persist the verified destination and the source identity before moving the original. */
    gboolean ready = parent_id && holding_id && check_move_mount(holding_fd, verify.source_mount, error) &&
        sync_fd(holding_fd, error) && sync_fd(parent_fd, error) &&
        g_file_set_contents_full(journal_path, encoded, length,
            G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, error) &&
        sync_fd(state_fd, error) && unchanged(&verify, pinned_source, original, error);
    if (!ready || renameat2(parent_fd, name, holding_fd, name, RENAME_NOREPLACE) != 0) {
        if (ready)
            io_error(error, errno, "Could not rename the source for finalization");
        else if (!parent_id || !holding_id)
            source_changed(error);
        if (!discard_move(state_fd, record, parent_fd, holding, holding_fd, NULL)) {
            g_autofree char *pending = g_build_filename(parent, holding, name, NULL);
            g_prefix_error(error, "Check the original or the pending move at %s. ", pending);
        }
        return FALSE;
    }

    gboolean removed_any = FALSE;
    g_autoptr(GFile) held = file_at(holding_fd, name);
    if (sync_fd(holding_fd, error) && sync_fd(parent_fd, error) &&
        finish_removal(&verify, held, pinned_destination, destination, source_id, destination_id, digest,
                       FALSE, &removed_any, error)) {
        if (!sync_fd(holding_fd, error) || !discard_move(state_fd, record, parent_fd, holding, holding_fd, error))
            g_prefix_error(error, "The source was removed. Move bookkeeping could not be finalized. ");
        return TRUE;
    }

    if (!removed_any && renameat2(holding_fd, name, parent_fd, name, RENAME_NOREPLACE) == 0) {
        if (sync_fd(holding_fd, NULL) && sync_fd(parent_fd, NULL))
            discard_move(state_fd, record, parent_fd, holding, holding_fd, NULL);
    } else {
        g_autofree char *pending = g_build_filename(parent, holding, name, NULL);
        g_prefix_error(error, "Pending source cleanup at %s. ", pending);
    }
    return FALSE;
}

static gboolean resume_move(int state_fd, const char *record, GCancellable *cancellable, GError **error)
{
    g_autofree char *path = g_strdup_printf("/proc/self/fd/%d/%s", state_fd, record);
    g_autoptr(GKeyFile) entry = g_key_file_new();
    if (!g_key_file_load_from_file(entry, path, G_KEY_FILE_NONE, error))
        return FALSE;

    g_autofree char *source_uri = g_key_file_get_string(entry, "Move", "source", NULL);
    g_autofree char *destination_uri = g_key_file_get_string(entry, "Move", "destination", NULL);
    g_autofree char *source_id = g_key_file_get_string(entry, "Move", "source-id", NULL);
    g_autofree char *destination_id = g_key_file_get_string(entry, "Move", "destination-id", NULL);
    g_autofree char *parent_id = g_key_file_get_string(entry, "Move", "parent-id", NULL);
    g_autofree char *holding_id = g_key_file_get_string(entry, "Move", "holding-id", NULL);
    g_autofree char *digest = g_key_file_get_string(entry, "Move", "sha256", NULL);
    g_autofree char *source_path = source_uri ? g_filename_from_uri(source_uri, NULL, NULL) : NULL;
    g_autofree char *destination_path = destination_uri ? g_filename_from_uri(destination_uri, NULL, NULL) : NULL;
    if (!source_path || !destination_path || !source_id || !destination_id || !parent_id || !holding_id ||
        !digest || strlen(digest) != 64 || g_str_equal(source_path, destination_path)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "A move journal entry is incomplete.");
        return FALSE;
    }

    g_autofree char *name = g_path_get_basename(source_path);
    g_autofree char *target_name = g_path_get_basename(destination_path);
    if (!g_str_equal(name, target_name) || !fm_valid_name(name))
        return source_changed(error);

    g_autofree char *parent = g_path_get_dirname(source_path);
    g_auto(FileDescriptor) parent_fd = g_open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (parent_fd < 0)
        return io_error(error, errno, "Could not open the original folder");
    if (!check_descriptor(parent_fd, parent_id, error))
        return FALSE;
    g_autofree char *holding = holding_name(record);
    g_auto(FileDescriptor) holding_fd = openat(parent_fd, holding, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (holding_fd < 0) {
        if (errno == ENOENT)
            return clear_move_record(state_fd, record, error);
        return io_error(error, errno, "Could not open the pending source folder");
    }
    if (!check_descriptor(holding_fd, holding_id, error))
        return FALSE;

    struct stat held_info;
    if (fstatat(holding_fd, name, &held_info, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT)
            return discard_move(state_fd, record, parent_fd, holding, holding_fd, error);
        return io_error(error, errno, "Could not inspect the pending original");
    }
    g_autofree char *target_folder = g_path_get_dirname(destination_path);
    g_auto(FileDescriptor) destination_fd = g_open(target_folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (destination_fd < 0)
        return io_error(error, errno, "Could not reopen the destination folder");
    Transfer verify = { .cancellable = cancellable, .source_mount = mount_id(parent_fd) };
    g_autoptr(GFile) held = file_at(holding_fd, name);
    g_autoptr(GFile) destination = file_at(destination_fd, name);
    g_autoptr(GFile) visible_destination = g_file_new_for_path(destination_path);
    gboolean removed_any = FALSE;
    if (!check_move_mount(holding_fd, verify.source_mount, error) || !sync_fd(destination_fd, error) ||
        !finish_removal(&verify, held, destination, visible_destination, source_id, destination_id, digest,
                        TRUE, &removed_any, error)) {
        g_autofree char *pending = g_build_filename(parent, holding, name, NULL);
        g_prefix_error(error, "Pending source cleanup at %s. ", pending);
        return FALSE;
    }
    return sync_fd(holding_fd, error) && discard_move(state_fd, record, parent_fd, holding, holding_fd, error);
}

gboolean fm_transfer_has_pending_moves(void)
{
    g_autofree char *path = move_state_path();
    g_autoptr(GDir) directory = g_dir_open(path, 0, NULL);
    const char *name;
    while (directory && (name = g_dir_read_name(directory))) {
        if (move_record_name(name))
            return TRUE;
    }
    return FALSE;
}

char *fm_transfer_resume_moves(GCancellable *cancellable)
{
    g_autoptr(GError) error = NULL;
    g_auto(FileDescriptor) state_fd = open_move_state(FALSE, &error);
    if (state_fd < 0)
        return g_strdup(error->message);

    g_autofree char *path = g_strdup_printf("/proc/self/fd/%d", state_fd);
    g_autoptr(GDir) directory = g_dir_open(path, 0, &error);
    if (!directory)
        return g_strdup(error->message);
    g_autoptr(GPtrArray) records = g_ptr_array_new_with_free_func(g_free);
    const char *name;
    while ((name = g_dir_read_name(directory))) {
        if (move_record_name(name))
            g_ptr_array_add(records, g_strdup(name));
    }

    guint completed = 0, i;
    g_autoptr(GString) issues = g_string_new(NULL);
    for (i = 0; i < records->len && !g_cancellable_is_cancelled(cancellable); i++) {
        g_autoptr(GError) failure = NULL;
        if (resume_move(state_fd, g_ptr_array_index(records, i), cancellable, &failure))
            completed++;
        else if (issues->len < 2048)
            g_string_append_printf(issues, "\n%s", failure->message);
    }
    return g_strdup_printf("Move cleanup finished for %u item(s), %u still pending%s",
                           completed, records->len - completed, issues->str);
}

static gboolean restore_directory_mode(const DirectoryMode *root, int folder_fd, GFile *destination, GError **error)
{
    if (root->fd < 0)
        return TRUE;

    if (fchmod(root->fd, root->mode) < 0)
        return io_error(error, errno, "Could not restore the folder permissions");
    struct stat info;
    if (fstat(root->fd, &info) < 0)
        return io_error(error, errno, "Could not verify the folder permissions");
    if ((info.st_mode & 07777) != root->mode) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "The filesystem did not retain the folder permissions.");
        return FALSE;
    }
    if (!sync_fd(root->fd, error))
        return FALSE;
    g_autofree char *name = g_file_get_basename(destination);
    return directory_matches(folder_fd, name, root->fd, AT_SYMLINK_NOFOLLOW) || source_changed(error);
}

static FmTransferOutcome finish_copy(GFile *source, int folder_fd, GFile *destination, const char *folder_path,
                                     const char *name, GFileInfo *original, GFileInfo *staged,
                                     GChecksum *checksum, GError **error)
{
    gboolean move = checksum != NULL;
    g_autofree char *path = fm_display_path(destination);
    if (!sync_fd(folder_fd, error)) {
        g_prefix_error(error, "The copy is visible at %s, but saving it to storage could not be confirmed. ", path);
        return move ? FM_TRANSFER_FAILED : FM_TRANSFER_DONE;
    }
    if (!directory_matches(AT_FDCWD, folder_path, folder_fd, 0)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                            "The destination folder moved while the copy was being finalized.");
        return move ? FM_TRANSFER_FAILED : FM_TRANSFER_DONE;
    }
    if (!move)
        return FM_TRANSFER_DONE;

    if (retire_source(source, original, destination, folder_fd, name, item_id(staged),
                      g_checksum_get_string(checksum), error))
        return FM_TRANSFER_DONE;

    g_prefix_error(error, "Move could not be finalized for %s. ", path);
    return FM_TRANSFER_FAILED;
}

FmTransferOutcome fm_transfer_file(GFile *file, GFile *folder, FmTransferMode mode, GCancellable *cancellable,
                                   FmTransferProgress progress, gpointer data, GError **error)
{
    Transfer transfer = { .cancellable = cancellable, .progress = progress, .data = data };
    gboolean move = mode == FM_TRANSFER_MOVE;
    g_autofree char *name = g_file_get_basename(file);
    if (!fm_valid_name(name)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "Invalid source name.");
        return FM_TRANSFER_FAILED;
    }
    g_auto(OutputStage) stage = { .folder_path = g_file_get_path(folder), .folder_fd = -1, .fd = -1 };
    const char *folder_path = stage.folder_path;
    if (!folder_path) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "This location cannot confirm a safe transfer. Open the destination through its mounted filesystem path.");
        return FM_TRANSFER_FAILED;
    }
    g_autoptr(GFile) target_folder = g_file_new_for_path(folder_path);
    g_autoptr(GFile) destination = g_file_get_child(target_folder, name);
    g_autofree char *source_path = g_file_get_path(file);
    g_autoptr(GFile) source = source_path ? g_file_new_for_path(source_path) : g_object_ref(file);
    g_autoptr(GFileInfo) original = snapshot(&transfer, source, error);
    if (!original)
        return FM_TRANSFER_FAILED;
    if (move && selected_info(file) && !fm_selection_matches(file, original)) {
        selection_changed(error);
        return FM_TRANSFER_FAILED;
    }

    GFileType type = g_file_info_get_file_type(original);
    if (type == G_FILE_TYPE_DIRECTORY && inside_source(source, target_folder, source_path, folder_path)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_WOULD_RECURSE, "A folder cannot be transferred into itself.");
        return FM_TRANSFER_FAILED;
    }
    if (move && g_file_equal(source, destination))
        return FM_TRANSFER_DONE;

    if (!open_destination(&stage, error))
        return FM_TRANSFER_FAILED;
    int folder_fd = stage.folder_fd;

    if (move && source_path) {
        if (g_cancellable_set_error_if_cancelled(cancellable, error) || !unchanged(&transfer, source, original, error))
            return FM_TRANSFER_FAILED;
        if (!directory_matches(AT_FDCWD, folder_path, folder_fd, 0)) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "The destination folder moved during transfer.");
            return FM_TRANSFER_FAILED;
        }
        g_autofree char *target = g_file_get_path(destination);
        if (renameat2(AT_FDCWD, source_path, folder_fd, name, RENAME_NOREPLACE) == 0) {
            report_progress(&transfer, file, FM_TRANSFER_FINISHING, 0, 0);
            g_autoptr(GFile) parent = g_file_get_parent(source);
            if (sync_fd(folder_fd, error) &&
                (g_file_equal(parent, target_folder) || sync_directory(parent, error)))
                return FM_TRANSFER_DONE;
            g_prefix_error(error, "Moved to %s. Saving the rename to storage could not be confirmed. ", target);
            return FM_TRANSFER_DONE;
        }
        int code = errno;
        if (code != EXDEV && !unsupported_rename(code)) {
            io_error(error, code, "Could not move the item");
            return FM_TRANSFER_FAILED;
        }
        g_autofree char *parent = g_path_get_dirname(source_path);
        g_auto(FileDescriptor) parent_fd = open(parent, O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (parent_fd < 0) {
            io_error(error, errno, "Could not open the original folder");
            return FM_TRANSFER_FAILED;
        }
        transfer.source_mount = mount_id(parent_fd);
        if (!transfer.source_mount) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                "Could not verify the source mount. The move was stopped.");
            return FM_TRANSFER_FAILED;
        }
    }

    gboolean duplicate = FALSE;
    if (mode == FM_TRANSFER_COPY_OR_DUPLICATE) {
        g_autoptr(GFile) parent = g_file_get_parent(file);
        g_autofree char *parent_path = parent ? g_file_get_path(parent) : NULL;
        duplicate = parent_path ? directory_matches(AT_FDCWD, parent_path, folder_fd, 0) :
            parent && g_file_equal(parent, folder);
    }
    if (!duplicate) {
        g_autoptr(GError) query_error = NULL;
        g_autoptr(GFileInfo) existing = snapshot(&transfer, destination, &query_error);
        if (existing) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "An item with the same name already exists.");
            return FM_TRANSFER_FAILED;
        }
        if (!g_error_matches(query_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)) {
            g_propagate_error(error, g_steal_pointer(&query_error));
            return FM_TRANSFER_FAILED;
        }
    }

    report_progress(&transfer, file, FM_TRANSFER_COPYING, 0, 0);
    if (!open_stage(&stage, ".filemote-copy-", error))
        return FM_TRANSFER_FAILED;
    int staging_fd = stage.fd;
    g_autoptr(GFile) temporary = g_file_new_for_path(stage.path);
    g_autoptr(GFileInfo) staging = snapshot(&transfer, temporary, error);
    transfer.staging = staging;
    g_autoptr(GFile) staged = file_at(staging_fd, name);
    g_autoptr(GChecksum) checksum = move ? g_checksum_new(G_CHECKSUM_SHA256) : NULL;
    DirectoryMode root = { .fd = -1 };
    FmTransferOutcome outcome = FM_TRANSFER_FAILED;
    gboolean published = FALSE;
    GHashTable *links = transfer.source_mount && type == G_FILE_TYPE_DIRECTORY ?
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref) : NULL;
    gboolean copied = staging && copy_tree(&transfer, source, staged, &root, links, error);
    g_clear_pointer(&links, g_hash_table_unref);
    if (copied && verify_transfer(&transfer, source, staged, checksum, NULL, FALSE, error) &&
        unchanged(&transfer, source, original, error) &&
        sync_fd(staging_fd, error) && !g_cancellable_set_error_if_cancelled(cancellable, error)) {
        report_progress(&transfer, file, FM_TRANSFER_FINISHING, 0, 0);
        g_autoptr(GFileInfo) verified = snapshot(&transfer, staged, error);
        if (verified && root.fd >= 0 && !directory_matches(staging_fd, name, root.fd, AT_SYMLINK_NOFOLLOW))
            source_changed(error);
        else if (verified && !directory_matches(AT_FDCWD, folder_path, folder_fd, 0))
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "The destination folder moved during transfer.");
        else if (verified && duplicate) {
            g_autofree char *target = publish_numbered(staging_fd, name, folder_fd, name, type,
                                                         TRUE, cancellable, error);
            if (target) {
                g_clear_object(&destination);
                destination = g_file_get_child(target_folder, target);
                published = TRUE;
            }
        } else if (verified) {
            published = publish_output(staging_fd, folder_fd, name, name, type, error);
        }
        if (published) {
            gboolean restored = restore_directory_mode(&root, folder_fd, destination, error);
            if (!restored) {
                g_autofree char *path = fm_display_path(destination);
                g_prefix_error(error, "The copy was published at %s. The original was kept. ", path);
            }
            if (clear_stage(staged, folder_fd, stage.name, staging_fd, folder_path, error) && restored)
                outcome = finish_copy(source, folder_fd, destination, folder_path, name, original, verified, checksum, error);
            else if (!move)
                outcome = FM_TRANSFER_DONE;
        }
    }
    if (!published)
        clear_stage(staged, folder_fd, stage.name, staging_fd, folder_path, error);
    close_fd(&root.fd);
    return outcome;
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(DIR, closedir)

static gboolean delete_native_item(int parent, const char *name, guint64 mount, GFileInfo *selected, GError **error)
{
    struct stat original;
    if (fstatat(parent, name, &original, AT_SYMLINK_NOFOLLOW) != 0)
        return io_error(error, errno, "Could not inspect the item to delete");
    /* Bind the top-level selection to the entry in the opened parent. */
    if (selected && !same_inode(selected, original.st_dev, original.st_ino))
        return selection_changed(error);
    if (!S_ISDIR(original.st_mode))
        return unlinkat(parent, name, 0) == 0 || io_error(error, errno, "Could not permanently delete the item");

    g_auto(FileDescriptor) fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return io_error(error, errno, "Could not open the folder to delete");
    struct stat opened;
    if (fstat(fd, &opened) != 0)
        return io_error(error, errno, "Could not inspect the open folder");
    if (original.st_dev != opened.st_dev || original.st_ino != opened.st_ino)
        return source_changed(error);

    if (!mount || mount_id(fd) != mount) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "Could not safely delete through a filesystem mount point.");
        return FALSE;
    }

    g_autoptr(DIR) children = fdopendir(fd);
    if (!children)
        return io_error(error, errno, "Could not read the folder to delete");
    fd = -1;
    int directory = dirfd(children);
    for (;;) {
        errno = 0;
        struct dirent *child = readdir(children);
        if (!child) {
            if (errno)
                return io_error(error, errno, "Could not read the folder to delete");
            break;
        }
        if (g_str_equal(child->d_name, ".") || g_str_equal(child->d_name, ".."))
            continue;
        if (!delete_native_item(directory, child->d_name, mount, NULL, error))
            return FALSE;
    }

    if (!directory_matches(parent, name, directory, AT_SYMLINK_NOFOLLOW))
        return source_changed(error);
    return unlinkat(parent, name, AT_REMOVEDIR) == 0 || io_error(error, errno, "Could not permanently delete the folder");
}

static gboolean delete_backend_item(GFile *file, GError **error)
{
    g_autoptr(GError) failure = NULL;
    if (g_file_delete(file, NULL, &failure))
        return TRUE;
    if (!g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_NOT_EMPTY)) {
        g_propagate_error(error, g_steal_pointer(&failure));
        return FALSE;
    }

    g_autoptr(GFileInfo) info = g_file_query_info(file,
        G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK "," G_FILE_ATTRIBUTE_UNIX_IS_MOUNTPOINT,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, error);
    if (!info)
        return FALSE;
    if (g_file_info_get_file_type(info) != G_FILE_TYPE_DIRECTORY || g_file_info_get_is_symlink(info) ||
        g_file_info_get_attribute_boolean(info, G_FILE_ATTRIBUTE_UNIX_IS_MOUNTPOINT)) {
        g_propagate_error(error, g_steal_pointer(&failure));
        return FALSE;
    }

    g_autoptr(GFileEnumerator) children = g_file_enumerate_children(file, G_FILE_ATTRIBUTE_STANDARD_NAME,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, error);
    if (!children)
        return FALSE;
    while (TRUE) {
        GFile *child;
        if (!g_file_enumerator_iterate(children, NULL, &child, NULL, error))
            return FALSE;
        if (!child)
            break;
        if (!g_file_has_parent(child, file) || g_file_equal(child, file))
            return source_changed(error);
        if (!delete_backend_item(child, error))
            return FALSE;
    }
    return g_file_enumerator_close(children, NULL, error) && g_file_delete(file, NULL, error);
}

gboolean fm_delete_permanently(GFile *file, GError **error)
{
    g_autoptr(GFile) parent = g_file_get_parent(file);
    if (!parent) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "The root folder cannot be deleted.");
        return FALSE;
    }
    if (!fm_check_selection(file, error))
        return FALSE;
    /* The Trash backend removes the whole entry and cleans up its restore metadata. */
    if (g_file_has_uri_scheme(file, "trash"))
        return g_file_delete(file, NULL, error);

    g_autofree char *path = g_file_get_path(parent);
    if (!path)
        return delete_backend_item(file, error);

    g_autofree char *name = g_file_get_basename(file);
    g_auto(FileDescriptor) directory = g_open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (directory < 0)
        return io_error(error, errno, "Could not open the containing folder");
    if (!fm_valid_name(name)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "Invalid name for deletion.");
        return FALSE;
    }
    return delete_native_item(directory, name, mount_id(directory), selected_info(file), error);
}
