#define _GNU_SOURCE
#include "archive-ops.h"
#include "uri.h"

#include <archive.h>
#include <archive_entry.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <zlib.h>

enum { BLOCK_SIZE = 128 * 1024, MAX_ENTRY_DEPTH = 256 };

typedef struct {
    GCancellable *cancellable;
    FmTransferProgress progress;
    gpointer progress_data;
    GFile *display;
    gboolean verifying;
    FmExtractionBudget *budget;
    guint64 space_until_check;
} ArchiveJob;

typedef struct {
    ArchiveJob job;
    GPtrArray *files;
    FmArchiveFormat format;
    struct stat stage;
} Compression;

typedef struct {
    ArchiveJob job;
    gboolean standalone;
} Extraction;

typedef struct archive ArchiveReader;
typedef struct archive ArchiveWriter;
G_DEFINE_AUTOPTR_CLEANUP_FUNC(ArchiveReader, archive_read_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(ArchiveWriter, archive_write_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(DIR, closedir)


typedef int ArchiveFD;

static void close_fd(ArchiveFD *fd)
{
    if (*fd >= 0)
        close(*fd);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(ArchiveFD, close_fd)

static const char *archive_suffix(const char *name)
{
    static const char *const suffixes[] = {
        ".tar.gz", ".tar.xz", ".tar.zst", ".zip", ".tgz", ".txz", ".tzst", ".tar", ".7z", ".gz"
    };
    if (!name)
        return NULL;
    g_autofree char *lower = g_ascii_strdown(name, -1);
    for (guint i = 0; i < G_N_ELEMENTS(suffixes); i++) {
        if (g_str_has_suffix(lower, suffixes[i]))
            return suffixes[i];
    }
    return NULL;
}

gboolean fm_archive_can_extract(const char *name)
{
    return archive_suffix(name) != NULL;
}

const char *fm_archive_extension(FmArchiveFormat format)
{
    return format == FM_ARCHIVE_TAR_GZIP ? ".tar.gz" : ".zip";
}

static char *archive_output_name(const char *name, const char *suffix)
{
    char *stem = g_strndup(name, strlen(name) - strlen(suffix));
    if (*stem && !g_str_equal(stem, ".") && !g_str_equal(stem, ".."))
        return stem;
    g_free(stem);
    return g_strdup(g_str_equal(suffix, ".gz") ? "Decompressed file" : "Extracted archive");
}

static gboolean io_failed(GError **error, int code, const char *action)
{
    g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code), "%s: %s", action, g_strerror(code));
    return FALSE;
}

static gboolean archive_failed(struct archive *archive, const char *action, GError **error)
{
    const char *message = archive ? archive_error_string(archive) : NULL;
    g_autofree char *display = g_utf8_make_valid(message ? message : "Invalid archive data", -1);
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s: %s", action, display);
    return FALSE;
}

static gboolean invalid_data(GError **error, const char *message)
{
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, message);
    return FALSE;
}

static gboolean sync_output(int fd, GError **error)
{
    int result;
    do {
        result = fsync(fd);
    } while (result < 0 && errno == EINTR);
    return result == 0 || io_failed(error, errno, "Could not sync the archive output");
}

static gboolean close_output(int *fd, GError **error)
{
    int result = close(*fd);
    *fd = -1;
    return result == 0 || io_failed(error, errno, "Could not close the archive output");
}

static ssize_t read_block(int fd, void *buffer, gsize capacity)
{
    ssize_t count;
    do {
        count = read(fd, buffer, capacity);
    } while (count < 0 && errno == EINTR);
    return count;
}

static gboolean write_block(int fd, const void *buffer, gsize size, GError **error)
{
    const guint8 *data = buffer;
    while (size) {
        ssize_t count = write(fd, data, size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return io_failed(error, count ? errno : EIO, "Could not write the archive output");
        data += count;
        size -= count;
    }
    return TRUE;
}

static void report_archive(ArchiveJob *job, goffset current, goffset total)
{
    if (job->progress)
        job->progress(job->display, job->verifying ? FM_TRANSFER_VERIFYING : FM_TRANSFER_COPYING,
                      current, total, job->progress_data);
}

static gboolean same_item(const struct stat *before, const struct stat *after)
{
    return before->st_dev == after->st_dev && before->st_ino == after->st_ino &&
           before->st_mode == after->st_mode && before->st_size == after->st_size &&
           before->st_mtim.tv_sec == after->st_mtim.tv_sec && before->st_mtim.tv_nsec == after->st_mtim.tv_nsec &&
           before->st_ctim.tv_sec == after->st_ctim.tv_sec && before->st_ctim.tv_nsec == after->st_ctim.tv_nsec;
}

static gboolean changed(GError **error)
{
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "The source changed while the archive was being processed.");
    return FALSE;
}

static gboolean check_source(int parent, const char *name, const struct stat *before, GError **error)
{
    struct stat after;
    if (fstatat(parent, name, &after, AT_SYMLINK_NOFOLLOW) != 0)
        return io_failed(error, errno, "Could not recheck the source");
    return same_item(before, &after) || changed(error);
}

