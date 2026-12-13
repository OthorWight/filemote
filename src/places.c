#define _DEFAULT_SOURCE
#include "places.h"
#include "device-format.h"
#include "uri.h"
#include "widgets.h"

#include <gio/gunixmounts.h>

struct _FmPlaces {
    GtkWindow *window;
    GApplication *application;
    GtkWidget *scroll, *rows;
    FmActions *actions;
    FmSettings *settings;
    FmPlacesCallbacks callbacks;
    GVolumeMonitor *volumes;
    GHashTable *mounting_volumes;
    GCancellable *mount_cancel;
    GUnixMountMonitor *unix_mounts;
    gboolean closing;
};

static void rebuild_places(FmPlaces *sidebar);

void fm_places_highlight(FmPlaces *sidebar)
{
    FmPane *pane = sidebar->callbacks.active_pane(sidebar->callbacks.data);
    GFile *current = pane ? fm_pane_location(pane) : NULL;
    for (GtkWidget *row = gtk_widget_get_first_child(sidebar->rows); row;
         row = gtk_widget_get_next_sibling(row)) {
        GFile *folder = g_object_get_data(G_OBJECT(row), "filemote-place");
        if (current && folder && g_file_equal(current, folder))
            gtk_widget_add_css_class(row, "current-place");
        else
            gtk_widget_remove_css_class(row, "current-place");
    }
}

static void place_clicked(GtkButton *button, gpointer data)
{
    FmPlaces *sidebar = data;
    FmPane *pane = sidebar->callbacks.active_pane(sidebar->callbacks.data);
    if (pane)
        fm_pane_go(pane, g_object_get_data(G_OBJECT(button), "filemote-place"));
}

typedef struct {
    FmPlaces *sidebar;
    FmPane *pane;
    GWeakRef pane_widget;
} DeviceMount;

static void device_mounted(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autofree DeviceMount *request = data;
    FmPlaces *sidebar = request->sidebar;
    GVolume *volume = G_VOLUME(source);
    g_autoptr(GError) error = NULL;
    gboolean mounted = g_volume_mount_finish(volume, result, &error);
    g_hash_table_remove(sidebar->mounting_volumes, volume);

    if (!sidebar->closing) {
        rebuild_places(sidebar);
        if (mounted || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED)) {
            g_autoptr(GMount) mount = g_volume_get_mount(volume);
            g_autoptr(GtkWidget) pane_widget = g_weak_ref_get(&request->pane_widget);
            if (mount && pane_widget && gtk_widget_get_root(pane_widget)) {
                g_autoptr(GFile) root = g_mount_get_root(mount);
                if (sidebar->callbacks.active_pane(sidebar->callbacks.data) == request->pane)
                    fm_pane_focus(request->pane);
                fm_pane_go(request->pane, root);
            }
        } else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
                   !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED)) {
            sidebar->callbacks.report(error->message, sidebar->callbacks.data);
        }
    }
    g_weak_ref_clear(&request->pane_widget);
    g_application_release(sidebar->application);
}

static void volume_clicked(GtkButton *button, gpointer data)
{
    FmPlaces *sidebar = data;
    FmPane *pane = sidebar->callbacks.active_pane(sidebar->callbacks.data);
    GVolume *volume = g_object_get_data(G_OBJECT(button), "filemote-volume");
    if (!pane)
        return;

    g_autoptr(GMount) mount = g_volume_get_mount(volume);
    if (mount) {
        g_autoptr(GFile) root = g_mount_get_root(mount);
        fm_pane_focus(pane);
        fm_pane_go(pane, root);
        return;
    }
    if (!g_volume_can_mount(volume) || g_hash_table_contains(sidebar->mounting_volumes, volume))
        return;
    if (fm_actions_device_busy(sidebar->actions))
        return;

    g_hash_table_add(sidebar->mounting_volumes, g_object_ref(volume));
    gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
    gtk_widget_set_tooltip_text(GTK_WIDGET(button), "Mounting…");
    DeviceMount *request = g_new0(DeviceMount, 1);
    request->sidebar = sidebar;
    request->pane = pane;
    g_weak_ref_init(&request->pane_widget, G_OBJECT(fm_pane_widget(pane)));
    g_autoptr(GMountOperation) operation = gtk_mount_operation_new(sidebar->window);
    g_application_hold(sidebar->application);
    g_volume_mount(volume, G_MOUNT_MOUNT_NONE, operation, sidebar->mount_cancel, device_mounted, request);
}

