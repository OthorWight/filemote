#include "settings.h"
#include "uri.h"

#include <glib/gstdio.h>
#include <string.h>

static void bookmarks(void)
{
    g_auto(FmSettings) first = { 0 }, second = { 0 };
    g_autoptr(GFile) a = g_file_new_for_path("/a");
    g_autoptr(GFile) b = g_file_new_for_path("/b");
    g_autoptr(GFile) c = g_file_new_for_path("/c");
    fm_settings_load(&first);
    fm_settings_load(&second);
    g_assert_true(fm_settings_set_bookmark(&first, a, TRUE, NULL));
    g_assert_true(fm_settings_set_bookmark(&second, b, TRUE, NULL));
    g_assert_cmpuint(second.bookmarks->len, ==, 2);
    g_assert_true(g_file_equal(g_ptr_array_index(second.bookmarks, 0), a));
    g_assert_true(g_file_equal(g_ptr_array_index(second.bookmarks, 1), b));

    /* A stale addition cannot duplicate a bookmark or resurrect a removed one. */
    g_assert_true(fm_settings_set_bookmark(&first, b, TRUE, NULL));
    g_assert_cmpuint(first.bookmarks->len, ==, 2);
    g_assert_true(fm_settings_set_bookmark(&second, a, FALSE, NULL));
    g_assert_true(fm_settings_set_bookmark(&first, c, TRUE, NULL));
    g_assert_true(fm_settings_set_bookmark(&second, b, FALSE, NULL));
    g_assert_true(fm_settings_save(&first, NULL, 0, NULL));

    g_auto(FmSettings) final = { 0 };
    fm_settings_load(&final);
    g_assert_cmpuint(final.bookmarks->len, ==, 1);
    g_assert_true(g_file_equal(g_ptr_array_index(final.bookmarks, 0), c));
    g_assert_true(fm_settings_set_bookmark(&final, c, FALSE, NULL));
    g_assert_cmpuint(final.bookmarks->len, ==, 0);
}

static gpointer add_bookmarks(gpointer data)
{
    const char *prefix = data;
    g_auto(FmSettings) window = { 0 };
    fm_settings_load(&window);
    for (int i = 0; i < 8; i++) {
        g_autofree char *path = g_strdup_printf("/%s/%d", prefix, i);
        g_autoptr(GFile) folder = g_file_new_for_path(path);
        g_assert_true(fm_settings_set_bookmark(&window, folder, TRUE, NULL));
    }
    return NULL;
}

static void concurrent_writers(void)
{
    GThread *first = g_thread_new("first", add_bookmarks, "first");
    GThread *second = g_thread_new("second", add_bookmarks, "second");
    g_thread_join(first);
    g_thread_join(second);
    g_auto(FmSettings) final = { 0 };
    fm_settings_load(&final);
    g_assert_cmpuint(final.bookmarks->len, ==, 16);
}

static void preferences(void)
{
    g_auto(FmSettings) first = { 0 }, second = { 0 };
    fm_settings_load(&first);
    fm_settings_load(&second);
    first.prefs.width = 1240;
    first.prefs.maximized = TRUE;
    first.prefs.hidden = TRUE;
    first.prefs.sidebar_width = 230;
    first.prefs.preview_height = 304;
    first.prefs.column_layout.order[0] = COL_SIZE;
    first.prefs.column_layout.order[1] = COL_NAME;
    g_assert_true(fm_settings_save(&first, NULL, 0, NULL));

    second.prefs.height = 850;
    second.prefs.inspector_visible = FALSE;
    second.prefs.inspector_width = 390;
    second.prefs.column_layout.visible = (1u << COL_NAME) | (1u << COL_OWNER);
    g_assert_true(fm_settings_save(&second, NULL, 0, NULL));
    /* Another save must still compare against this window's local values. */
    g_assert_true(fm_settings_save(&second, NULL, 0, NULL));
    g_assert_true(fm_settings_save(&first, NULL, 0, NULL));

    g_auto(FmSettings) final = { 0 };
    fm_settings_load(&final);
    g_assert_cmpint(final.prefs.width, ==, 1240);
    g_assert_cmpint(final.prefs.height, ==, 850);
    g_assert_true(final.prefs.maximized);
    g_assert_true(final.prefs.hidden);
    g_assert_false(final.prefs.inspector_visible);
    g_assert_cmpint(final.prefs.sidebar_width, ==, 230);
    g_assert_cmpint(final.prefs.inspector_width, ==, 390);
    g_assert_cmpint(final.prefs.preview_height, ==, 304);
    g_assert_cmpuint(final.prefs.column_layout.visible, ==, second.prefs.column_layout.visible);
    g_assert_cmpint(final.prefs.column_layout.order[0], ==, COL_SIZE);
}