/* Keep a single canonical relative path for validation, hashing, and disk writes. */
static char *relative_path(const char *path, GError **error)
{
    if (!path || !*path || path[0] == '/' || strchr(path, '\\') ||
        (g_ascii_isalpha(path[0]) && path[1] == ':') || strlen(path) >= PATH_MAX) {
        invalid_data(error, "The archive contains an unsafe or unsupported path.");
        return NULL;
    }

    g_auto(GStrv) components = g_strsplit(path, "/", -1);
    g_autoptr(GString) result = g_string_new(NULL);
    guint depth = 0;
    for (guint i = 0; components[i]; i++) {
        const char *component = components[i];
        if (!*component || g_str_equal(component, "."))
            continue;
        if (g_str_equal(component, "..") || ++depth > MAX_ENTRY_DEPTH) {
            invalid_data(error, "The archive contains an unsafe or excessively nested path.");
            return NULL;
        }
        if (result->len)
            g_string_append_c(result, '/');
        g_string_append(result, component);
    }
    return g_string_free(g_steal_pointer(&result), FALSE);
}

static void digest_field(GChecksum *digest, const char *value)
{
    g_checksum_update(digest, (const guchar *) value, strlen(value) + 1);
}

static void digest_entry(GChecksum *digest, const char *path, mode_t type, const char *payload)
{
    digest_field(digest, path);
    digest_field(digest, type == AE_IFDIR ? "directory" : type == AE_IFLNK ? "link" : "file");
    digest_field(digest, payload ? payload : "");
}

static gboolean create_header(ArchiveWriter *writer, const char *path, const struct stat *info,
                              const char *link, GError **error)
{
    struct archive_entry *entry = archive_entry_new();
    if (!entry)
        return archive_failed(writer, "Could not create an archive entry", error);
    archive_entry_copy_pathname(entry, path);
    archive_entry_set_mode(entry, info->st_mode & (S_IFMT | 0777));
    archive_entry_set_mtime(entry, info->st_mtim.tv_sec, info->st_mtim.tv_nsec);
    archive_entry_set_size(entry, S_ISREG(info->st_mode) ? info->st_size : 0);
    if (link)
        archive_entry_copy_symlink(entry, link);
    int status = archive_write_header(writer, entry);
    archive_entry_free(entry);
    return status == ARCHIVE_OK || archive_failed(writer, "Could not write an archive entry", error);
}

static gboolean write_regular(ArchiveWriter *writer, int fd, goffset size, ArchiveJob *job,
                              GChecksum *digest, GError **error)
{
    g_autofree guint8 *buffer = g_malloc(BLOCK_SIZE);
    goffset current = 0;
    for (;;) {
        if (g_cancellable_set_error_if_cancelled(job->cancellable, error))
            return FALSE;
        ssize_t count = read_block(fd, buffer, BLOCK_SIZE);
        if (count < 0)
            return io_failed(error, errno, "Could not read a file for compression");
        if (!count)
            return current == size || changed(error);
        if (count > size - current)
            return changed(error);
        if (archive_write_data(writer, buffer, count) != count)
            return archive_failed(writer, "Could not compress file data", error);
        g_checksum_update(digest, buffer, count);
        current += count;
        report_archive(job, current, size);
    }
}

