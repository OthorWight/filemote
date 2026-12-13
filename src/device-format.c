#define _GNU_SOURCE
#include "device-format.h"

#include <gio/gunixmounts.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#define UDISKS "org.freedesktop.UDisks2"
#define UDISKS_PATH "/org/freedesktop/UDisks2"
#define BLOCK UDISKS ".Block"
#define DRIVE UDISKS ".Drive"
#define PARTITION UDISKS ".Partition"
#define FILESYSTEM UDISKS ".Filesystem"
#define MANAGER UDISKS ".Manager"
#define MANAGER_PATH UDISKS_PATH "/Manager"

void fm_format_target_free(FmFormatTarget *target)
{
    g_clear_object(&target->bus);
    g_free(target->owner);
    g_free(target->object_path);
    g_free(target->device);
    g_free(target->drive_path);
    g_free(target->label);
    g_free(target->disk_path);
    g_free(target->filesystem_uuid);
    g_free(target->filesystem_type);
    g_free(target->partition_uuid);
    g_free(target->table_type);
    g_clear_pointer(&target->partitions, g_hash_table_unref);
    g_clear_pointer(&target->mounted_blocks, g_ptr_array_unref);
    g_clear_pointer(&target->filesystems, g_ptr_array_unref);
    g_free(target);
}

static gboolean refuse(GError **error, GIOErrorEnum code, const char *message)
{
    g_set_error_literal(error, G_IO_ERROR, code, message);
    return FALSE;
}

static GVariant *read_inventory(GDBusConnection *bus, const char *owner, GError **error)
{
    g_autoptr(GVariant) result = g_dbus_connection_call_sync(bus, owner, UDISKS_PATH,
        "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL,
        G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE, 10000, NULL, error);
    return result ? g_variant_get_child_value(result, 0) : NULL;
}

static GVariant *interface_props(GVariant *inventory, const char *path, const char *interface)
{
    g_autoptr(GVariant) interfaces = g_variant_lookup_value(inventory, path, G_VARIANT_TYPE("a{sa{sv}}"));
    return interfaces ? g_variant_lookup_value(interfaces, interface, G_VARIANT_TYPE_VARDICT) : NULL;
}

static gboolean property_true(GVariant *properties, const char *key)
{
    gboolean value = FALSE;
    return g_variant_lookup(properties, key, "b", &value) && value;
}

static char *block_sysfs(guint64 device)
{
    g_autofree char *path = g_strdup_printf("/sys/dev/block/%u:%u", major((dev_t) device), minor((dev_t) device));
    return realpath(path, NULL);
}

static gboolean within(const char *path, const char *directory)
{
    if (g_str_equal(path, directory))
        return TRUE;
    return g_str_has_prefix(path, directory) && path[strlen(directory)] == '/';
}

gboolean fm_device_mount_is_protected(const char *path)
{
    if (!g_path_is_absolute(path))
        return TRUE;
    const char *const system[] = { "/boot", "/usr", "/etc", "/var", "/root", "/sys", "/proc",
                                  "/dev", "/bin", "/sbin", "/lib", "/lib64" };
    if (g_str_equal(path, "/") || g_str_equal(path, "/home"))
        return TRUE;
    for (guint i = 0; i < G_N_ELEMENTS(system); i++) {
        if (within(path, system[i]))
            return TRUE;
    }
    return within(g_get_home_dir(), path) || within(g_get_user_config_dir(), path) ||
           within(g_get_user_data_dir(), path);
}

static gboolean no_holders(const char *sysfs)
{
    g_autofree char *path = g_build_filename(sysfs, "holders", NULL);
    g_autoptr(GDir) holders = g_dir_open(path, 0, NULL);
    return holders && !g_dir_read_name(holders);
}

static gboolean layout_error(GError **error)
{
    return refuse(error, G_IO_ERROR_BUSY,
                  "The drive's partition layout changed or could not be verified. Open Format again.");
}

static gboolean sysfs_matches(const char *sysfs, const char *name, guint64 expected)
{
    g_autofree char *path = g_build_filename(sysfs, name, NULL);
    g_autofree char *value = NULL;
    guint64 number;
    return g_file_get_contents(path, &value, NULL, NULL) &&
           g_ascii_string_to_unsigned(g_strchomp(value), 10, 0, G_MAXUINT64, &number, NULL) &&
           number == expected;
}