static void append_bookmark_action(GMenu *menu, const char *label, const char *action, GFile *folder)
{
    g_autofree char *uri = fm_file_uri(folder);
    if (!uri)
        return;
    g_autoptr(GMenuItem) item = g_menu_item_new(label, NULL);
    g_menu_item_set_action_and_target(item, action, "s", uri);
    g_menu_append_item(menu, item);
}

static void sidebar_menu(GtkGestureClick *gesture, double x, double y, GMenu *menu, GSimpleActionGroup *actions)
{
    GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    GtkWidget *sidebar = gtk_widget_get_ancestor(row, GTK_TYPE_SCROLLED_WINDOW);
    graphene_point_t point;
    if (!gtk_widget_compute_point(row, sidebar, &GRAPHENE_POINT_INIT(x, y), &point))
        return;

    GdkRectangle position = { (int) point.x, (int) point.y, 1, 1 };
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    GtkWidget *popover = gtk_popover_menu_new_from_model(G_MENU_MODEL(menu));
    if (actions)
        gtk_widget_insert_action_group(popover, "device", G_ACTION_GROUP(actions));
    fm_pane_popup_at(GTK_POPOVER(popover), sidebar, &position);
}

static void bookmark_menu(GtkGestureClick *gesture, int count, double x, double y, gpointer data)
{
    (void) count;
    (void) data;
    GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    GFile *file = g_object_get_data(G_OBJECT(row), "filemote-place");
    g_autoptr(GMenu) menu = g_menu_new();
    append_bookmark_action(menu, "Remove Bookmark", "win.remove-bookmark", file);
    sidebar_menu(gesture, x, y, menu, NULL);
}

typedef enum { REMOVE_NONE, REMOVE_UNMOUNT, REMOVE_EJECT, REMOVE_POWER_OFF } DeviceRemovalKind;

typedef struct {
    FmPlaces *sidebar;
    DeviceRemovalKind kind;
} DeviceRemoval;

static gboolean mount_is_protected(GMount *mount)
{
    g_autoptr(GFile) root = g_mount_get_root(mount);
    g_autofree char *path = g_file_get_path(root);
    return !path || fm_device_mount_is_protected(path);
}

static DeviceRemovalKind drive_removal_kind(GDrive *drive)
{
    if (!drive || !g_drive_is_removable(drive) || !g_drive_has_media(drive))
        return REMOVE_NONE;
    gboolean can_power_off = g_drive_can_stop(drive) && g_drive_get_start_stop_type(drive) == G_DRIVE_START_STOP_TYPE_SHUTDOWN;
    if (!can_power_off && !g_drive_can_eject(drive))
        return REMOVE_NONE;

    gboolean protected = FALSE;
    GList *volumes = g_drive_get_volumes(drive);
    for (GList *item = volumes; item && !protected; item = item->next) {
        g_autoptr(GMount) mount = g_volume_get_mount(item->data);
        protected = mount && mount_is_protected(mount);
    }
    g_list_free_full(volumes, g_object_unref);
    if (protected)
        return REMOVE_NONE;
    return can_power_off ? REMOVE_POWER_OFF : REMOVE_EJECT;
}

static void device_removal_done(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autofree DeviceRemoval *request = data;
    FmPlaces *sidebar = request->sidebar;
    g_autoptr(GError) error = NULL;
    gboolean unmount = request->kind == REMOVE_UNMOUNT;
    gboolean success;
    if (unmount)
        success = g_mount_unmount_with_operation_finish(G_MOUNT(source), result, &error);
    else if (request->kind == REMOVE_POWER_OFF)
        success = g_drive_stop_finish(G_DRIVE(source), result, &error);
    else
        success = g_drive_eject_with_operation_finish(G_DRIVE(source), result, &error);

    /* FmActions notifies the window when command availability changes. */
    fm_actions_end_device_change(sidebar->actions);
    if (!sidebar->closing) {
        rebuild_places(sidebar);
        g_autofree char *name = unmount ? g_mount_get_name(G_MOUNT(source)) : g_drive_get_name(G_DRIVE(source));
        g_autofree char *message = NULL;
        if (success) {
            const char *status = unmount ? "Unmounted “%s”." : request->kind == REMOVE_POWER_OFF ?
                "“%s” is safe to unplug." : "Ejected “%s”.";
            message = g_strdup_printf(status, name);
        } else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY)) {
            message = g_strdup_printf("“%s” is in use. Close any files or applications using it and try again.", name);
        } else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
                   !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED)) {
            message = g_strdup_printf(unmount ? "Could not unmount “%s”. %s" : "Could not remove “%s”. %s",
                                      name, error->message);
        }
        sidebar->callbacks.report(message ? message : "", sidebar->callbacks.data);
    }
    g_application_release(sidebar->application);
}