static gboolean add_source(Compression *compression, ArchiveWriter *writer, int parent, const char *name,
                           const char *path, GChecksum *digest, GError **error)
{
    if (g_cancellable_set_error_if_cancelled(compression->job.cancellable, error))
        return FALSE;
    g_autofree char *normalized = relative_path(path, error);
    if (!normalized)
        return FALSE;
    if (!*normalized || !g_str_equal(normalized, path))
        return invalid_data(error, "A selected name cannot be stored safely in the archive.");

    struct stat before, opened;
    if (fstatat(parent, name, &before, AT_SYMLINK_NOFOLLOW) != 0)
        return io_failed(error, errno, "Could not inspect a file for compression");
    mode_t type = before.st_mode & S_IFMT;
    if (type == AE_IFLNK) {
        char target[PATH_MAX];
        ssize_t length = readlinkat(parent, name, target, sizeof target - 1);
        if (length < 0)
            return io_failed(error, errno, "Could not read a symbolic link");
        if (length == sizeof target - 1)
            return invalid_data(error, "A symbolic link target is too long.");
        target[length] = '\0';
        g_autofree char *safe_target = relative_path(target, error);
        if (!safe_target || !create_header(writer, path, &before, target, error))
            return FALSE;
        if (archive_write_finish_entry(writer) != ARCHIVE_OK)
            return archive_failed(writer, "Could not finish a symbolic link entry", error);
        digest_entry(digest, path, type, target);
        return check_source(parent, name, &before, error);
    }
    if (type != AE_IFREG && type != AE_IFDIR)
        return invalid_data(error, "Only regular files, folders, and safe relative symbolic links can be compressed.");

    int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
    if (type == AE_IFDIR)
        flags |= O_DIRECTORY;
    g_auto(ArchiveFD) fd = openat(parent, name, flags);
    if (fd < 0 || fstat(fd, &opened) != 0)
        return io_failed(error, errno, "Could not open a file for compression");
    if (!same_item(&before, &opened))
        return changed(error);
    if (opened.st_dev == compression->stage.st_dev && opened.st_ino == compression->stage.st_ino)
        return invalid_data(error, "The destination is inside one of the folders being compressed.");
    if (!create_header(writer, path, &before, NULL, error))
        return FALSE;

    if (type == AE_IFREG) {
        g_autoptr(GChecksum) contents = g_checksum_new(G_CHECKSUM_SHA256);
        if (!write_regular(writer, fd, before.st_size, &compression->job, contents, error))
            return FALSE;
        digest_entry(digest, path, type, g_checksum_get_string(contents));
    } else {
        digest_entry(digest, path, type, NULL);
    }
    if (archive_write_finish_entry(writer) != ARCHIVE_OK)
        return archive_failed(writer, "Could not finish an archive entry", error);

    if (type == AE_IFDIR) {
        g_autoptr(DIR) directory = fdopendir(fd);
        if (!directory)
            return io_failed(error, errno, "Could not read a source folder");
        fd = -1;
        while (TRUE) {
            errno = 0;
            struct dirent *child = readdir(directory);
            if (!child) {
                if (errno)
                    return io_failed(error, errno, "Could not read a source folder");
                break;
            }
            if (g_str_equal(child->d_name, ".") || g_str_equal(child->d_name, ".."))
                continue;
            g_autofree char *child_path = g_strconcat(path, "/", child->d_name, NULL);
            if (!add_source(compression, writer, dirfd(directory), child->d_name, child_path, digest, error))
                return FALSE;
        }
    }
    return check_source(parent, name, &before, error);
}

static gboolean configure_reader(ArchiveReader *reader, gboolean raw, int filter, GError **error)
{
    if (!reader)
        return archive_failed(reader, "Could not open the archive reader", error);
    int result = ARCHIVE_OK;
    switch (filter) {
    case ARCHIVE_FILTER_GZIP:
        result = archive_read_support_filter_gzip(reader);
        break;
    case ARCHIVE_FILTER_XZ:
        result = archive_read_support_filter_xz(reader);
        break;
    case ARCHIVE_FILTER_ZSTD:
        result = archive_read_support_filter_zstd(reader);
        break;
    }
    if (result != ARCHIVE_OK)
        return archive_failed(reader, "This compression filter is unavailable", error);

    if (raw)
        result = archive_read_support_format_raw(reader);
    else if (archive_read_support_format_tar(reader) != ARCHIVE_OK ||
             archive_read_support_format_zip_seekable(reader) != ARCHIVE_OK ||
             archive_read_support_format_7zip(reader) != ARCHIVE_OK)
        result = ARCHIVE_FATAL;
    return result == ARCHIVE_OK || archive_failed(reader, "Could not configure the archive reader", error);
}

static gboolean confirm_large_extraction(ArchiveJob *job, const char *reason, GError **error)
{
    FmExtractionBudget *budget = job->budget;
    if (!budget->confirm) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, reason);
        return FALSE;
    }
    if (g_cancellable_set_error_if_cancelled(job->cancellable, error))
        return FALSE;
    if (!budget->confirm(job->display, reason, job->cancellable, budget->data)) {
        if (job->cancellable)
            g_cancellable_cancel(job->cancellable);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Large extraction cancelled.");
        return FALSE;
    }
    budget->approved = TRUE;
    job->space_until_check = 0;
    return !g_cancellable_set_error_if_cancelled(job->cancellable, error);
}

static gboolean count_entry(ArchiveJob *job, GError **error)
{
    FmExtractionBudget *budget = job->budget;
    if (!budget->approved && budget->entries >= FM_EXTRACT_ENTRY_LIMIT &&
        !confirm_large_extraction(job, "This extraction exceeds 100,000 entries.", error))
        return FALSE;
    budget->entries++;
    return TRUE;
}

static gboolean check_space(ArchiveJob *job, int fd, guint64 size, GError **error)
{
    /* Recheck during long writes. Some mounted backends cannot report space. */
    struct statvfs space;
    job->space_until_check = 8 * 1024 * 1024;
    if (fstatvfs(fd, &space) != 0 || !space.f_blocks || !space.f_frsize ||
        space.f_bavail > G_MAXUINT64 / space.f_frsize)
        return TRUE;
    guint64 available = (guint64) space.f_bavail * space.f_frsize;
    guint64 reserve = MIN(space.f_blocks / 100, (16 * 1024 * 1024) / space.f_frsize) * space.f_frsize;
    if (available <= reserve || size > available - reserve) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                            "Not enough free space to extract this archive safely.");
        return FALSE;
    }
    job->space_until_check = MIN(job->space_until_check, available - reserve);
    return TRUE;
}