/* Each advertised member must match exactly one block on this drive. */
static GHashTable *partition_members(GVariant *table, FmFormatTarget *target)
{
    g_autoptr(GHashTable) members = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    if (table) {
        g_autoptr(GVariant) paths = g_variant_lookup_value(table, "Partitions", G_VARIANT_TYPE("ao"));
        if (!paths || !g_variant_lookup(table, "Type", "s", &target->table_type))
            return NULL;
        GVariantIter iter;
        char *path;
        g_variant_iter_init(&iter, paths);
        while (g_variant_iter_next(&iter, "o", &path)) {
            if (!g_hash_table_add(members, path))
                return NULL;
        }
    }
    return g_steal_pointer(&members);
}

/* Index by physical child path. Neither D-Bus dictionary order nor mount state
 * is part of the identity confirmed by the user. */
static gboolean record_partition(FmFormatTarget *target, const char *path, const char *sysfs,
                                 GVariant *block, GVariant *partition, GError **error)
{
    const char *table, *type, *uuid, *name, *fs_type, *fs_uuid, *usage;
    guint number;
    guint64 device, bytes, offset, size, flags;
    gboolean container, contained;
    if (!partition || !g_variant_lookup(partition, "Table", "&o", &table) ||
        !g_str_equal(table, target->object_path) || g_hash_table_contains(target->partitions, sysfs) ||
        !g_variant_lookup(partition, "Number", "u", &number) || !number ||
        !g_variant_lookup(partition, "Offset", "t", &offset) ||
        !g_variant_lookup(partition, "Size", "t", &size) || !size ||
        !g_variant_lookup(partition, "Type", "&s", &type) ||
        !g_variant_lookup(partition, "UUID", "&s", &uuid) ||
        !g_variant_lookup(partition, "Name", "&s", &name) ||
        !g_variant_lookup(partition, "Flags", "t", &flags) ||
        !g_variant_lookup(partition, "IsContainer", "b", &container) ||
        !g_variant_lookup(partition, "IsContained", "b", &contained) ||
        !g_variant_lookup(block, "DeviceNumber", "t", &device) ||
        !g_variant_lookup(block, "Size", "t", &bytes) || !bytes ||
        !g_variant_lookup(block, "IdUsage", "&s", &usage) ||
        !g_variant_lookup(block, "IdType", "&s", &fs_type) ||
        !g_variant_lookup(block, "IdUUID", "&s", &fs_uuid))
        return layout_error(error);

    /* sysfs uses 512-byte sectors. A DOS extended partition's block device
     * can be smaller than the container described by the partition table. */
    if (offset > target->bytes || size > target->bytes - offset ||
        bytes > size || (!container && size != bytes) || offset % 512 || bytes % 512 ||
        !sysfs_matches(sysfs, "partition", number) || !sysfs_matches(sysfs, "start", offset / 512) ||
        !sysfs_matches(sysfs, "size", bytes / 512))
        return layout_error(error);

    GVariant *identity = g_variant_new("((ottsss)(utttsssbb))", path, device, bytes, usage, fs_type, fs_uuid,
                                       number, offset, size, flags, type, uuid, name, container, contained);
    g_hash_table_insert(target->partitions, g_strdup(sysfs), g_variant_ref_sink(identity));
    return TRUE;
}

static gboolean check_sibling_partition(GVariant *partition, GVariant *block, FmFormatTarget *target,
                                        GError **error)
{
    if (!partition || !target->partition || property_true(partition, "IsContainer"))
        return TRUE;

    guint64 start, bytes;
    if (!g_variant_lookup(partition, "Offset", "t", &start) || !g_variant_lookup(block, "Size", "t", &bytes))
        return refuse(error, G_IO_ERROR_BUSY, "The drive's partition layout could not be verified.");
    gboolean overlap = start <= target->partition_offset ? target->partition_offset - start < bytes :
        start - target->partition_offset < target->bytes;
    return !overlap || refuse(error, G_IO_ERROR_PERMISSION_DENIED, "This volume overlaps another partition.");
}