static void remove_device_activated(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void) parameter;
    FmPlaces *sidebar = data;
    if (sidebar->closing)
        return;
    if (g_hash_table_size(sidebar->mounting_volumes)) {
        sidebar->callbacks.report("Wait for the device to finish mounting.", sidebar->callbacks.data);
        return;
    }

    GObject *target = g_object_get_data(G_OBJECT(action), "filemote-removal-target");
    gboolean unmount = G_IS_MOUNT(target);
    GList *devices = unmount ? g_volume_monitor_get_mounts(sidebar->volumes) :
                                g_volume_monitor_get_connected_drives(sidebar->volumes);
    gboolean present = g_list_find(devices, target) != NULL;
    g_list_free_full(devices, g_object_unref);
    DeviceRemovalKind kind = REMOVE_NONE;
    if (present) {
        if (unmount) {
            GMount *mount = G_MOUNT(target);
            if (g_mount_can_unmount(mount) && !mount_is_protected(mount))
                kind = REMOVE_UNMOUNT;
        } else {
            kind = drive_removal_kind(G_DRIVE(target));
        }
    }
    if (kind == REMOVE_NONE) {
        sidebar->callbacks.report("The selected device is no longer available for removal.", sidebar->callbacks.data);
        return;
    }
    if (!fm_actions_begin_device_change(sidebar->actions)) {
        sidebar->callbacks.report("Wait for the current operation to finish before removing a device.", sidebar->callbacks.data);
        return;
    }

    DeviceRemoval *request = g_new(DeviceRemoval, 1);
    *request = (DeviceRemoval) { sidebar, kind };
    sidebar->callbacks.report(unmount ? "Unmounting volume…" : "Preparing drive for removal…", sidebar->callbacks.data);
    /* Allow system authorization while leaving force-unmount prompts unhandled. */
    g_autoptr(GMountOperation) operation = g_mount_operation_new();
    g_application_hold(sidebar->application);
    if (kind == REMOVE_UNMOUNT)
        g_mount_unmount_with_operation(G_MOUNT(target), G_MOUNT_UNMOUNT_NONE, operation, sidebar->mount_cancel, device_removal_done, request);
    else if (kind == REMOVE_POWER_OFF)
        g_drive_stop(G_DRIVE(target), G_MOUNT_UNMOUNT_NONE, operation, sidebar->mount_cancel, device_removal_done, request);
    else
        g_drive_eject_with_operation(G_DRIVE(target), G_MOUNT_UNMOUNT_NONE, operation, sidebar->mount_cancel, device_removal_done, request);
}

static void append_removal_action(GMenu *menu, GSimpleActionGroup *actions, const char *label, const char *name,
                                  GObject *target, FmPlaces *sidebar)
{
    g_autoptr(GSimpleAction) action = g_simple_action_new(name, NULL);
    g_object_set_data_full(G_OBJECT(action), "filemote-removal-target", g_object_ref(target), g_object_unref);
    g_signal_connect(action, "activate", G_CALLBACK(remove_device_activated), sidebar);
    g_action_map_add_action(G_ACTION_MAP(actions), G_ACTION(action));
    g_autofree char *full_name = g_strconcat("device.", name, NULL);
    g_menu_append(menu, label, full_name);
}