static void session(void)
{
    g_auto(FmSettings) first = { 0 }, second = { 0 };
    fm_settings_load(&first);
    fm_settings_load(&second);
    g_autoptr(GFile) a = g_file_new_for_path("/a");
    g_autoptr(GFile) b = g_file_new_for_path("/b");
    g_autoptr(GPtrArray) tabs = fm_session_new();
    g_ptr_array_add(tabs, fm_saved_tab_new(a, NULL, 0, FALSE));
    FmFolderView view = fm_folder_view_default();
    view.grid = TRUE;
    g_hash_table_insert(first.changed_folder_views, g_object_ref(a), g_memdup2(&view, sizeof view));
    g_assert_true(fm_settings_save(&first, tabs, 0, NULL));
    g_assert_true(fm_settings_set_bookmark(&second, b, TRUE, NULL));
    guint active;
    g_autoptr(GPtrArray) previous = fm_session_load(second.config, &active);
    g_assert_cmpuint(previous->len, ==, 1);
    g_assert_true(fm_folder_view_load(second.config, a).grid);

    g_ptr_array_add(tabs, fm_saved_tab_new(b, a, 320, TRUE));
    g_assert_true(fm_settings_save(&second, tabs, 1, NULL));
    g_auto(FmSettings) final = { 0 };
    fm_settings_load(&final);
    g_autoptr(GPtrArray) restored = fm_session_load(final.config, &active);
    g_assert_cmpuint(restored->len, ==, 2);
    g_assert_cmpuint(active, ==, 1);
    FmSavedTab *tab = g_ptr_array_index(restored, active);
    g_assert_true(g_file_equal(tab->left, b));
    g_assert_true(g_file_equal(tab->right, a));
    g_assert_true(tab->active_right);
    g_assert_cmpint(tab->divider, ==, 320);
}

static void failed_save(void)
{
    g_auto(FmSettings) settings = { 0 };
    fm_settings_load(&settings);
    settings.prefs.hidden = TRUE;
    g_autofree char *directory = g_build_filename(g_get_user_config_dir(), "filemote", NULL);
    g_autofree char *path = g_build_filename(directory, "settings.ini", NULL);
    g_assert_cmpint(g_mkdir_with_parents(directory, 0700), ==, 0);
    g_assert_true(g_file_set_contents(path, "[broken", -1, NULL));
    g_autoptr(GFile) folder = g_file_new_for_path("/a");
    g_autoptr(GError) error = NULL;
    g_assert_false(fm_settings_set_bookmark(&settings, folder, TRUE, &error));
    g_assert_nonnull(error);
    g_assert_cmpuint(settings.bookmarks->len, ==, 0);
    g_autofree char *contents = NULL;
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "[broken");

    g_assert_true(g_file_set_contents(path, "[View]\nTextPreviewHeight=300\n", -1, NULL));
    g_assert_true(fm_settings_set_bookmark(&settings, folder, TRUE, NULL));
    g_auto(FmSettings) final = { 0 };
    fm_settings_load(&final);
    g_assert_true(final.prefs.hidden);
    g_assert_cmpint(final.prefs.preview_height, ==, 300);
    g_assert_cmpuint(final.bookmarks->len, ==, 1);
}

static const char remote[] = "sftp://alice:dummyPassword;auth=dummyAuth@host:2222/a%2Fb%20c";
static const char clean[] = "sftp://alice@host:2222/a%2Fb%20c";