/* Check the physical disk, including its other partitions, before touching the selected volume. */
static gboolean drive_is_safe(GVariant *inventory, GVariant *table, FmFormatTarget *target, GError **error)
{
    g_autoptr(GHashTable) members = NULL;
    if (target->whole_drive) {
        members = partition_members(table, target);
        if (!members)
            return layout_error(error);
        target->partitions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_variant_unref);
    }
    g_autoptr(GHashTable) btrfs_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GVariantIter items;
    const char *path;
    GVariant *entry;
    g_variant_iter_init(&items, inventory);
    while (g_variant_iter_next(&items, "{&o@a{sa{sv}}}", &path, &entry)) {
        g_autoptr(GVariant) interfaces = entry;
        g_autoptr(GVariant) block = g_variant_lookup_value(interfaces, BLOCK, G_VARIANT_TYPE_VARDICT);
        if (!block)
            continue;
        const char *drive = NULL;
        g_variant_lookup(block, "Drive", "&o", &drive);
        gboolean same_drive = g_strcmp0(drive, target->drive_path) == 0;
        gboolean selected = g_str_equal(path, target->object_path);
        if (same_drive) {
            guint64 number = 0;
            g_variant_lookup(block, "DeviceNumber", "t", &number);
            g_autofree char *sysfs = number ? block_sysfs(number) : NULL;
            if (!sysfs || !within(sysfs, target->disk_path))
                return layout_error(error);
            if (!no_holders(sysfs))
                return refuse(error, G_IO_ERROR_BUSY, "This drive is in use by another storage device.");
            g_autoptr(GVariant) swap = g_variant_lookup_value(interfaces, UDISKS ".Swapspace", G_VARIANT_TYPE_VARDICT);
            if (swap && property_true(swap, "Active"))
                return refuse(error, G_IO_ERROR_PERMISSION_DENIED, "This drive contains active system swap.");
            g_autoptr(GVariant) config = g_variant_lookup_value(block, "Configuration", NULL);
            if (target->whole_drive && config && g_variant_n_children(config))
                return refuse(error, G_IO_ERROR_PERMISSION_DENIED, "A volume on this drive is configured as part of the system.");
            if (!selected) {
                g_autoptr(GVariant) partition = g_variant_lookup_value(interfaces, PARTITION, G_VARIANT_TYPE_VARDICT);
                if (target->whole_drive) {
                    if (!g_hash_table_remove(members, path))
                        return layout_error(error);
                    if (!record_partition(target, path, sysfs, block, partition, error))
                        return FALSE;
                } else if (!check_sibling_partition(partition, block, target, error)) {
                    return FALSE;
                }
            }
        }

        g_autoptr(GVariant) filesystem = g_variant_lookup_value(interfaces, FILESYSTEM, G_VARIANT_TYPE_VARDICT);
        g_autoptr(GVariant) mounts = filesystem ?
            g_variant_lookup_value(filesystem, "MountPoints", G_VARIANT_TYPE("aay")) : NULL;
        if (mounts && g_variant_n_children(mounts) && (selected || (same_drive && target->whole_drive))) {
            target->mounted = TRUE;
            g_ptr_array_add(target->mounted_blocks, g_strdup(path));
        }
        for (gsize i = 0; mounts && i < g_variant_n_children(mounts); i++) {
            g_autoptr(GVariant) point = g_variant_get_child_value(mounts, i);
            const char *mount = g_variant_get_bytestring(point);
            if (!fm_device_mount_is_protected(mount))
                continue;
            if (same_drive)
                return refuse(error, G_IO_ERROR_PERMISSION_DENIED, "This disk contains a system or home filesystem.");

            const char *type = NULL, *uuid = NULL;
            g_variant_lookup(block, "IdType", "&s", &type);
            if (g_strcmp0(type, "btrfs") == 0 && g_variant_lookup(block, "IdUUID", "&s", &uuid) && *uuid)
                g_hash_table_add(btrfs_ids, g_strdup(uuid));
        }
    }

    if (members && g_hash_table_size(members))
        return layout_error(error);

    /* Btrfs may span drives while reporting the mount on only one block object. */
    if (g_hash_table_size(btrfs_ids)) {
        g_variant_iter_init(&items, inventory);
        while (g_variant_iter_next(&items, "{&o@a{sa{sv}}}", &path, &entry)) {
            g_autoptr(GVariant) interfaces = entry;
            g_autoptr(GVariant) block = g_variant_lookup_value(interfaces, BLOCK, G_VARIANT_TYPE_VARDICT);
            const char *drive = NULL, *uuid = NULL;
            if (block && g_variant_lookup(block, "Drive", "&o", &drive) && g_str_equal(drive, target->drive_path) &&
                g_variant_lookup(block, "IdUUID", "&s", &uuid) && g_hash_table_contains(btrfs_ids, uuid))
                return refuse(error, G_IO_ERROR_PERMISSION_DENIED, "This disk contains part of a system or home filesystem.");
        }
    }

    /* Check caller-visible mounts too, including aliases and bind mounts. */