static void device_menu(GtkGestureClick *gesture, int count, double x, double y, gpointer data)
{
    (void) count;
    FmPlaces *sidebar = data;
    GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    const char *device = g_object_get_data(G_OBJECT(row), "filemote-format-device");
    const char *disk = g_object_get_data(G_OBJECT(row), "filemote-format-disk");
    GMount *mount = g_object_get_data(G_OBJECT(row), "filemote-device-mount");
    GDrive *drive = g_object_get_data(G_OBJECT(row), "filemote-device-drive");
    g_autoptr(GMenu) menu = g_menu_new();
    g_autoptr(GSimpleActionGroup) actions = g_simple_action_group_new();
    if (mount && g_mount_can_unmount(mount) && !mount_is_protected(mount))
        append_removal_action(menu, actions, "Unmount", "unmount", G_OBJECT(mount), sidebar);
    DeviceRemovalKind kind = drive_removal_kind(drive);
    if (kind != REMOVE_NONE)
        append_removal_action(menu, actions, kind == REMOVE_POWER_OFF ? "Safely Remove Drive" : "Eject Drive",
                              "remove", G_OBJECT(drive), sidebar);
    if (device && g_strcmp0(device, disk) != 0) {
        g_autoptr(GMenuItem) item = g_menu_item_new("Format Volume…", NULL);
        g_menu_item_set_action_and_target(item, "win.format-volume", "s", device);
        g_menu_append_item(menu, item);
    }
    if (disk) {
        g_autoptr(GMenuItem) item = g_menu_item_new("Format Entire Drive…", NULL);
        g_menu_item_set_action_and_target(item, "win.format-drive", "s", disk);
        g_menu_append_item(menu, item);
    }
    if (g_menu_model_get_n_items(G_MENU_MODEL(menu)))
        sidebar_menu(gesture, x, y, menu, actions);
}

static gboolean add_device_menu(FmPlaces *sidebar, GtkWidget *row, GDrive *drive, GMount *mount, const char *device)
{
    if (!drive || !g_drive_is_removable(drive) || !g_drive_has_media(drive))
        return FALSE;
    g_autofree char *disk = g_drive_get_identifier(drive, G_DRIVE_IDENTIFIER_KIND_UNIX_DEVICE);
    if (disk && !g_str_has_prefix(disk, "/dev/"))
        g_clear_pointer(&disk, g_free);
    if (device && g_str_has_prefix(device, "/dev/"))
        g_object_set_data_full(G_OBJECT(row), "filemote-format-device", g_strdup(device), g_free);
    else if (!disk && !mount && drive_removal_kind(drive) == REMOVE_NONE)
        return FALSE;
    g_object_set_data_full(G_OBJECT(row), "filemote-format-disk", g_steal_pointer(&disk), g_free);
    g_object_set_data_full(G_OBJECT(row), "filemote-device-drive", g_object_ref(drive), g_object_unref);
    if (mount)
        g_object_set_data_full(G_OBJECT(row), "filemote-device-mount", g_object_ref(mount), g_object_unref);
    GtkGesture *right = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(right), GDK_BUTTON_SECONDARY);
    g_signal_connect(right, "pressed", G_CALLBACK(device_menu), sidebar);
    gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(right));
    return TRUE;
}

static void place_heading(FmPlaces *sidebar, const char *title, gboolean bookmarks)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    gtk_widget_add_css_class(row, "place-heading");
    GtkWidget *label = fm_text_label(title);
    gtk_widget_set_hexpand(label, TRUE);
    gtk_box_append(GTK_BOX(row), label);
    if (bookmarks) {
        GtkWidget *button = fm_flat_icon("bookmark-new-symbolic", "Toggle bookmark for this folder (Ctrl+D)", "win.bookmark");
        gtk_box_append(GTK_BOX(row), button);
    }
    gtk_box_append(GTK_BOX(sidebar->rows), row);
}

static GtkWidget *append_place_row(FmPlaces *sidebar, const char *name, GIcon *icon, const char *icon_name)
{
    GtkWidget *button = gtk_button_new();
    gtk_widget_add_css_class(button, "flat");
    gtk_widget_add_css_class(button, "place-row");

    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 9);
    GtkWidget *image = icon ? gtk_image_new_from_gicon(icon) : gtk_image_new_from_icon_name(icon_name);
    gtk_widget_add_css_class(image, "place-icon");
    GtkWidget *label = fm_text_label(name);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(label, TRUE);
    gtk_box_append(GTK_BOX(row), image);
    gtk_box_append(GTK_BOX(row), label);
    gtk_button_set_child(GTK_BUTTON(button), row);
    gtk_box_append(GTK_BOX(sidebar->rows), button);
    return button;
}

