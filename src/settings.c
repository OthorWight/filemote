#define _DEFAULT_SOURCE
#include "settings.h"
#include "uri.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/file.h>

static char *settings_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "filemote", "settings.ini", NULL);
}

/* Also clean older entries when a different window has updated the file. */
static gboolean update_bookmarks(GKeyFile *config, GFile *folder, gboolean add, GError **error)
{
    g_auto(GStrv) uris = NULL;
    if (g_key_file_has_key(config, "View", "Bookmarks", NULL)) {
        uris = g_key_file_get_string_list(config, "View", "Bookmarks", NULL, error);
        if (!uris)
            return FALSE;
    }

    g_autoptr(GPtrArray) updated = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_file_hash, (GEqualFunc) g_file_equal, g_object_unref, NULL);
    gboolean changed = FALSE;
    for (guint i = 0; uris && uris[i]; i++) {
        g_autofree char *safe = fm_uri_without_credentials(uris[i]);
        g_autoptr(GFile) file = safe ? g_file_new_for_uri(safe) : NULL;
        if (!file || (folder && !add && g_file_equal(file, folder)) ||
            !g_hash_table_add(seen, g_steal_pointer(&file))) {
            changed = TRUE;
            continue;
        }
        changed |= !g_str_equal(uris[i], safe);
        g_ptr_array_add(updated, g_steal_pointer(&safe));
    }
    if (folder && add && !g_hash_table_contains(seen, folder)) {
        g_ptr_array_add(updated, g_file_get_uri(folder));
        changed = TRUE;
    }
    if (changed) {
        if (updated->len)
            g_key_file_set_string_list(config, "View", "Bookmarks", (const char *const *) updated->pdata, updated->len);
        else
            g_key_file_remove_key(config, "View", "Bookmarks", NULL);
    }
    return TRUE;
}

static GPtrArray *load_bookmarks(GKeyFile *config)
{
    GPtrArray *files = g_ptr_array_new_with_free_func(g_object_unref);
    g_auto(GStrv) uris = g_key_file_get_string_list(config, "View", "Bookmarks", NULL, NULL);
    for (guint i = 0; uris && uris[i]; i++) {
        if (g_uri_peek_scheme(uris[i]))
            g_ptr_array_add(files, g_file_new_for_uri(uris[i]));
    }
    return files;
}

void fm_settings_load(FmSettings *settings)
{
    g_autofree char *path = settings_path();
    GKeyFile *config = settings->config = g_key_file_new();
    g_key_file_load_from_file(config, path, G_KEY_FILE_NONE, NULL);
    fm_session_sanitize(config);
    update_bookmarks(config, NULL, FALSE, NULL);
    settings->bookmarks = load_bookmarks(config);
    settings->changed_folder_views = g_hash_table_new_full(g_file_hash, (GEqualFunc) g_file_equal,
                                                           g_object_unref, g_free);

    FmPreferences *prefs = &settings->prefs;
    int width = g_key_file_get_integer(config, "Window", "Width", NULL);
    int height = g_key_file_get_integer(config, "Window", "Height", NULL);
    prefs->width = width >= 640 ? width : 1180;
    prefs->height = height >= 400 ? height : 760;
    prefs->maximized = g_key_file_get_boolean(config, "Window", "Maximized", NULL);
    prefs->hidden = g_key_file_get_boolean(config, "View", "Hidden", NULL);
    prefs->inspector_visible = !g_key_file_has_key(config, "View", "Inspector", NULL) ||
                               g_key_file_get_boolean(config, "View", "Inspector", NULL);
    int sidebar = g_key_file_get_integer(config, "View", "SidebarWidth", NULL);
    prefs->sidebar_width = sidebar >= MIN_SIDEBAR_WIDTH ? sidebar : 170;
    int inspector = g_key_file_get_integer(config, "View", "InspectorWidth", NULL);
    prefs->inspector_width = MAX(MIN_INSPECTOR_WIDTH, inspector);
    int preview = g_key_file_get_integer(config, "View", "PreviewHeight", NULL);
    if (preview <= 0)
        preview = g_key_file_get_integer(config, "View", "TextPreviewHeight", NULL);
    prefs->preview_height = preview > 0 ? CLAMP(preview, MIN_PREVIEW_HEIGHT, MAX_PREVIEW_HEIGHT) : 184;
    fm_columns_load(&prefs->column_layout, config);
    settings->saved = *prefs;
}

void fm_settings_clear(FmSettings *settings)
{
    g_clear_pointer(&settings->config, g_key_file_unref);
    g_clear_pointer(&settings->bookmarks, g_ptr_array_unref);
    g_clear_pointer(&settings->changed_folder_views, g_hash_table_unref);
}