static void remote_locations(void)
{
    g_autoptr(GFile) file = g_file_new_for_uri(remote);
    g_autoptr(GFile) restored = g_file_new_for_uri(clean);
    g_autofree char *label = fm_location_label(file);
    g_assert_cmpstr(label, ==, clean);
    g_auto(FmSettings) settings = { 0 };
    fm_settings_load(&settings);
    g_assert_true(fm_settings_set_bookmark(&settings, file, TRUE, NULL));
    g_assert_true(fm_settings_set_bookmark(&settings, restored, TRUE, NULL));
    g_assert_cmpuint(settings.bookmarks->len, ==, 1);
    g_assert_true(g_file_equal(g_ptr_array_index(settings.bookmarks, 0), restored));

    g_autoptr(GPtrArray) tabs = fm_session_new();
    g_ptr_array_add(tabs, fm_saved_tab_new(file, file, 350, TRUE));
    FmFolderView view = fm_folder_view_default();
    view.grid = TRUE;
    g_hash_table_insert(settings.changed_folder_views, g_object_ref(file), g_memdup2(&view, sizeof view));
    g_assert_true(fm_settings_save(&settings, tabs, 0, NULL));
    g_autofree char *serialized = g_key_file_to_data(settings.config, NULL, NULL);
    g_assert_null(strstr(serialized, "dummy"));
    g_assert_true(fm_folder_view_load(settings.config, restored).grid);
    guint active;
    g_autoptr(GPtrArray) loaded = fm_session_load(settings.config, &active);
    g_assert_cmpuint(loaded->len, ==, 1);
    FmSavedTab *tab = g_ptr_array_index(loaded, 0);
    g_assert_true(g_file_equal(tab->left, restored));
    g_assert_true(g_file_equal(tab->right, restored));
    g_assert_true(fm_settings_set_bookmark(&settings, file, FALSE, NULL));
    g_assert_cmpuint(settings.bookmarks->len, ==, 0);
}

static void uri_components(void)
{
    const struct { const char *input, *expected; } cases[] = {
        { "sftp://bob%40work:p%40ss@[::1]:2222/a%2Fb", "sftp://bob%40work@[::1]:2222/a%2Fb" },
        { "sftp://bob;AUTH=dummy@host/path", "sftp://bob@host/path" },
        { "sftp://:dummy@host/path", "sftp://host/path" },
        { "smb://GROUP;bob:dummy@host/share", "smb://GROUP;bob@host/share" },
        { "https://host/path?view=a%26b&%74oken=dummy&sort=name#part", "https://host/path?view=a%26b&sort=name#part" },
        { "https://host/path?X-Amz-Signature=dummy&api-key=dummy#access_token=dummy", "https://host/path" },
        { "https://host/alice:filename@work?view=grid#part", "https://host/alice:filename@work?view=grid#part" },
        { "sftp://bob:dummy@host:bad/path", NULL },
        { "trash:///", "trash:///" }
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autofree char *safe = fm_uri_without_credentials(cases[i].input);
        g_assert_cmpstr(safe, ==, cases[i].expected);
    }
    g_autoptr(GFile) local = g_file_new_for_path("/tmp/alice:notes@work?token=file");
    g_autofree char *path = fm_display_path(local);
    g_assert_cmpstr(path, ==, g_file_peek_path(local));
    g_autoptr(GFile) invalid = g_file_new_for_uri("sftp://bob:dummy@host:bad/path");
    g_autofree char *display = fm_display_path(invalid);
    g_assert_null(strstr(display, "dummy"));
}

static void legacy_locations(void)
{
    g_autofree char *dir = g_build_filename(g_get_user_config_dir(), "filemote", NULL);
    g_autofree char *path = g_build_filename(dir, "settings.ini", NULL);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_autoptr(GKeyFile) old = g_key_file_new();
    const char *bookmarks[] = { remote, clean };
    g_key_file_set_string_list(old, "View", "Bookmarks", bookmarks, 2);
    g_autofree char *entry = g_strdup_printf("('%s', '%s', 310, true)", remote, remote);
    const char *tabs[] = { entry };
    g_key_file_set_string_list(old, "Session", "Tabs", tabs, 1);
    g_autofree char *key = g_uri_escape_string(remote, NULL, FALSE);
    g_key_file_set_value(old, "Folder Views", key, "size;descending;grid;125;");
    g_assert_true(g_key_file_save_to_file(old, path, NULL));

    g_auto(FmSettings) settings = { 0 };
    fm_settings_load(&settings);
    g_autoptr(GFile) folder = g_file_new_for_uri(clean);
    g_assert_cmpuint(settings.bookmarks->len, ==, 1);
    g_assert_true(g_file_equal(g_ptr_array_index(settings.bookmarks, 0), folder));
    g_assert_cmpint(fm_folder_view_load(settings.config, folder).grid_zoom, ==, 125);
    guint active;
    g_autoptr(GPtrArray) loaded = fm_session_load(settings.config, &active);
    g_assert_cmpuint(loaded->len, ==, 1);
    FmSavedTab *tab = g_ptr_array_index(loaded, 0);
    g_assert_true(g_file_equal(tab->right, folder));
    g_assert_true(tab->active_right);

    /* A newer clean preference must win during an unrelated locked save. */
    g_autofree char *new_key = g_uri_escape_string(clean, NULL, FALSE);
    g_key_file_set_value(old, "Folder Views", new_key, "size;descending;grid;175;");
    g_assert_true(g_key_file_save_to_file(old, path, NULL));
    settings.prefs.hidden = TRUE;
    g_assert_true(fm_settings_save(&settings, NULL, 0, NULL));
    g_autofree char *contents = NULL;
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_null(strstr(contents, "dummy"));
    g_assert_cmpint(fm_folder_view_load(settings.config, folder).grid_zoom, ==, 175);
    g_assert_false(g_key_file_has_key(settings.config, "Folder Views", key, NULL));
}