static GtkWidget *append_place(FmPlaces *sidebar, const char *name, GIcon *icon, const char *icon_name, GFile *file)
{
    GtkWidget *button = append_place_row(sidebar, name, icon, icon_name);
    g_autofree char *path = fm_display_path(file);
    gtk_widget_set_tooltip_text(button, path);
    g_object_set_data_full(G_OBJECT(button), "filemote-place", g_object_ref(file), g_object_unref);
    g_signal_connect(button, "clicked", G_CALLBACK(place_clicked), sidebar);
    return button;
}

static void append_mount(FmPlaces *sidebar, GMount *mount, GFile *file, const char *fallback_icon)
{
    g_autofree char *name = g_mount_get_name(mount);
    g_autoptr(GIcon) icon = g_mount_get_symbolic_icon(mount);
    GtkWidget *row = append_place(sidebar, name, icon, fallback_icon, file);
    g_autoptr(GVolume) volume = g_mount_get_volume(mount);
    if (volume && g_file_is_native(file)) {
        g_autoptr(GDrive) drive = g_volume_get_drive(volume);
        g_autofree char *device = g_volume_get_identifier(volume, G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE);
        add_device_menu(sidebar, row, drive, mount, device);
    }
}

static gboolean is_network_location(GFile *file)
{
    const char *const schemes[] = {
        "smb", "nfs", "sftp", "ftp", "ftps", "afp", "dav", "davs", NULL
    };
    g_autofree char *scheme = g_file_get_uri_scheme(file);
    return scheme && g_strv_contains(schemes, scheme);
}

static void append_unmounted_devices(FmPlaces *sidebar)
{
    GList *volumes = g_volume_monitor_get_volumes(sidebar->volumes);
    for (GList *item = volumes; item; item = item->next) {
        GVolume *volume = item->data;
        g_autoptr(GMount) mount = g_volume_get_mount(volume);
        if (mount)
            continue;

        g_autoptr(GDrive) drive = g_volume_get_drive(volume);
        g_autofree char *device = g_volume_get_identifier(volume, G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE);
        /* Network entries from fstab can also be exposed as unmounted GVolumes. */
        if (!drive && (!device || !g_str_has_prefix(device, "/dev/")))
            continue;

        g_autofree char *name = g_volume_get_name(volume);
        g_autoptr(GIcon) icon = g_volume_get_symbolic_icon(volume);
        GtkWidget *row = append_place_row(sidebar, name, icon, "drive-removable-media-symbolic");
        gboolean pending = g_hash_table_contains(sidebar->mounting_volumes, volume);
        gboolean can_mount = g_volume_can_mount(volume);
        gboolean has_menu = add_device_menu(sidebar, row, drive, NULL, device);
        gtk_widget_set_sensitive(row, (can_mount || has_menu) && !pending);
        gtk_widget_set_tooltip_text(row, pending ? "Mounting…" : can_mount ? "Mount and open" :
                                    has_menu ? "Right-click for drive options" : "Mount unavailable");
        g_object_set_data_full(G_OBJECT(row), "filemote-volume", g_object_ref(volume), g_object_unref);
        g_signal_connect(row, "clicked", G_CALLBACK(volume_clicked), sidebar);
    }
    g_list_free_full(volumes, g_object_unref);

    GList *drives = g_volume_monitor_get_connected_drives(sidebar->volumes);
    for (GList *item = drives; item; item = item->next) {
        GDrive *drive = item->data;
        if (!g_drive_is_removable(drive) || !g_drive_has_media(drive) || g_drive_has_volumes(drive))
            continue;

        g_autofree char *name = g_drive_get_name(drive);
        g_autoptr(GIcon) icon = g_drive_get_symbolic_icon(drive);
        GtkWidget *row = append_place_row(sidebar, name, icon, "drive-removable-media-symbolic");
        gboolean has_menu = add_device_menu(sidebar, row, drive, NULL, NULL);
        gtk_widget_set_sensitive(row, has_menu);
        gtk_widget_set_tooltip_text(row, has_menu ? "Right-click for drive options" : "No mountable volume");
    }
    g_list_free_full(drives, g_object_unref);
}