static void merge_preferences(GKeyFile *config, const FmPreferences *prefs, const FmPreferences *saved)
{
    if (prefs->width != saved->width)
        g_key_file_set_integer(config, "Window", "Width", prefs->width);
    if (prefs->height != saved->height)
        g_key_file_set_integer(config, "Window", "Height", prefs->height);
    if (prefs->maximized != saved->maximized)
        g_key_file_set_boolean(config, "Window", "Maximized", prefs->maximized);
    if (prefs->hidden != saved->hidden)
        g_key_file_set_boolean(config, "View", "Hidden", prefs->hidden);
    if (prefs->inspector_visible != saved->inspector_visible)
        g_key_file_set_boolean(config, "View", "Inspector", prefs->inspector_visible);
    if (prefs->sidebar_width != saved->sidebar_width)
        g_key_file_set_integer(config, "View", "SidebarWidth", prefs->sidebar_width);
    if (prefs->inspector_width != saved->inspector_width)
        g_key_file_set_integer(config, "View", "InspectorWidth", prefs->inspector_width);
    if (prefs->preview_height != saved->preview_height)
        g_key_file_set_integer(config, "View", "PreviewHeight", prefs->preview_height);

    const FmColumnLayout *layout = &prefs->column_layout;
    gboolean order = memcmp(layout->order, saved->column_layout.order, sizeof layout->order) != 0;
    gboolean visible = layout->visible != saved->column_layout.visible;
    if (order || visible) {
        FmColumnLayout merged;
        fm_columns_load(&merged, config);
        if (order)
            memcpy(merged.order, layout->order, sizeof merged.order);
        if (visible)
            merged.visible = layout->visible;
        fm_columns_save(&merged, config);
    }
}

static gboolean update_locked(FmSettings *settings, const char *path, GFile *bookmark, gboolean add,
                              GPtrArray *tabs, guint active, GError **error)
{
    g_autoptr(GKeyFile) config = g_key_file_new();
    g_autoptr(GError) failure = NULL;
    if (!g_key_file_load_from_file(config, path, G_KEY_FILE_KEEP_COMMENTS | G_KEY_FILE_KEEP_TRANSLATIONS, &failure) &&
        !g_error_matches(failure, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
        g_propagate_error(error, g_steal_pointer(&failure));
        return FALSE;
    }

    merge_preferences(config, &settings->prefs, &settings->saved);
    fm_session_sanitize(config);
    if (!update_bookmarks(config, bookmark, add, error))
        return FALSE;
    GHashTableIter iter;
    gpointer folder, view;
    g_hash_table_iter_init(&iter, settings->changed_folder_views);
    while (g_hash_table_iter_next(&iter, &folder, &view))
        fm_folder_view_save(config, folder, view);
    if (tabs)
        fm_session_save(config, tabs, active);

    gsize length;
    g_autofree char *contents = g_key_file_to_data(config, &length, NULL);
    if (!g_file_set_contents_full(path, contents, length, G_FILE_SET_CONTENTS_CONSISTENT, 0600, error))
        return FALSE;

    /* This window still displays its own preferences, even when the latest
     * file includes a different value saved by another window. */
    settings->saved = settings->prefs;
    g_key_file_unref(settings->config);
    settings->config = g_steal_pointer(&config);
    if (bookmark) {
        g_ptr_array_unref(settings->bookmarks);
        settings->bookmarks = load_bookmarks(settings->config);
    }
    g_hash_table_remove_all(settings->changed_folder_views);
    return TRUE;
}

static gboolean update_settings(FmSettings *settings, GFile *bookmark, gboolean add,
                                GPtrArray *tabs, guint active, GError **error)
{
    g_autofree char *path = settings_path();
    g_autofree char *directory = g_path_get_dirname(path);
    g_autofree char *lock_path = g_strconcat(path, ".lock", NULL);
    int lock = -1;
    if (g_mkdir_with_parents(directory, 0700) == 0)
        lock = g_open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock >= 0) {
        int acquired;
        do {
            acquired = flock(lock, LOCK_EX);
        } while (acquired < 0 && errno == EINTR);
        if (acquired == 0) {
            gboolean ok = update_locked(settings, path, bookmark, add, tabs, active, error);
            g_close(lock, NULL);
            return ok;
        }
    }
    int code = errno;
    if (lock >= 0)
        g_close(lock, NULL);
    g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(code), "Cannot lock settings: %s", g_strerror(code));
    return FALSE;
}

gboolean fm_settings_save(FmSettings *settings, GPtrArray *tabs, guint active, GError **error)
{
    return update_settings(settings, NULL, FALSE, tabs, active, error);
}

gboolean fm_settings_set_bookmark(FmSettings *settings, GFile *folder, gboolean add, GError **error)
{
    g_autofree char *uri = fm_file_uri(folder);
    if (!uri) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Cannot bookmark an invalid location.");
        return FALSE;
    }
    g_autoptr(GFile) safe = g_file_new_for_uri(uri);
    return update_settings(settings, safe, add, NULL, 0, error);
}
