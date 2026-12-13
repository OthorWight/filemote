#define _GNU_SOURCE
#include "device-format.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <sys/sysmacros.h>

#define DEVICE "/dev/filemote_test"
#define DISK "/disk"
#define PART1 "/disk1"
#define PART2 "/disk2"
#define UDISKS "org.freedesktop.UDisks2"

typedef enum {
    UNCHANGED, NEW_TABLE, NEW_UUID, NEW_FILESYSTEM, MOVED, RESIZED, REMOVED, ADDED,
    SYSFS_ONLY, INVENTORY_ONLY, STALE_GEOMETRY, STALE_MEMBERS, AFTER_UNMOUNT,
    GPT_OCCUPIED, WRONG_TABLE, RECONNECTED, NO_TABLE, VOLUME, BAD_INITIAL, DUPLICATE,
    NEW_TYPE, EXTENDED, PROTECTED, ACTIVE_SWAP, INVALID_LABEL
} Scenario;

static Scenario scenario;
static guint reads, unmounts, formats, creates;

/* This binary never connects to a bus or resolves an actual block device. */
GDBusConnection *__wrap_g_bus_get_sync(GBusType type, GCancellable *cancel, GError **error)
{
    (void) type;
    (void) cancel;
    (void) error;
    return (GDBusConnection *) g_object_new(G_TYPE_OBJECT, NULL);
}

int __wrap_stat(const char *path, struct stat *info)
{
    if (!g_str_equal(path, DEVICE) && !g_str_equal(path, DEVICE "1")) {
        errno = ENOENT;
        return -1;
    }
    *info = (struct stat) { .st_mode = S_IFBLK, .st_rdev = makedev(8, g_str_equal(path, DEVICE) ? 0 : 1) };
    return 0;
}

char *__wrap_realpath(const char *path, char *resolved)
{
    g_assert_null(resolved);
    if (g_str_equal(path, "/sys/dev/block/8:0"))
        return g_strdup(g_get_user_cache_dir());
    if (g_str_equal(path, "/sys/dev/block/8:1"))
        return g_build_filename(g_get_user_cache_dir(), "p1", NULL);
    if (g_str_equal(path, "/sys/dev/block/8:2"))
        return g_build_filename(g_get_user_cache_dir(), "p2", NULL);
    g_assert_not_reached();
}