static gboolean check_bytes(ArchiveJob *job, guint64 size, GError **error)
{
    FmExtractionBudget *budget = job->budget;
    guint64 used = job->verifying ? budget->verified_bytes : budget->output_bytes;
    if (size > G_MAXUINT64 - used)
        return invalid_data(error, "The total decompressed size is too large.");
    if (budget->approved || used + size <= FM_EXTRACT_BYTE_LIMIT)
        return TRUE;
    return confirm_large_extraction(job, job->verifying ?
        "Checking the compressed streams requires decoding more than 4 GiB." :
        "This extraction will write more than 4 GiB.", error);
}

static gboolean account_data(ArchiveJob *job, int output, gsize size, GError **error)
{
    if (!job->budget || !size)
        return TRUE;
    if (!check_bytes(job, size, error))
        return FALSE;
    if (output >= 0) {
        if (size > job->space_until_check && !check_space(job, output, size, error))
            return FALSE;
        job->space_until_check -= size;
        job->budget->output_bytes += size;
    } else {
        /* Compressed tar validation includes headers and padding. Bound that
         * pass separately so the payload is charged only once to output. */
        job->budget->verified_bytes += size;
    }
    return TRUE;
}

static gboolean read_member(ArchiveReader *reader, struct archive_entry *entry, int output, GChecksum *digest,
                            ArchiveJob *job, GError **error)
{
    g_autofree guint8 *buffer = g_malloc(BLOCK_SIZE);
    goffset total = archive_entry_size_is_set(entry) ? archive_entry_size(entry) : -1;
    goffset current = 0;
    for (;;) {
        if (g_cancellable_set_error_if_cancelled(job->cancellable, error))
            return FALSE;
        la_ssize_t count = archive_read_data(reader, buffer, BLOCK_SIZE);
        if (count < 0)
            return archive_failed(reader, "Could not read archive data", error);
        if (count == 0)
            return total < 0 || current == total || invalid_data(error, "An archive member has an incomplete size.");
        if (count > G_MAXINT64 - current || (total >= 0 && count > total - current))
            return invalid_data(error, "An archive member exceeds its stated size.");
        if (!account_data(job, output, count, error) ||
            (output >= 0 && !write_block(output, buffer, count, error)))
            return FALSE;
        if (digest)
            g_checksum_update(digest, buffer, count);
        current += count;
        report_archive(job, current, total);
    }
}

static gboolean decode_gzip(int input, int output, goffset total, ArchiveJob *job, GError **error);

static gboolean verify_archive(int fd, Compression *compression, GChecksum *written, GError **error)
{
    compression->job.verifying = TRUE;
    report_archive(&compression->job, 0, 0);
    if (lseek(fd, 0, SEEK_SET) < 0)
        return io_failed(error, errno, "Could not reopen the new archive for verification");
    g_autoptr(ArchiveReader) reader = archive_read_new();
    int filter = compression->format == FM_ARCHIVE_TAR_GZIP ? ARCHIVE_FILTER_GZIP : ARCHIVE_FILTER_NONE;
    if (filter == ARCHIVE_FILTER_GZIP) {
        if (!decode_gzip(fd, -1, 0, &compression->job, error))
            return FALSE;
        if (lseek(fd, 0, SEEK_SET) < 0)
            return io_failed(error, errno, "Could not rewind the verified gzip stream");
    }
    if (!configure_reader(reader, FALSE, filter, error))
        return FALSE;
    if (archive_read_open_fd(reader, fd, BLOCK_SIZE) != ARCHIVE_OK)
        return archive_failed(reader, "Could not reopen the new archive for verification", error);

    g_autoptr(GChecksum) actual = g_checksum_new(G_CHECKSUM_SHA256);
    struct archive_entry *entry = NULL;
    int status;
    while ((status = archive_read_next_header(reader, &entry)) == ARCHIVE_OK) {
        if (g_cancellable_set_error_if_cancelled(compression->job.cancellable, error))
            return FALSE;
        g_autofree char *path = relative_path(archive_entry_pathname(entry), error);
        if (!path)
            return FALSE;
        mode_t type = archive_entry_filetype(entry);
        g_autoptr(GChecksum) contents = type == AE_IFREG ? g_checksum_new(G_CHECKSUM_SHA256) : NULL;
        if (!read_member(reader, entry, -1, contents, &compression->job, error))
            return FALSE;
        digest_entry(actual, path, type, contents ? g_checksum_get_string(contents) : archive_entry_symlink(entry));
    }
    if (status != ARCHIVE_EOF || archive_read_close(reader) != ARCHIVE_OK)
        return archive_failed(reader, "Could not verify the completed archive", error);
    return g_str_equal(g_checksum_get_string(written), g_checksum_get_string(actual)) ||
           invalid_data(error, "The new archive did not match the source data.");
}