static void invalid_tabs(void)
{
    g_autoptr(GKeyFile) config = g_key_file_new();
    const char *records[] = {
        "broken", "('file:///a', '', -1, true)", "('file:///b', 'file:///c', 420, true)",
        "('', '', 0, false)", "('invalid', 'file:///d', 120, true)", "(1, 2)"
    };
    g_key_file_set_string_list(config, "Session", "Tabs", records, G_N_ELEMENTS(records));
    const struct { int saved; guint restored; } cases[] = {
        { -1, 0 }, { 0, 0 }, { 2, 1 }, { 3, 1 }, { 4, 2 }, { 99, 2 }
    };
    for (guint i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_key_file_set_integer(config, "Session", "ActiveTab", cases[i].saved);
        guint active;
        g_autoptr(GPtrArray) tabs = fm_session_load(config, &active);
        g_assert_cmpuint(tabs->len, ==, 3);
        g_assert_cmpuint(active, ==, cases[i].restored);
        FmSavedTab *first = tabs->pdata[0], *split = tabs->pdata[1], *last = tabs->pdata[2];
        g_assert_cmpstr(g_file_peek_path(first->left), ==, "/a");
        g_assert_false(first->active_right);
        g_assert_cmpint(first->divider, ==, 0);
        g_assert_cmpstr(g_file_peek_path(split->left), ==, "/b");
        g_assert_cmpstr(g_file_peek_path(split->right), ==, "/c");
        g_assert_true(split->active_right);
        g_assert_cmpint(split->divider, ==, 420);
        g_assert_cmpstr(g_file_peek_path(last->left), ==, "/d");
        g_assert_null(last->right);
        g_assert_false(last->active_right);
    }
    g_key_file_set_string_list(config, "Session", "Tabs", records, 1);
    guint active = 42;
    g_autoptr(GPtrArray) empty = fm_session_load(config, &active);
    g_assert_cmpuint(empty->len, ==, 0);
    g_assert_cmpuint(active, ==, 0);
}

static void folder_views(void)
{
    g_autoptr(GKeyFile) config = g_key_file_new();
    g_autoptr(GFile) folder = g_file_new_for_path("/test");
    const char *key = "file%3A%2F%2F%2Ftest";
    g_key_file_set_value(config, "Folder Views", key, "obsolete;descending;grid;251;");
    FmFolderView view = fm_folder_view_load(config, folder);
    g_assert_cmpint(view.sort_column, ==, COL_NAME);
    g_assert_cmpint(view.sort_order, ==, GTK_SORT_ASCENDING);
    g_assert_true(view.grid);
    g_assert_cmpint(view.grid_zoom, ==, FM_GRID_ZOOM_DEFAULT);
    view = (FmFolderView) { COL_SIZE, GTK_SORT_DESCENDING, TRUE, FM_GRID_ZOOM_MAX };
    fm_folder_view_save(config, folder, &view);
    FmFolderView restored = fm_folder_view_load(config, folder);
    g_assert_cmpint(restored.sort_column, ==, COL_SIZE);
    g_assert_cmpint(restored.sort_order, ==, GTK_SORT_DESCENDING);
    g_assert_true(restored.grid);
    g_assert_cmpint(restored.grid_zoom, ==, FM_GRID_ZOOM_MAX);
    view = fm_folder_view_default();
    fm_folder_view_save(config, folder, &view);
    g_assert_false(g_key_file_has_key(config, "Folder Views", key, NULL));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
    g_test_add_func("/settings/bookmarks", bookmarks);
    g_test_add_func("/settings/concurrent-writers", concurrent_writers);
    g_test_add_func("/settings/preferences", preferences);
    g_test_add_func("/settings/last-closed", session);
    g_test_add_func("/settings/failed-save", failed_save);
    g_test_add_func("/settings/remote-locations", remote_locations);
    g_test_add_func("/settings/uri-components", uri_components);
    g_test_add_func("/settings/legacy-locations", legacy_locations);
    g_test_add_func("/settings/invalid-tabs", invalid_tabs);
    g_test_add_func("/settings/folder-views", folder_views);
    return g_test_run();
}