#if GLIB_CHECK_VERSION(2, 84, 0)
    GList *mounts = g_unix_mount_entries_get(NULL);
#else
    GList *mounts = g_unix_mounts_get(NULL);
#endif
    gboolean safe = TRUE;
    for (GList *item = mounts; item; item = item->next) {
#if GLIB_CHECK_VERSION(2, 84, 0)
        const char *mount = g_unix_mount_entry_get_mount_path(item->data);
        const char *device = g_unix_mount_entry_get_device_path(item->data);
#else
        const char *mount = g_unix_mount_get_mount_path(item->data);
        const char *device = g_unix_mount_get_device_path(item->data);
#endif
        struct stat info;
        if (!g_str_has_prefix(device, "/dev/") || stat(device, &info) != 0 || !S_ISBLK(info.st_mode))
            continue;
        g_autofree char *sysfs = block_sysfs(info.st_rdev);
        gboolean same_disk = sysfs && within(sysfs, target->disk_path);
        if ((guint64) info.st_rdev == target->device_number || (target->whole_drive && same_disk))
            target->mounted = TRUE;
        if (!fm_device_mount_is_protected(mount))
            continue;
        if (same_disk) {
            safe = refuse(error, G_IO_ERROR_PERMISSION_DENIED, "This disk contains a system or home filesystem.");
            break;
        }
    }
#if GLIB_CHECK_VERSION(2, 84, 0)
    g_list_free_full(mounts, (GDestroyNotify) g_unix_mount_entry_free);
#else
    g_list_free_full(mounts, (GDestroyNotify) g_unix_mount_free);
#endif
    return safe;
}

static gboolean check_disk_layout(FmFormatTarget *target, GError **error)
{
    g_autofree char *sequence_path = g_build_filename(target->disk_path, "diskseq", NULL);
    g_autofree char *sequence = NULL;
    if (!g_file_get_contents(sequence_path, &sequence, NULL, NULL) ||
        !(target->disk_sequence = g_ascii_strtoull(sequence, NULL, 10)))
        return refuse(error, G_IO_ERROR_NOT_SUPPORTED, "The system could not verify this drive's connection identity.");

    if (target->partition)
        return target->partition_offset > 0 ||
               refuse(error, G_IO_ERROR_PERMISSION_DENIED, "This volume overlaps the drive's partition table.");
    g_autoptr(GDir) children = g_dir_open(target->disk_path, 0, error);
    if (!children)
        return FALSE;
    guint seen = 0;
    const char *name;
    while ((name = g_dir_read_name(children))) {
        g_autofree char *partition = g_build_filename(target->disk_path, name, "partition", NULL);
        if (g_file_test(partition, G_FILE_TEST_EXISTS)) {
            if (!target->whole_drive)
                return refuse(error, G_IO_ERROR_NOT_SUPPORTED, "Select an individual volume on this partitioned drive.");
            g_autofree char *child = g_build_filename(target->disk_path, name, NULL);
            if (!no_holders(child))
                return refuse(error, G_IO_ERROR_BUSY, "This drive is in use by another storage device.");
            if (!g_hash_table_contains(target->partitions, child))
                return layout_error(error);
            seen++;
        }
    }
    return !target->whole_drive || seen == g_hash_table_size(target->partitions) || layout_error(error);
}