static gboolean build_archive(int staging, const char *output, gpointer data, GError **error)
{
    Compression *compression = data;
    if (fstat(staging, &compression->stage) != 0)
        return io_failed(error, errno, "Could not inspect the archive staging folder");
    g_auto(ArchiveFD) fd = openat(staging, output, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return io_failed(error, errno, "Could not create the staged archive");

    g_autoptr(ArchiveWriter) writer = archive_write_new();
    if (!writer)
        return archive_failed(writer, "Could not create an archive writer", error);
    gboolean gzip = compression->format == FM_ARCHIVE_TAR_GZIP;
    if (archive_write_set_bytes_in_last_block(writer, 1) != ARCHIVE_OK ||
        (gzip && (archive_write_set_format_pax_restricted(writer) != ARCHIVE_OK ||
                  archive_write_add_filter_gzip(writer) != ARCHIVE_OK)) ||
        (!gzip && (archive_write_set_format_zip(writer) != ARCHIVE_OK ||
                   archive_write_zip_set_compression_deflate(writer) != ARCHIVE_OK)) ||
        archive_write_open_fd(writer, fd) != ARCHIVE_OK)
        return archive_failed(writer, "Could not start the new archive", error);

    g_autoptr(GChecksum) digest = g_checksum_new(G_CHECKSUM_SHA256);
    for (guint i = 0; i < compression->files->len; i++) {
        GFile *file = g_ptr_array_index(compression->files, i);
        g_autofree char *path = g_file_get_path(file);
        g_autofree char *name = g_file_get_basename(file);
        if (!path || !name || g_str_equal(name, "/")) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                "Open the source through its mounted filesystem path to compress it.");
            archive_write_fail(writer);
            return FALSE;
        }
        if (!add_source(compression, writer, AT_FDCWD, path, name, digest, error)) {
            g_autofree char *display = fm_display_path(file);
            g_prefix_error(error, "%s — ", display);
            archive_write_fail(writer);
            return FALSE;
        }
    }
    return archive_write_close(writer) == ARCHIVE_OK ?
        sync_output(fd, error) && verify_archive(fd, compression, digest, error) && close_output(&fd, error) :
        archive_failed(writer, "Could not finish the new archive", error);
}

static int input_filter(int fd, GError **error)
{
    guint8 magic[6] = { 0 };
    ssize_t count;
    do {
        count = pread(fd, magic, sizeof magic, 0);
    } while (count < 0 && errno == EINTR);
    if (count < 0) {
        io_failed(error, errno, "Could not read the archive signature");
        return -1;
    }
    if (count >= 2 && magic[0] == 0x1f && magic[1] == 0x8b)
        return ARCHIVE_FILTER_GZIP;
    if (count >= 6 && memcmp(magic, "\xfd" "7zXZ\0", 6) == 0)
        return ARCHIVE_FILTER_XZ;
    if (count >= 4 && (memcmp(magic, "\x28\xb5\x2f\xfd", 4) == 0 ||
        ((magic[0] & 0xf0) == 0x50 && memcmp(magic + 1, "\x2a\x4d\x18", 3) == 0)))
        return ARCHIVE_FILTER_ZSTD;
    return ARCHIVE_FILTER_NONE;
}

static int open_source_archive(const char *path, struct stat *info, GError **error)
{
    g_auto(ArchiveFD) fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        io_failed(error, errno, "Could not open the source archive");
        return -1;
    }
    if (fstat(fd, info) != 0) {
        io_failed(error, errno, "Could not inspect the source archive");
        return -1;
    }
    if (!S_ISREG(info->st_mode)) {
        invalid_data(error, "The source archive must be a regular file.");
        return -1;
    }
    int input = fd;
    fd = -1;
    return input;
}

static gboolean is_empty_zip(int fd, off_t size)
{
    /* An empty ZIP starts at its end-of-central-directory record. */
    static const guint8 empty_directory[20] = { 'P', 'K', 5, 6 };
    guint8 record[22];
    if (size < (off_t) sizeof record || size > (off_t) sizeof record + G_MAXUINT16)
        return FALSE;
    ssize_t count;
    do {
        count = pread(fd, record, sizeof record, 0);
    } while (count < 0 && errno == EINTR);
    return count == sizeof record && memcmp(record, empty_directory, sizeof empty_directory) == 0 &&
           size == (off_t) sizeof record + record[20] + (record[21] << 8);
}

static ArchiveReader *open_archive_reader(int fd, off_t size, int filter, gboolean standalone, GError **error)
{
    g_autoptr(ArchiveReader) reader = archive_read_new();
    if (!configure_reader(reader, standalone, filter, error))
        return NULL;
    /* The seekable ZIP reader requires at least one central directory entry. */
    if ((standalone && archive_read_support_format_empty(reader) != ARCHIVE_OK) ||
        (filter == ARCHIVE_FILTER_NONE && is_empty_zip(fd, size) &&
         archive_read_support_format_zip_streamable(reader) != ARCHIVE_OK) ||
        archive_read_open_fd(reader, fd, BLOCK_SIZE) != ARCHIVE_OK) {
        archive_failed(reader, "Could not open the archive", error);
        return NULL;
    }
    return g_steal_pointer(&reader);
}