static void attribute(const char *directory, const char *key, guint64 value)
{
    g_autofree char *path = g_build_filename(directory, key, NULL);
    g_autofree char *text = g_strdup_printf("%" G_GUINT64_FORMAT "\n", value);
    g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static void add_partition(GVariantBuilder *objects, guint number, gboolean present)
{
    gboolean changed = reads > 1 && number == 1;
    gboolean extended = number == 1 && scenario == EXTENDED;
    gboolean protected = scenario == PROTECTED && changed;
    gboolean mounted = number == 1 && !unmounts &&
        (scenario == UNCHANGED || scenario == AFTER_UNMOUNT || protected || scenario == INVALID_LABEL);
    guint64 offset = number * 4096 + (changed && scenario == MOVED ? 512 : 0);
    guint64 size = changed && scenario == RESIZED ? 1024 : 2048;
    g_autofree char *dir = g_build_filename(g_get_user_cache_dir(), number == 1 ? "p1" : "p2", NULL);
    g_autofree char *marker = g_build_filename(dir, "partition", NULL);
    if (present && !(changed && scenario == INVENTORY_ONLY)) {
        g_autofree char *holders = g_build_filename(dir, "holders", NULL);
        g_assert_cmpint(g_mkdir_with_parents(holders, 0700), ==, 0);
        attribute(dir, "partition", scenario == BAD_INITIAL ? 3 : number);
        attribute(dir, "start", offset / 512 + (changed && scenario == STALE_GEOMETRY));
        attribute(dir, "size", size / 512);
    } else if (g_file_test(marker, G_FILE_TEST_EXISTS)) {
        g_assert_cmpint(g_unlink(marker), ==, 0);
    }
    if (!present || (changed && scenario == SYSFS_ONLY))
        return;

    const char *uuid = changed && (scenario == NEW_UUID || (scenario == AFTER_UNMOUNT && unmounts)) ?
        "replaced" : (number == 1 ? "first" : "second");
    const char *fs_uuid = changed && scenario == NEW_FILESYSTEM ? "other" : "original";
    const char *mounts[] = { protected ? "/boot/efi" : "/media/test", NULL };
    g_variant_builder_add_parsed(objects,
        "{%o, {'" UDISKS ".Block': {'Drive': <objectpath '/drive'>, 'DeviceNumber': <%t>,"
        " 'Device': <%^ay>, 'Size': <%t>, 'CryptoBackingDevice': <objectpath '/'>,"
        " 'IdUUID': <%s>, 'IdUsage': <'filesystem'>, 'IdType': <'ext4'>, 'IdLabel': <'Test'>},"
        " '" UDISKS ".Partition': {'Table': <objectpath '" DISK "'>, 'Number': <%u>, 'Offset': <%t>,"
        " 'Size': <%t>, 'UUID': <%s>, 'Type': <%s>, 'Name': <''>, 'Flags': <uint64 0>,"
        " 'IsContainer': <%b>, 'IsContained': <false>},"
        " '" UDISKS ".Swapspace': {'Active': <%b>},"
        " '" UDISKS ".Filesystem': {'MountPoints': <%@aay>}}}",
        number == 1 ? PART1 : PART2, (guint64) makedev(8, number), number == 1 ? DEVICE "1" : DEVICE "2",
        size, fs_uuid, number, offset, extended ? 2 * size : size, uuid,
        changed && scenario == NEW_TYPE ? "other" : "data", extended,
        changed && scenario == ACTIVE_SWAP, g_variant_new_bytestring_array(mounts, mounted ? 1 : 0));
}

static GVariant *inventory(void)
{
    reads++;
    gboolean changed = reads > 1;
    guint count = scenario == NO_TABLE ? 0 : 2;
    if (scenario == REMOVED && changed)
        count = 1;
    if (scenario == ADDED && !changed)
        count = 1;
    if (formats)
        count = scenario == GPT_OCCUPIED ? 1 : 0;
    const char *type = formats ? (scenario == WRONG_TABLE ? "dos" : "gpt") :
        (changed && scenario == NEW_TABLE ? "gpt" : "dos");
    const char *members[] = { count == 2 && changed ? PART2 : PART1, changed ? PART1 : PART2, NULL };
    guint listed = count;
    if (changed && (scenario == STALE_MEMBERS || scenario == SYSFS_ONLY))
        listed = 1;
    if (changed && scenario == DUPLICATE)
        members[1] = members[0];
    attribute(g_get_user_cache_dir(), "diskseq", formats && scenario == RECONNECTED ? 2 : 1);

    GVariantBuilder objects, disk;
    g_variant_builder_init(&objects, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
    g_variant_builder_add_parsed(&objects, "{objectpath '/drive', {'" UDISKS ".Drive': "
                                 "{'ConnectionBus': <'usb'>, 'MediaAvailable': <true>}}}");
    g_variant_builder_init(&disk, G_VARIANT_TYPE("a{sa{sv}}"));
    g_variant_builder_add_parsed(&disk, "{'" UDISKS ".Block', {'Device': <b'" DEVICE "'>, "
        "'DeviceNumber': <%t>, 'Size': <uint64 65536>, 'Drive': <objectpath '/drive'>, "
        "'CryptoBackingDevice': <objectpath '/'>}}", (guint64) makedev(8, 0));
    if (formats || scenario != NO_TABLE)
        g_variant_builder_add_parsed(&disk, "{'" UDISKS ".PartitionTable', {'Type': <%s>, 'Partitions': <%@ao>}}",
            type, g_variant_new_objv(members, listed));
    g_variant_builder_add(&objects, "{oa{sa{sv}}}", DISK, &disk);
    /* Neither object enumeration nor table member ordering is stable. */
    for (guint i = 1; i <= 2; i++) {
        guint number = changed ? 3 - i : i;
        add_partition(&objects, number, number <= count);
    }
    return g_variant_new("(a{oa{sa{sv}}})", &objects);
}

GVariant *__wrap_g_dbus_connection_call_sync(GDBusConnection *bus, const char *owner, const char *path,
    const char *interface, const char *method, GVariant *parameters, const GVariantType *reply_type,
    GDBusCallFlags flags, gint timeout, GCancellable *cancel, GError **error)
{
    (void) bus;
    (void) owner;
    (void) interface;
    (void) flags;
    (void) timeout;
    (void) cancel;
    (void) error;
    GVariant *reply;
    if (g_str_equal(method, "GetNameOwner"))
        reply = g_variant_new("(s)", ":1.1");
    else if (g_str_equal(method, "GetManagedObjects"))
        reply = inventory();
    else if (g_str_equal(method, "Get"))
        reply = g_variant_new_parsed("(<['ext4']>,)");
    else if (g_str_equal(method, "CanFormat"))
        reply = g_variant_new("((bs))", TRUE, "");
    else if (g_str_equal(method, "Unmount")) {
        g_assert_cmpstr(path, ==, PART1);
        unmounts++;
        reply = g_variant_new("()");
    } else if (g_str_equal(method, "Format")) {
        const char *type;
        g_variant_get_child(parameters, 0, "&s", &type);
        g_assert_cmpstr(path, ==, scenario == VOLUME ? PART1 : DISK);
        g_assert_cmpstr(type, ==, scenario == VOLUME ? "ext4" : "gpt");
        formats++;
        reply = g_variant_new("()");
    } else {
        g_assert_cmpstr(method, ==, "CreatePartitionAndFormat");
        g_assert_cmpstr(path, ==, DISK);
        creates++;
        reply = g_variant_new("(o)", PART1);
    }
    if (parameters)
        g_variant_unref(g_variant_ref_sink(parameters));
    g_assert_true(g_variant_is_of_type(reply, reply_type));
    return g_variant_ref_sink(reply);
}

static void format(gconstpointer data)
{
    scenario = GPOINTER_TO_INT(data);
    reads = unmounts = formats = creates = 0;
    g_autofree char *holders = g_build_filename(g_get_user_cache_dir(), "holders", NULL);
    g_assert_cmpint(g_mkdir_with_parents(holders, 0700), ==, 0);
    g_autoptr(GError) error = NULL;
    g_autoptr(FmFormatTarget) target = fm_format_inspect(scenario == VOLUME ? DEVICE "1" : DEVICE,
                                                       scenario != VOLUME, &error);
    if (scenario == BAD_INITIAL) {
        g_assert_null(target);
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_BUSY);
        return;
    }
    g_assert_no_error(error);
    g_assert_nonnull(target);
    if (target->whole_drive) {
        guint expected = scenario == NO_TABLE ? 0 : (scenario == ADDED ? 1 : 2);
        g_assert_cmpuint(g_hash_table_size(target->partitions), ==, expected);
    }
    gboolean ok = fm_format_apply(target, "ext4", scenario == INVALID_LABEL ? "-option" : "", &error);
    gboolean success = scenario == UNCHANGED || scenario == NO_TABLE || scenario == VOLUME || scenario == EXTENDED;
    gboolean after_gpt = scenario == GPT_OCCUPIED || scenario == WRONG_TABLE || scenario == RECONNECTED;
    g_assert_cmpuint(unmounts, ==, scenario == UNCHANGED || scenario == AFTER_UNMOUNT);
    g_assert_cmpuint(formats, ==, success || after_gpt);
    g_assert_cmpuint(creates, ==, success && scenario != VOLUME);
    g_assert_cmpint(ok, ==, success);
    if (success)
        g_assert_no_error(error);
    else if (scenario == PROTECTED || scenario == ACTIVE_SWAP)
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    else if (scenario == INVALID_LABEL)
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    else {
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_BUSY);
        g_assert_nonnull(strstr(error->message, after_gpt ? "recreated" : "Open Format again"));
    }
}