static FmFormatTarget *describe_device(GDBusConnection *bus, const char *owner, const char *device,
                                       gboolean whole_drive, GError **error)
{
    struct stat info;
    if (!g_str_has_prefix(device, "/dev/") || stat(device, &info) != 0 || !S_ISBLK(info.st_mode)) {
        refuse(error, G_IO_ERROR_NOT_FOUND, "The selected block device is unavailable.");
        return NULL;
    }

    g_autoptr(GVariant) inventory = read_inventory(bus, owner, error);
    if (!inventory)
        return NULL;
    g_autoptr(FmFormatTarget) target = g_new0(FmFormatTarget, 1);
    target->bus = g_object_ref(bus);
    target->owner = g_strdup(owner);
    target->device_number = info.st_rdev;
    target->whole_drive = whole_drive;
    target->mounted_blocks = g_ptr_array_new_with_free_func(g_free);

    g_autoptr(GVariant) block = NULL;
    g_autoptr(GVariant) partition = NULL;
    g_autoptr(GVariant) table = NULL;
    GVariantIter items;
    const char *path;
    GVariant *entry;
    g_variant_iter_init(&items, inventory);
    while (g_variant_iter_next(&items, "{&o@a{sa{sv}}}", &path, &entry)) {
        g_autoptr(GVariant) interfaces = entry;
        g_autoptr(GVariant) candidate = g_variant_lookup_value(interfaces, BLOCK, G_VARIANT_TYPE_VARDICT);
        guint64 number;
        if (candidate && g_variant_lookup(candidate, "DeviceNumber", "t", &number) && number == target->device_number) {
            table = g_variant_lookup_value(interfaces, UDISKS ".PartitionTable", G_VARIANT_TYPE_VARDICT);
            if (table && !whole_drive) {
                refuse(error, G_IO_ERROR_NOT_SUPPORTED, "Select an individual volume on this partitioned drive.");
                return NULL;
            }
            target->object_path = g_strdup(path);
            partition = g_variant_lookup_value(interfaces, PARTITION, G_VARIANT_TYPE_VARDICT);
            block = g_steal_pointer(&candidate);
            break;
        }
    }
    if (!block) {
        refuse(error, G_IO_ERROR_NOT_FOUND, "UDisks could not identify the selected block device.");
        return NULL;
    }

    const char *usage = NULL, *backing = NULL;
    g_variant_lookup(block, "IdUsage", "&s", &usage);
    g_variant_lookup(block, "CryptoBackingDevice", "&o", &backing);
    g_variant_lookup(block, "Drive", "o", &target->drive_path);
    g_autoptr(GVariant) drive = target->drive_path ? interface_props(inventory, target->drive_path, DRIVE) : NULL;
    const char *connection = NULL;
    if (drive)
        g_variant_lookup(drive, "ConnectionBus", "&s", &connection);
    g_autoptr(GVariant) config = g_variant_lookup_value(block, "Configuration", NULL);
    if (!drive || (g_strcmp0(connection, "usb") != 0 && !property_true(drive, "Removable")) ||
        property_true(drive, "Optical") || !property_true(drive, "MediaAvailable") ||
        property_true(block, "HintSystem") || property_true(block, "HintIgnore") || property_true(block, "ReadOnly") ||
        (usage && *usage && !g_str_equal(usage, "filesystem")) || g_strcmp0(backing, "/") != 0 ||
        (partition && (whole_drive || property_true(partition, "IsContainer"))) ||
        (config && g_variant_n_children(config))) {
        refuse(error, G_IO_ERROR_PERMISSION_DENIED, "Formatting is available for writable external data volumes.");
        return NULL;
    }

    g_variant_lookup(block, "Device", "^ay", &target->device);
    g_variant_lookup(block, "Size", "t", &target->bytes);
    g_variant_lookup(block, "IdUUID", "s", &target->filesystem_uuid);
    g_variant_lookup(block, "IdType", "s", &target->filesystem_type);
    g_variant_lookup(block, "IdLabel", "s", &target->label);
    if (!target->label || !*target->label) {
        g_clear_pointer(&target->label, g_free);
        g_variant_lookup(drive, "Model", "s", &target->label);
    }
    target->partition = partition != NULL;
    if (partition) {
        g_variant_lookup(partition, "UUID", "s", &target->partition_uuid);
        g_variant_lookup(partition, "Offset", "t", &target->partition_offset);
    }
    g_autofree char *sysfs = block_sysfs(target->device_number);
    if (!sysfs || !target->bytes || !target->device || !g_str_has_prefix(target->device, "/dev/") ||
        stat(target->device, &info) != 0 || !S_ISBLK(info.st_mode) || (guint64) info.st_rdev != target->device_number) {
        refuse(error, G_IO_ERROR_BUSY, "The selected block device changed. Open Format again.");
        return NULL;
    }
    target->disk_path = target->partition ? g_path_get_dirname(sysfs) : g_strdup(sysfs);
    if (!drive_is_safe(inventory, table, target, error) || !check_disk_layout(target, error))
        return NULL;
    return g_steal_pointer(&target);
}