GPtrArray *fm_archive_list_paths(GFile *file, GCancellable *cancellable, gboolean *truncated, GError **error)
{
    *truncated = FALSE;
    if (g_cancellable_set_error_if_cancelled(cancellable, error))
        return NULL;

    g_autofree char *name = g_file_get_basename(file);
    const char *suffix = archive_suffix(name);
    if (!suffix) {
        invalid_data(error, "This archive format is unsupported.");
        return NULL;
    }
    g_autofree char *source_path = g_file_get_path(file);
    if (!source_path) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "Open the archive through its mounted filesystem path to preview it.");
        return NULL;
    }

    struct stat before;
    g_auto(ArchiveFD) fd = open_source_archive(source_path, &before, error);
    if (fd < 0)
        return NULL;
    int filter = input_filter(fd, error);
    if (filter < 0)
        return NULL;
    gboolean standalone = g_str_equal(suffix, ".gz");
    if (standalone && filter != ARCHIVE_FILTER_GZIP) {
        invalid_data(error, "The source is not a gzip stream.");
        return NULL;
    }

    g_autoptr(ArchiveReader) reader = open_archive_reader(fd, before.st_size, filter, standalone, error);
    if (!reader)
        return NULL;
    if (standalone && archive_filter_code(reader, 0) != ARCHIVE_FILTER_GZIP) {
        invalid_data(error, "Could not read the gzip stream.");
        return NULL;
    }

    g_autoptr(GPtrArray) paths = g_ptr_array_new_with_free_func(g_free);
    gsize remaining = FM_PREVIEW_NAME_BYTES;
    guint64 skip_budget = 64 * 1024 * 1024;
    for (;;) {
        if (g_cancellable_set_error_if_cancelled(cancellable, error))
            return NULL;
        struct archive_entry *entry = NULL;
        int status = archive_read_next_header(reader, &entry);
        if (status != ARCHIVE_OK && status != ARCHIVE_WARN && status != ARCHIVE_EOF) {
            archive_failed(reader, "Could not list the archive contents", error);
            return NULL;
        }
        if (standalone) {
            /* A gzip stream extracts as one file, even when it contains multiple gzip members. */
            g_autofree char *output = archive_output_name(name, suffix);
            g_ptr_array_add(paths, g_filename_display_name(output));
            break;
        }
        if (status == ARCHIVE_EOF)
            break;
        if (paths->len == FM_PREVIEW_LIMIT) {
            *truncated = TRUE;
            break;
        }

        const char *path = archive_entry_pathname_utf8(entry);
        if (!path)
            path = archive_entry_pathname(entry);
        if (!path || !*path) {
            archive_failed(reader, "Could not read an archive entry name", error);
            return NULL;
        }
        if (strnlen(path, PATH_MAX) == PATH_MAX) {
            *truncated = TRUE;
            break;
        }
        char *display = g_utf8_make_valid(path, -1);
        if (archive_entry_filetype(entry) == AE_IFDIR && !g_str_has_suffix(display, "/")) {
            char *directory = g_strconcat(display, "/", NULL);
            g_free(display);
            display = directory;
        }
        gsize length = strlen(display);
        if (length > remaining) {
            g_free(display);
            *truncated = TRUE;
            break;
        }
        remaining -= length;
        g_ptr_array_add(paths, display);

        /* Advancing through a compressed tar or solid archive can require
         * decoding the preceding member just to find the next name. */
        if (filter != ARCHIVE_FILTER_NONE || archive_format(reader) == ARCHIVE_FORMAT_7ZIP) {
            la_int64_t size = archive_entry_size(entry);
            if (!archive_entry_size_is_set(entry) || size < 0 || (guint64) size > skip_budget) {
                *truncated = TRUE;
                break;
            }
            skip_budget -= size;
        }
    }

    if (archive_read_close(reader) != ARCHIVE_OK) {
        archive_failed(reader, "Could not close the archive", error);
        return NULL;
    }
    if (g_cancellable_set_error_if_cancelled(cancellable, error) ||
        !check_source(AT_FDCWD, source_path, &before, error))
        return NULL;
    return g_steal_pointer(&paths);
}