static void append_devices(FmPlaces *sidebar)
{
    g_autoptr(GFile) root = g_file_new_for_path("/");
    place_heading(sidebar, "Devices", FALSE);
    append_place(sidebar, "File System", NULL, "drive-harddisk-symbolic", root);

    g_autoptr(GHashTable) network_paths = fm_network_mount_paths();
    g_autoptr(GPtrArray) remote_mounts = g_ptr_array_new();
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_file_hash, (GEqualFunc) g_file_equal,
                                                      g_object_unref, NULL);
    GList *mounts = g_volume_monitor_get_mounts(sidebar->volumes);
    for (GList *item = mounts; item; item = item->next) {
        GMount *mount = item->data;
        if (g_mount_is_shadowed(mount))
            continue;

        g_autoptr(GFile) file = g_mount_get_root(mount);
        g_autofree char *path = g_file_get_path(file);
        if (g_file_equal(file, root) || (path && g_hash_table_contains(network_paths, path)) ||
            !g_hash_table_add(seen, g_object_ref(file)))
            continue;

        if (is_network_location(file))
            g_ptr_array_add(remote_mounts, mount);
        else
            append_mount(sidebar, mount, file, "drive-removable-media-symbolic");
    }
    append_unmounted_devices(sidebar);

    if (g_hash_table_size(network_paths) || remote_mounts->len) {
        place_heading(sidebar, "Network", FALSE);
        g_autoptr(GList) paths = g_list_sort(g_hash_table_get_keys(network_paths), (GCompareFunc) g_strcmp0);
        for (GList *item = paths; item; item = item->next) {
            g_autoptr(GFile) file = g_file_new_for_path(item->data);
            g_autofree char *name = fm_location_label(file);
            append_place(sidebar, name, NULL, "folder-remote-symbolic", file);
        }
        for (guint i = 0; i < remote_mounts->len; i++) {
            GMount *mount = g_ptr_array_index(remote_mounts, i);
            g_autoptr(GFile) file = g_mount_get_root(mount);
            append_mount(sidebar, mount, file, "folder-remote-symbolic");
        }
    }
    g_list_free_full(mounts, g_object_unref);
}

static void rebuild_places(FmPlaces *sidebar)
{
    if (sidebar->closing)
        return;

    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(sidebar->rows)))
        gtk_box_remove(GTK_BOX(sidebar->rows), child);

    place_heading(sidebar, "Places", FALSE);
    g_autoptr(GFile) home = g_file_new_for_path(g_get_home_dir());
    append_place(sidebar, "Home", NULL, "user-home-symbolic", home);

    const struct { GUserDirectory id; const char *name; const char *icon; } places[] = {
        { G_USER_DIRECTORY_DESKTOP, "Desktop", "user-desktop-symbolic" },
        { G_USER_DIRECTORY_DOCUMENTS, "Documents", "folder-documents-symbolic" },
        { G_USER_DIRECTORY_DOWNLOAD, "Downloads", "folder-download-symbolic" },
        { G_USER_DIRECTORY_MUSIC, "Music", "folder-music-symbolic" },
        { G_USER_DIRECTORY_PICTURES, "Pictures", "folder-pictures-symbolic" },
        { G_USER_DIRECTORY_VIDEOS, "Videos", "folder-videos-symbolic" },
    };
    for (guint i = 0; i < G_N_ELEMENTS(places); i++) {
        const char *path = g_get_user_special_dir(places[i].id);
        g_autofree char *fallback = NULL;
        if (!path) {
            fallback = g_build_filename(g_get_home_dir(), places[i].name, NULL);
            path = fallback;
        }
        if (!g_str_equal(path, g_get_home_dir()) && g_file_test(path, G_FILE_TEST_IS_DIR)) {
            g_autoptr(GFile) file = g_file_new_for_path(path);
            append_place(sidebar, places[i].name, NULL, places[i].icon, file);
        }
    }
    const char *const *schemes = g_vfs_get_supported_uri_schemes(g_vfs_get_default());
    if (schemes && g_strv_contains(schemes, "trash")) {
        g_autoptr(GFile) trash = g_file_new_for_uri("trash:///");
        append_place(sidebar, "Trash", NULL, "user-trash-symbolic", trash);
    }

    place_heading(sidebar, "Bookmarks", TRUE);
    for (guint i = 0; i < sidebar->settings->bookmarks->len; i++) {
        GFile *file = g_ptr_array_index(sidebar->settings->bookmarks, i);
        g_autofree char *name = fm_location_label(file);
        GtkWidget *row = append_place(sidebar, name, NULL, "folder-symbolic", file);
        GtkGesture *right = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(right), GDK_BUTTON_SECONDARY);
        g_signal_connect(right, "pressed", G_CALLBACK(bookmark_menu), NULL);
        gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(right));
    }

    append_devices(sidebar);
    fm_places_highlight(sidebar);
}

