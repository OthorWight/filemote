#pragma once

#include <gio/gio.h>

typedef struct {
    GDBusConnection *bus;
    char *owner, *object_path, *device, *drive_path, *label, *disk_path;
    char *filesystem_uuid, *filesystem_type, *partition_uuid;
    char *table_type;
    GPtrArray *mounted_blocks, *filesystems;
    guint64 bytes, device_number, disk_sequence, partition_offset;
    GHashTable *partitions;
    gboolean partition, whole_drive, mounted;
} FmFormatTarget;

FmFormatTarget *fm_format_inspect(const char *device, gboolean whole_drive, GError **error);
gboolean fm_device_mount_is_protected(const char *path);
const char *fm_format_label_error(const char *filesystem, const char *label);
gboolean fm_format_apply(const FmFormatTarget *target, const char *filesystem, const char *label, GError **error);
void fm_format_target_free(FmFormatTarget *target);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FmFormatTarget, fm_format_target_free)