static void inflate_end(z_stream *stream)
{
    inflateEnd(stream);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(z_stream, inflate_end)

/* Verify the gzip trailer and every member, including data beyond the end of tar records. */
static gboolean decode_gzip(int input, int output, goffset total, ArchiveJob *job, GError **error)
{
    g_auto(z_stream) stream = { 0 };
    if (inflateInit2(&stream, MAX_WBITS + 16) != Z_OK)
        return invalid_data(error, "Could not initialize gzip decompression.");
    g_autofree guint8 *compressed = g_malloc(BLOCK_SIZE);
    g_autofree guint8 *plain = g_malloc(BLOCK_SIZE);
    goffset read_bytes = 0;
    gboolean complete = FALSE;
    for (;;) {
        if (g_cancellable_set_error_if_cancelled(job->cancellable, error))
            return FALSE;
        if (!stream.avail_in) {
            ssize_t count = read_block(input, compressed, BLOCK_SIZE);
            if (count < 0)
                return io_failed(error, errno, "Could not read the gzip stream");
            if (!count)
                return complete || invalid_data(error, "The gzip stream is truncated.");
            stream.next_in = compressed;
            stream.avail_in = count;
            read_bytes += count;
        }
        if (complete) {
            if (job->budget && !count_entry(job, error))
                return FALSE;
            if (inflateReset(&stream) != Z_OK)
                return invalid_data(error, "Could not read the next gzip member.");
            complete = FALSE;
        }
        stream.next_out = plain;
        stream.avail_out = BLOCK_SIZE;
        int status = inflate(&stream, Z_NO_FLUSH);
        if (status != Z_OK && status != Z_STREAM_END)
            return invalid_data(error, "The gzip stream is damaged or has an invalid checksum.");
        gsize size = BLOCK_SIZE - stream.avail_out;
        if (!account_data(job, output, size, error) ||
            (output >= 0 && !write_block(output, plain, size, error)))
            return FALSE;
        complete = status == Z_STREAM_END;
        report_archive(job, read_bytes - stream.avail_in, total);
    }
}

static gboolean check_filtered_stream(int fd, int filter, ArchiveJob *job, GError **error)
{
    g_autoptr(ArchiveReader) reader = archive_read_new();
    if (!configure_reader(reader, TRUE, filter, error))
        return FALSE;
    struct archive_entry *entry = NULL;
    if (archive_read_open_fd(reader, fd, BLOCK_SIZE) != ARCHIVE_OK ||
        archive_read_next_header(reader, &entry) != ARCHIVE_OK)
        return archive_failed(reader, "Could not check the compressed stream", error);
    if (!read_member(reader, entry, -1, NULL, job, error))
        return FALSE;
    return (archive_read_next_header(reader, &entry) == ARCHIVE_EOF && archive_read_close(reader) == ARCHIVE_OK) ||
           archive_failed(reader, "Could not finish checking the compressed stream", error);
}

static int ensure_directory(int parent, const char *name, ArchiveJob *implicit, GError **error)
{
    gboolean created = mkdirat(parent, name, 0700) == 0;
    if (!created && errno != EEXIST) {
        io_failed(error, errno, "Could not create an extracted folder");
        return -1;
    }
    if (created && implicit && (!count_entry(implicit, error) || !check_space(implicit, parent, 0, error)))
        return -1;
    g_auto(ArchiveFD) fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        io_failed(error, errno, "Could not open an extracted folder safely");
        return -1;
    }
    if (created && !sync_output(parent, error))
        return -1;
    int output = fd;
    fd = -1;
    return output;
}

static int member_parent(int root, const char *path, ArchiveJob *job, GError **error)
{
    g_auto(ArchiveFD) fd = fcntl(root, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        io_failed(error, errno, "Could not access the extraction folder");
        return -1;
    }
    g_auto(GStrv) components = g_strsplit(path, "/", -1);
    for (guint i = 0; components[i + 1]; i++) {
        int next = ensure_directory(fd, components[i], job, error);
        if (next < 0)
            return -1;
        close(fd);
        fd = next;
    }
    int output = fd;
    fd = -1;
    return output;
}

static gboolean extract_member(ArchiveReader *reader, struct archive_entry *entry, int root,
                                ArchiveJob *job, GError **error)
{
    g_autofree char *path = relative_path(archive_entry_pathname(entry), error);
    if (!path)
        return FALSE;
    mode_t type = archive_entry_filetype(entry);
    if (archive_entry_is_encrypted(entry) > 0)
        return invalid_data(error, "This archive needs a password.");
    if (archive_entry_hardlink(entry) || (type != AE_IFREG && type != AE_IFDIR && type != AE_IFLNK))
        return invalid_data(error, "The archive contains a hard link or a special file that cannot be extracted safely.");
    la_int64_t size = archive_entry_size_is_set(entry) ? archive_entry_size(entry) : 0;
    if (size < 0)
        return invalid_data(error, "An archive member has a negative size.");
    if (!check_space(job, root, size, error) || !count_entry(job, error) ||
        (type == AE_IFREG && !check_bytes(job, size, error)))
        return FALSE;
    if (!*path)
        return type == AE_IFDIR || invalid_data(error, "The archive contains an unnamed member.");

    g_auto(ArchiveFD) parent = member_parent(root, path, job, error);
    if (parent < 0)
        return FALSE;
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;

    if (type == AE_IFDIR) {
        g_auto(ArchiveFD) directory = ensure_directory(parent, name, NULL, error);
        return directory >= 0 && sync_output(directory, error);
    }
    if (type == AE_IFLNK) {
        const char *target = archive_entry_symlink(entry);
        g_autofree char *safe_target = relative_path(target, error);
        if (!safe_target)
            return FALSE;
        if (symlinkat(target, parent, name) != 0)
            return io_failed(error, errno, "Could not create an extracted symbolic link");
        return sync_output(parent, error);
    }

    mode_t access = 0600 | (archive_entry_perm(entry) & S_IXUSR);
    g_auto(ArchiveFD) output = openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, access);
    if (output < 0)
        return io_failed(error, errno, "Could not create an extracted file");
    if (!read_member(reader, entry, output, NULL, job, error))
        return FALSE;
    if (archive_entry_mtime_is_set(entry)) {
        struct timespec times[] = { { .tv_nsec = UTIME_OMIT },
                                    { archive_entry_mtime(entry), archive_entry_mtime_nsec(entry) } };
        if (futimens(output, times) != 0)
            return io_failed(error, errno, "Could not save an extracted file's modification time");
    }
    return sync_output(output, error) && close_output(&output, error) && sync_output(parent, error);
}