static void devices_changed(GVolumeMonitor *monitor, GObject *device, gpointer data)
{
    (void) monitor;
    (void) device;
    rebuild_places(data);
}

static void mount_removed(GVolumeMonitor *monitor, GMount *mount, gpointer data)
{
    (void) monitor;
    FmPlaces *sidebar = data;
    if (sidebar->closing)
        return;

    g_autoptr(GFile) root = g_mount_get_root(mount);
    sidebar->callbacks.mount_removed(root, sidebar->callbacks.data);
    rebuild_places(sidebar);
}

static void unix_mounts_changed(GUnixMountMonitor *monitor, gpointer data)
{
    (void) monitor;
    rebuild_places(data);
}

static gboolean place_row_focusable(GtkWidget *row)
{
    return gtk_widget_has_css_class(row, "place-row") && gtk_widget_get_visible(row) &&
           gtk_widget_is_sensitive(row);
}

void fm_places_focus(FmPlaces *sidebar)
{
    GtkWidget *first = NULL;
    for (GtkWidget *row = gtk_widget_get_first_child(sidebar->rows); row;
         row = gtk_widget_get_next_sibling(row)) {
        if (!place_row_focusable(row))
            continue;
        if (gtk_widget_has_css_class(row, "current-place") && gtk_widget_grab_focus(row))
            return;
        if (!first)
            first = row;
    }
    if (first)
        gtk_widget_grab_focus(first);
}

static gboolean places_keys(GtkEventControllerKey *controller, guint key, guint code,
                            GdkModifierType modifiers, gpointer data)
{
    (void) code;
    (void) data;
    gboolean up = key == GDK_KEY_Up || key == GDK_KEY_KP_Up;
    gboolean down = key == GDK_KEY_Down || key == GDK_KEY_KP_Down;
    if ((modifiers & gtk_accelerator_get_default_mod_mask()) || (!up && !down))
        return FALSE;

    GtkWidget *places = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller));
    GtkWidget *row = gtk_widget_get_focus_child(places);
    if (!row || !gtk_widget_has_css_class(row, "place-row"))
        return FALSE;

    while ((row = up ? gtk_widget_get_prev_sibling(row) : gtk_widget_get_next_sibling(row))) {
        if (place_row_focusable(row) && gtk_widget_grab_focus(row))
            break;
    }
    return TRUE;
}

static int bookmark_index(FmPlaces *sidebar, GFile *folder)
{
    g_autofree char *uri = fm_file_uri(folder);
    if (!uri)
        return -1;
    g_autoptr(GFile) safe = g_file_new_for_uri(uri);
    for (guint i = 0; i < sidebar->settings->bookmarks->len; i++) {
        if (g_file_equal(safe, g_ptr_array_index(sidebar->settings->bookmarks, i)))
            return (int) i;
    }
    return -1;
}

static void set_bookmark(FmPlaces *sidebar, GFile *folder, gboolean add)
{
    sidebar->callbacks.capture_geometry(sidebar->callbacks.data);
    g_autoptr(GError) error = NULL;
    if (!fm_settings_set_bookmark(sidebar->settings, folder, add, &error)) {
        sidebar->callbacks.report(error->message, sidebar->callbacks.data);
        return;
    }
    sidebar->callbacks.report(add ? "Folder bookmarked" : "Bookmark removed", sidebar->callbacks.data);
    rebuild_places(sidebar);
}

static void bookmark_activated(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    g_autoptr(GFile) folder = g_file_new_for_uri(g_variant_get_string(parameter, NULL));
    set_bookmark(data, folder, g_str_equal(g_action_get_name(G_ACTION(action)), "add-bookmark"));
}