static gboolean can_format(const FmFormatTarget *target, const char *filesystem, GError **error)
{
    g_autoptr(GVariant) result = g_dbus_connection_call_sync(target->bus, target->owner, MANAGER_PATH,
        MANAGER, "CanFormat", g_variant_new("(s)", filesystem), G_VARIANT_TYPE("((bs))"),
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, error);
    if (!result)
        return FALSE;
    gboolean available;
    const char *helper;
    g_variant_get(result, "((b&s))", &available, &helper);
    if (!available)
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Formatting needs the %s utility.", helper);
    return available;
}

static GPtrArray *available_filesystems(const FmFormatTarget *target, GError **error)
{
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(target->bus, target->owner, MANAGER_PATH,
        "org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", MANAGER, "SupportedFilesystems"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 10000, NULL, error);
    if (!reply)
        return NULL;
    g_autoptr(GVariant) advertised = NULL;
    g_variant_get(reply, "(v)", &advertised);
    if (!g_variant_is_of_type(advertised, G_VARIANT_TYPE_STRING_ARRAY)) {
        refuse(error, G_IO_ERROR_INVALID_DATA, "UDisks returned an invalid filesystem list.");
        return NULL;
    }

    g_autoptr(GPtrArray) filesystems = g_ptr_array_new_with_free_func(g_free);
    GVariantIter iter;
    const char *filesystem;
    g_variant_iter_init(&iter, advertised);
    while (g_variant_iter_next(&iter, "&s", &filesystem)) {
        /* The format dialog creates data volumes. */
        if (!*filesystem || g_str_equal(filesystem, "swap") || g_str_equal(filesystem, "empty") ||
            g_str_equal(filesystem, "dos") || g_str_equal(filesystem, "gpt") ||
            g_ptr_array_find_with_equal_func(filesystems, filesystem, g_str_equal, NULL))
            continue;
        if (can_format(target, filesystem, NULL))
            g_ptr_array_insert(filesystems, g_str_equal(filesystem, "exfat") ? 0 : -1, g_strdup(filesystem));
    }
    if (!filesystems->len) {
        refuse(error, G_IO_ERROR_NOT_SUPPORTED, "UDisks has no available data filesystem formatter.");
        return NULL;
    }
    return g_steal_pointer(&filesystems);
}

FmFormatTarget *fm_format_inspect(const char *device, gboolean whole_drive, GError **error)
{
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, error);
    if (!bus)
        return NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "GetNameOwner", g_variant_new("(s)", UDISKS), G_VARIANT_TYPE("(s)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
    if (!reply)
        return NULL;
    const char *owner;
    g_variant_get(reply, "(&s)", &owner);
    g_autoptr(FmFormatTarget) target = describe_device(bus, owner, device, whole_drive, error);
    if (!target)
        return NULL;
    target->filesystems = available_filesystems(target, error);
    return target->filesystems ? g_steal_pointer(&target) : NULL;
}

static gboolean same_layout(const FmFormatTarget *target, const FmFormatTarget *current)
{
    if (g_strcmp0(target->table_type, current->table_type) ||
        g_hash_table_size(target->partitions) != g_hash_table_size(current->partitions))
        return FALSE;
    GHashTableIter iter;
    gpointer path, identity;
    g_hash_table_iter_init(&iter, target->partitions);
    while (g_hash_table_iter_next(&iter, &path, &identity)) {
        GVariant *other = g_hash_table_lookup(current->partitions, path);
        if (!other || !g_variant_equal(identity, other))
            return FALSE;
    }
    return TRUE;
}

