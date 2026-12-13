#include "session.h"
#include "uri.h"

#include <string.h>

static void saved_tab_free(FmSavedTab *tab)
{
    g_clear_object(&tab->left);
    g_clear_object(&tab->right);
    g_free(tab);
}

FmSavedTab *fm_saved_tab_new(GFile *left, GFile *right, int divider, gboolean active_right)
{
    FmSavedTab *tab = g_new0(FmSavedTab, 1);
    tab->left = g_object_ref(left);
    tab->right = right ? g_object_ref(right) : NULL;
    tab->divider = divider;
    tab->active_right = active_right && right;
    return tab;
}

GPtrArray *fm_session_new(void)
{
    return g_ptr_array_new_with_free_func((GDestroyNotify) saved_tab_free);
}

static GFile *restore_location(const char *uri, gboolean *changed)
{
    if (!*uri)
        return NULL;
    g_autofree char *safe = fm_uri_without_credentials(uri);
    if (g_strcmp0(safe, uri))
        *changed = TRUE;
    return safe ? g_file_new_for_uri(safe) : NULL;
}

static GPtrArray *load_tabs(GKeyFile *settings, guint *active, gboolean *changed)
{
    GPtrArray *tabs = fm_session_new();
    g_auto(GStrv) entries = g_key_file_get_string_list(settings, "Session", "Tabs", NULL, NULL);
    guint preferred = MAX(0, g_key_file_get_integer(settings, "Session", "ActiveTab", NULL));
    *active = 0;
    for (guint i = 0; entries && entries[i]; i++) {
        g_autoptr(GVariant) entry = g_variant_parse(G_VARIANT_TYPE("(ssib)"), entries[i], NULL, NULL, NULL);
        if (!entry)
            continue;

        const char *left_uri, *right_uri;
        int divider;
        gboolean active_right;
        g_variant_get(entry, "(&s&sib)", &left_uri, &right_uri, &divider, &active_right);
        g_autoptr(GFile) left = restore_location(left_uri, changed);
        g_autoptr(GFile) right = restore_location(right_uri, changed);
        if (!left)
            left = g_steal_pointer(&right);
        if (!left)
            continue;

        if (i <= preferred)
            *active = tabs->len;
        g_ptr_array_add(tabs, fm_saved_tab_new(left, right, MAX(0, divider), active_right));
    }
    return tabs;
}

GPtrArray *fm_session_load(GKeyFile *settings, guint *active)
{
    gboolean changed = FALSE;
    return load_tabs(settings, active, &changed);
}

void fm_session_save(GKeyFile *settings, GPtrArray *tabs, guint active)
{
    g_auto(GStrv) entries = g_new0(char *, tabs->len + 1);
    for (guint i = 0; i < tabs->len; i++) {
        FmSavedTab *tab = g_ptr_array_index(tabs, i);
        g_autofree char *left = fm_file_uri(tab->left);
        g_autofree char *right = tab->right ? fm_file_uri(tab->right) : NULL;
        g_autoptr(GVariant) entry = g_variant_ref_sink(g_variant_new(
            "(ssib)", left ? left : "", right ? right : "", tab->divider, tab->active_right));
        entries[i] = g_variant_print(entry, FALSE);
    }
    g_key_file_set_string_list(settings, "Session", "Tabs", (const char *const *) entries, tabs->len);
    g_key_file_set_integer(settings, "Session", "ActiveTab", active);
}

FmFolderView fm_folder_view_default(void)
{
    return (FmFolderView) { COL_NAME, GTK_SORT_ASCENDING, FALSE, FM_GRID_ZOOM_DEFAULT };
}

static char *folder_key(GFile *folder)
{
    g_autofree char *uri = fm_file_uri(folder);
    return uri ? g_uri_escape_string(uri, NULL, FALSE) : NULL;
}

void fm_session_sanitize(GKeyFile *settings)
{
    g_autofree char *entries = g_key_file_get_value(settings, "Session", "Tabs", NULL);
    if (entries && strpbrk(entries, "@?#")) {
        gboolean changed = FALSE;
        guint active;
        g_autoptr(GPtrArray) tabs = load_tabs(settings, &active, &changed);
        if (changed)
            fm_session_save(settings, tabs, active);
    }

    /* Older folder keys contain a second layer of URI escaping. Prefer
     * an existing clean key if several entries map to the same location. */
    g_auto(GStrv) keys = g_key_file_get_keys(settings, "Folder Views", NULL, NULL);
    for (guint i = 0; keys && keys[i]; i++) {
        if (g_str_has_prefix(keys[i], "file%3A%2F%2F%2F"))
            continue;
        g_autofree char *uri = g_uri_unescape_string(keys[i], NULL);
        if (!uri || !strpbrk(uri, "@?#"))
            continue;
        g_autofree char *safe = fm_uri_without_credentials(uri);
        if (g_strcmp0(uri, safe) == 0)
            continue;
        if (safe) {
            g_autofree char *key = g_uri_escape_string(safe, NULL, FALSE);
            if (!g_key_file_has_key(settings, "Folder Views", key, NULL)) {
                g_autofree char *value = g_key_file_get_value(settings, "Folder Views", keys[i], NULL);
                if (value)
                    g_key_file_set_value(settings, "Folder Views", key, value);
            }
        }
        g_key_file_remove_key(settings, "Folder Views", keys[i], NULL);
    }
}

FmFolderView fm_folder_view_load(GKeyFile *settings, GFile *folder)
{
    FmFolderView view = fm_folder_view_default();
    g_autofree char *key = folder_key(folder);
    if (!key)
        return view;
    gsize count = 0;
    g_auto(GStrv) values = g_key_file_get_string_list(settings, "Folder Views", key, &count, NULL);
    if (count < 3)
        return view;

    for (Column column = 0; column < COL_COUNT; column++) {
        if (g_str_equal(values[0], fm_column_specs[column].id)) {
            view.sort_column = column;
            view.sort_order = g_str_equal(values[1], "descending") ? GTK_SORT_DESCENDING : GTK_SORT_ASCENDING;
            break;
        }
    }
    view.grid = g_str_equal(values[2], "grid");
    gint64 zoom;
    if (count >= 4 && g_ascii_string_to_signed(values[3], 10, FM_GRID_ZOOM_MIN, FM_GRID_ZOOM_MAX, &zoom, NULL))
        view.grid_zoom = (int) zoom;
    return view;
}

void fm_folder_view_save(GKeyFile *settings, GFile *folder, const FmFolderView *view)
{
    g_autofree char *key = folder_key(folder);
    if (!key)
        return;
    if (view->sort_column == COL_NAME && view->sort_order == GTK_SORT_ASCENDING &&
        !view->grid && view->grid_zoom == FM_GRID_ZOOM_DEFAULT) {
        g_key_file_remove_key(settings, "Folder Views", key, NULL);
        return;
    }

    g_autofree char *zoom = g_strdup_printf("%d", view->grid_zoom);
    const char *values[] = {
        fm_column_specs[view->sort_column].id,
        view->sort_order == GTK_SORT_DESCENDING ? "descending" : "ascending",
        view->grid ? "grid" : "list",
        zoom
    };
    g_key_file_set_string_list(settings, "Folder Views", key, values, G_N_ELEMENTS(values));
}