static void format_device_activated(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    FmPlaces *sidebar = data;
    if (g_hash_table_size(sidebar->mounting_volumes)) {
        sidebar->callbacks.report("Wait for the device to finish mounting before formatting.", sidebar->callbacks.data);
        return;
    }
    gboolean whole_drive = g_str_equal(g_action_get_name(G_ACTION(action)), "format-drive");
    fm_actions_format(sidebar->actions, g_variant_get_string(parameter, NULL), whole_drive);
}

void fm_places_toggle_bookmark(FmPlaces *sidebar, GFile *folder)
{
    set_bookmark(sidebar, folder, bookmark_index(sidebar, folder) < 0);
}

void fm_places_append_bookmark_action(FmPlaces *sidebar, GMenu *menu, GFile *folder)
{
    if (bookmark_index(sidebar, folder) < 0)
        append_bookmark_action(menu, "Add Bookmark", "win.add-bookmark", folder);
}

FmPlaces *fm_places_new(GtkWindow *window, FmActions *actions, FmSettings *settings, const FmPlacesCallbacks *callbacks)
{
    FmPlaces *sidebar = g_new0(FmPlaces, 1);
    sidebar->window = window;
    sidebar->application = G_APPLICATION(gtk_window_get_application(window));
    sidebar->actions = actions;
    sidebar->settings = settings;
    sidebar->callbacks = *callbacks;

    const GActionEntry contextual_actions[] = {
        { .name = "add-bookmark", .activate = bookmark_activated, .parameter_type = "s" },
        { .name = "remove-bookmark", .activate = bookmark_activated, .parameter_type = "s" },
        { .name = "format-volume", .activate = format_device_activated, .parameter_type = "s" },
        { .name = "format-drive", .activate = format_device_activated, .parameter_type = "s" },
    };
    g_action_map_add_action_entries(G_ACTION_MAP(window), contextual_actions, G_N_ELEMENTS(contextual_actions), sidebar);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_widget_set_size_request(scroll, MIN_SIDEBAR_WIDTH, -1);
    gtk_widget_set_hexpand(scroll, FALSE);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_add_css_class(scroll, "places");
    sidebar->rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), sidebar->rows);
    GtkEventController *keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(places_keys), NULL);
    gtk_widget_add_controller(sidebar->rows, keys);

    sidebar->volumes = g_volume_monitor_get();
    sidebar->mounting_volumes = g_hash_table_new_full(g_direct_hash, g_direct_equal, g_object_unref, NULL);
    sidebar->mount_cancel = g_cancellable_new();
    const char *const signals[] = {
        "drive-connected", "drive-disconnected", "drive-changed",
        "volume-added", "volume-removed", "volume-changed",
        "mount-added", "mount-changed",
    };
    for (guint i = 0; i < G_N_ELEMENTS(signals); i++)
        g_signal_connect(sidebar->volumes, signals[i], G_CALLBACK(devices_changed), sidebar);
    g_signal_connect(sidebar->volumes, "mount-removed", G_CALLBACK(mount_removed), sidebar);
    sidebar->unix_mounts = g_unix_mount_monitor_get();
    g_signal_connect(sidebar->unix_mounts, "mounts-changed", G_CALLBACK(unix_mounts_changed), sidebar);
    g_signal_connect(sidebar->unix_mounts, "mountpoints-changed", G_CALLBACK(unix_mounts_changed), sidebar);
    rebuild_places(sidebar);
    sidebar->scroll = scroll;
    return sidebar;
}

GtkWidget *fm_places_widget(FmPlaces *sidebar)
{
    return sidebar->scroll;
}

void fm_places_close(FmPlaces *sidebar)
{
    if (sidebar->closing)
        return;
    sidebar->closing = TRUE;
    g_signal_handlers_disconnect_by_data(sidebar->volumes, sidebar);
    g_signal_handlers_disconnect_by_data(sidebar->unix_mounts, sidebar);
    g_cancellable_cancel(sidebar->mount_cancel);
}

void fm_places_free(FmPlaces *sidebar)
{
    fm_places_close(sidebar);
    g_object_unref(sidebar->volumes);
    g_object_unref(sidebar->unix_mounts);
    g_hash_table_unref(sidebar->mounting_volumes);
    g_object_unref(sidebar->mount_cancel);
    g_free(sidebar);
}