static FmFormatTarget *recheck(const FmFormatTarget *target, gboolean layout_changed, GError **error)
{
    g_autoptr(FmFormatTarget) current = describe_device(target->bus, target->owner, target->device,
                                                         target->whole_drive, error);
    if (!current)
        return NULL;
    if (current->device_number != target->device_number || current->disk_sequence != target->disk_sequence ||
        current->bytes != target->bytes || current->partition_offset != target->partition_offset ||
        current->partition != target->partition || !g_str_equal(current->object_path, target->object_path) ||
        !g_str_equal(current->disk_path, target->disk_path) || !g_str_equal(current->drive_path, target->drive_path) ||
        (!layout_changed && (g_strcmp0(current->partition_uuid, target->partition_uuid) != 0 ||
                             g_strcmp0(current->filesystem_uuid, target->filesystem_uuid) != 0 ||
                             g_strcmp0(current->filesystem_type, target->filesystem_type) != 0))) {
        refuse(error, G_IO_ERROR_BUSY, "The selected block device changed. Open Format again.");
        return NULL;
    }
    if (target->whole_drive && !layout_changed && !same_layout(target, current)) {
        layout_error(error);
        return NULL;
    }
    return g_steal_pointer(&current);
}

/* Validate before an unmount or partition table change. UDisks also validates labels when formatting. */
const char *fm_format_label_error(const char *filesystem, const char *label)
{
    if (!label || !*label)
        return NULL;
    if (label[0] == '-')
        return "A volume name cannot start with a hyphen.";
    if (!g_utf8_validate(label, -1, NULL))
        return "The volume name must be valid UTF-8.";
    gboolean latin1 = TRUE;
    gsize characters = 0, utf16_units = 0;
    for (const char *p = label; *p; p = g_utf8_next_char(p)) {
        gunichar ch = g_utf8_get_char(p);
        if (g_unichar_iscntrl(ch))
            return "A volume name cannot contain control characters.";
        latin1 = latin1 && ch <= 0xff;
        characters++;
        utf16_units += ch > 0xffff ? 2 : 1;
    }

    if (g_str_equal(filesystem, "exfat")) {
        if (utf16_units > 11)
            return "exFAT names can be up to 11 characters. Some characters count as two.";
        return strpbrk(label, "\"*/:<>?\\|") ? "This volume name contains a character exFAT does not allow." : NULL;
    }
    if (g_str_equal(filesystem, "vfat")) {
        if (strlen(label) > 11)
            return "FAT volume names can be at most 11 bytes long.";
        if (label[0] == ' ' || strpbrk(label, "*?.,;:/\\|+=<>[]\""))
            return "Use a FAT volume name without a leading space or reserved punctuation.";
        g_autofree char *encoded = g_convert(label, -1, "CP850", "UTF-8", NULL, NULL, NULL);
        return encoded ? NULL : "Use characters supported by the FAT formatter's DOS code page.";
    }
    if (g_str_equal(filesystem, "udf")) {
        if ((latin1 && characters > 126) || (!latin1 && utf16_units > 63))
            return "This volume name is too long for UDF.";
        return NULL;
    }
    if (g_str_equal(filesystem, "xfs") && strchr(label, ' '))
        return "XFS volume names cannot contain spaces.";

    const struct { const char *id; gsize limit; const char *message; } limits[] = {
        { "ext2", 16, "Ext2 volume names can be at most 16 bytes long." },
        { "ext3", 16, "Ext3 volume names can be at most 16 bytes long." },
        { "ext4", 16, "Ext4 volume names can be at most 16 bytes long." },
        { "xfs", 12, "XFS volume names can be at most 12 bytes long." },
        { "btrfs", 255, "Btrfs volume names can be at most 255 bytes long." },
        { "f2fs", 512, "F2FS volume names can be at most 512 bytes long." },
        { "nilfs2", 80, "NILFS2 volume names can be at most 80 bytes long." },
        { "ntfs", 128, "NTFS volume names can be at most 128 bytes long." },
    };
    for (guint i = 0; i < G_N_ELEMENTS(limits); i++) {
        if (g_str_equal(filesystem, limits[i].id))
            return strlen(label) > limits[i].limit ? limits[i].message : NULL;
    }
    return "Leave the volume name blank for this filesystem.";
}