static void protected_paths(void)
{
    const char *paths[] = { "/", "/home", "/var/lib", "/usr", "/boot/efi", "relative",
                            g_get_home_dir(), g_get_user_config_dir(), g_get_user_data_dir() };
    for (guint i = 0; i < G_N_ELEMENTS(paths); i++)
        g_assert_true(fm_device_mount_is_protected(paths[i]));
    g_assert_false(fm_device_mount_is_protected("/bootable"));
    g_assert_false(fm_device_mount_is_protected("/media/test"));
}

static void volume_labels(void)
{
    const struct { const char *type, *valid, *invalid; } cases[] = {
        { "ext4", "12345678901234é", "123456789012345é" },
        { "exfat", "123456789🙂", "1234567890🙂" },
        { "exfat", "My Disk", "My:Disk" },
        { "vfat", "DRIVE", " DRIVE" },
        { "vfat", "DRIVE", "DRIVE🙂" },
        { "udf", "DATA🙂", "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx🙂" },
        { "xfs", "disk", "my disk" },
        { "ext4", "", "line\nbreak" },
        { "ext4", NULL, "\xff" },
        { "unknown", "", "label" }
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_test_message("Checking %s with valid label %s", cases[i].type, cases[i].valid ? cases[i].valid : "(none)");
        g_assert_null(fm_format_label_error(cases[i].type, cases[i].valid));
        g_assert_nonnull(fm_format_label_error(cases[i].type, cases[i].invalid));
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
    const char *tests[] = {
        [UNCHANGED] = "unchanged", [NEW_TABLE] = "table", [NEW_UUID] = "partition-uuid",
        [NEW_FILESYSTEM] = "filesystem", [MOVED] = "offset", [RESIZED] = "size",
        [REMOVED] = "removed", [ADDED] = "added", [SYSFS_ONLY] = "sysfs-only",
        [INVENTORY_ONLY] = "inventory-only", [STALE_GEOMETRY] = "stale-geometry",
        [STALE_MEMBERS] = "stale-members", [AFTER_UNMOUNT] = "after-unmount",
        [GPT_OCCUPIED] = "occupied-gpt", [WRONG_TABLE] = "wrong-table", [RECONNECTED] = "reconnected",
        [NO_TABLE] = "no-table", [VOLUME] = "volume", [BAD_INITIAL] = "bad-inspection",
        [DUPLICATE] = "duplicate", [NEW_TYPE] = "partition-type", [EXTENDED] = "extended",
        [PROTECTED] = "protected-mount", [ACTIVE_SWAP] = "active-swap", [INVALID_LABEL] = "invalid-label"
    };
    for (guint i = 0; i < G_N_ELEMENTS(tests); i++) {
        g_autofree char *name = g_strconcat("/format/", tests[i], NULL);
        g_test_add_data_func(name, GINT_TO_POINTER(i), format);
    }
    g_test_add_func("/format/protected-paths", protected_paths);
    g_test_add_func("/format/volume-labels", volume_labels);
    return g_test_run();
}