static gboolean extract_container(int fd, int root, off_t size, int filter, ArchiveJob *job, GError **error)
{
    g_autoptr(ArchiveReader) reader = open_archive_reader(fd, size, filter, FALSE, error);
    if (!reader)
        return FALSE;

    struct archive_entry *entry = NULL;
    int status;
    while ((status = archive_read_next_header(reader, &entry)) == ARCHIVE_OK) {
        if (g_cancellable_set_error_if_cancelled(job->cancellable, error) ||
            !extract_member(reader, entry, root, job, error))
            return FALSE;
    }
    return (status == ARCHIVE_EOF && archive_read_close(reader) == ARCHIVE_OK) ||
           archive_failed(reader, "Could not finish extracting the archive", error);
}

static gboolean build_extracted(int staging, const char *output, gpointer data, GError **error)
{
    Extraction *extraction = data;
    ArchiveJob *job = &extraction->job;
    g_autofree char *source_path = g_file_get_path(job->display);
    if (!source_path) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "Open the archive through its mounted filesystem path to extract it.");
        return FALSE;
    }
    struct stat before;
    g_auto(ArchiveFD) fd = open_source_archive(source_path, &before, error);
    if (fd < 0)
        return FALSE;

    report_archive(job, 0, 0);
    int filter = input_filter(fd, error);
    if (filter < 0 || !check_space(job, staging, 0, error))
        return FALSE;
    if (extraction->standalone) {
        if (filter != ARCHIVE_FILTER_GZIP)
            return invalid_data(error, "The source is not a gzip stream.");
        if (!count_entry(job, error))
            return FALSE;
        g_auto(ArchiveFD) result = openat(staging, output, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (result < 0)
            return io_failed(error, errno, "Could not create the decompressed file");
        return decode_gzip(fd, result, before.st_size, job, error) && sync_output(result, error) && close_output(&result, error) &&
               check_source(AT_FDCWD, source_path, &before, error);
    }

    /* A tar reader can stop at the end-of-archive marker before reading the compression trailer. */
    if (filter != ARCHIVE_FILTER_NONE) {
        job->verifying = TRUE;
        gboolean checked = filter == ARCHIVE_FILTER_GZIP ? decode_gzip(fd, -1, before.st_size, job, error) :
            check_filtered_stream(fd, filter, job, error);
        if (!checked)
            return FALSE;
        if (lseek(fd, 0, SEEK_SET) < 0)
            return io_failed(error, errno, "Could not reopen the verified archive");
        job->verifying = FALSE;
    }

    g_auto(ArchiveFD) directory = ensure_directory(staging, output, NULL, error);
    return directory >= 0 && extract_container(fd, directory, before.st_size, filter, job, error) &&
           sync_output(directory, error) && check_source(AT_FDCWD, source_path, &before, error);
}

FmTransferOutcome fm_archive_compress(GPtrArray *files, GFile *folder, const char *name,
                                       FmArchiveFormat format, GCancellable *cancellable,
                                       FmTransferProgress progress, gpointer data, GError **error)
{
    if (!files->len || !name || !*name || strchr(name, '/')) {
        invalid_data(error, "Select at least one item and enter a valid archive name.");
        return FM_TRANSFER_FAILED;
    }
    g_autoptr(GFile) display = g_file_get_child(folder, name);
    Compression compression = { .job = { cancellable, progress, data, display, FALSE, NULL, 0 },
                                 .files = files, .format = format };
    return fm_transfer_generate(folder, name, G_FILE_TYPE_REGULAR, FALSE, build_archive, &compression,
                                cancellable, progress, data, error);
}

FmTransferOutcome fm_archive_extract(GFile *file, GFile *folder, FmExtractionBudget *budget, GCancellable *cancellable,
                                      FmTransferProgress progress, gpointer data, GError **error)
{
    FmExtractionBudget local = { 0 };
    if (!budget)
        budget = &local;
    g_autofree char *name = g_file_get_basename(file);
    const char *suffix = archive_suffix(name);
    if (!suffix) {
        invalid_data(error, "This archive format is unsupported.");
        return FM_TRANSFER_FAILED;
    }
    gboolean standalone = g_str_equal(suffix, ".gz");
    g_autofree char *output = archive_output_name(name, suffix);
    Extraction extraction = { .job = { cancellable, progress, data, file, FALSE, budget, 0 }, .standalone = standalone };
    return fm_transfer_generate(folder, output, standalone ? G_FILE_TYPE_REGULAR : G_FILE_TYPE_DIRECTORY, TRUE,
                                build_extracted, &extraction, cancellable, progress, data, error);
}