static GVariant *format_options(const FmFormatTarget *target, const char *label)
{
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "take-ownership", g_variant_new_boolean(TRUE));
    if (target->partition || target->whole_drive)
        g_variant_builder_add(&options, "{sv}", "update-partition-type", g_variant_new_boolean(TRUE));
    if (label && *label)
        g_variant_builder_add(&options, "{sv}", "label", g_variant_new_string(label));
    return g_variant_builder_end(&options);
}

static gboolean format_entire_drive(const FmFormatTarget *target, const char *filesystem, const char *label, GError **error)
{
    g_autoptr(GVariant) initialized = g_dbus_connection_call_sync(target->bus, target->owner, target->object_path,
        BLOCK, "Format", g_variant_new("(sa{sv})", "gpt", NULL), G_VARIANT_TYPE_UNIT,
        G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, G_MAXINT, NULL, error);
    if (!initialized)
        return FALSE;

    g_autoptr(FmFormatTarget) current = recheck(target, TRUE, error);
    if (!current) {
        g_prefix_error(error, "The drive's partition table was recreated. ");
        return FALSE;
    }
    if (current->mounted || g_hash_table_size(current->partitions) || g_strcmp0(current->table_type, "gpt") != 0)
        return refuse(error, G_IO_ERROR_BUSY, "The drive's partition table was recreated. Its new layout could not be verified.");

    g_autoptr(GVariant) created = g_dbus_connection_call_sync(target->bus, target->owner, target->object_path,
        UDISKS ".PartitionTable", "CreatePartitionAndFormat",
        g_variant_new("(ttssa{sv}s@a{sv})", G_GUINT64_CONSTANT(1048576), G_GUINT64_CONSTANT(0), "", "", NULL,
                      filesystem, format_options(target, label)), G_VARIANT_TYPE("(o)"),
        G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, G_MAXINT, NULL, error);
    if (!created)
        g_prefix_error(error, "The drive's partition table was recreated. The new volume could not be formatted. ");
    return created != NULL;
}

gboolean fm_format_apply(const FmFormatTarget *target, const char *filesystem, const char *label, GError **error)
{
    if (!filesystem || !g_ptr_array_find_with_equal_func(target->filesystems, filesystem, g_str_equal, NULL))
        return refuse(error, G_IO_ERROR_INVALID_ARGUMENT, "Select an available filesystem.");
    const char *label_error = fm_format_label_error(filesystem, label);
    if (label_error)
        return refuse(error, G_IO_ERROR_INVALID_ARGUMENT, label_error);
    if (!can_format(target, filesystem, error))
        return FALSE;

    g_autoptr(FmFormatTarget) current = recheck(target, FALSE, error);
    if (!current)
        return FALSE;
    g_autoptr(GHashTable) unmounted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    while (current->mounted_blocks->len) {
        const char *path = g_ptr_array_index(current->mounted_blocks, 0);
        if (!g_hash_table_add(unmounted, g_strdup(path)))
            return refuse(error, G_IO_ERROR_BUSY, "A volume was remounted. Unmount it before formatting.");
        g_autoptr(GVariant) result = g_dbus_connection_call_sync(target->bus, target->owner, path,
            FILESYSTEM, "Unmount", g_variant_new("(a{sv})", NULL), G_VARIANT_TYPE_UNIT,
            G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, G_MAXINT, NULL, error);
        if (!result) {
            g_prefix_error(error, "Could not unmount the volume. ");
            return FALSE;
        }

        g_clear_pointer(&current, fm_format_target_free);
        current = recheck(target, FALSE, error);
        if (!current)
            return FALSE;
    }
    if (current->mounted)
        return refuse(error, G_IO_ERROR_BUSY, "A volume is still mounted. Unmount it before formatting.");
    if (target->whole_drive)
        return format_entire_drive(target, filesystem, label, error);

    g_autoptr(GVariant) result = g_dbus_connection_call_sync(target->bus, target->owner, target->object_path,
        BLOCK, "Format", g_variant_new("(s@a{sv})", filesystem, format_options(target, label)), G_VARIANT_TYPE_UNIT,
        G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, G_MAXINT, NULL, error);
    return result != NULL;
}
