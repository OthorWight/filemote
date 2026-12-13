#define _DEFAULT_SOURCE
#include "actions.h"
#include "drag.h"
#include "inspector.h"
#include "pane.h"
#include "places.h"
#include "settings.h"
#include "tab-strip.h"
#include "uri.h"
#include "widgets.h"

#define APP_ID "io.github.filemote.Filemote"
#define APP_VERSION "0.2.0"

enum { TAB_DRAG_HOVER_MS = 350 };

typedef enum {
    CMD_NEW_TAB, CMD_CLOSE_TAB, CMD_NEW_FOLDER, CMD_NEW_FILE, CMD_OPEN, CMD_RENAME, CMD_TRASH, CMD_DELETE,
    CMD_COMPRESS, CMD_EXTRACT_HERE, CMD_EXTRACT_TO,
    CMD_CUT, CMD_COPY, CMD_PASTE, CMD_SELECT_ALL, CMD_FILTER, CMD_LOCATION, CMD_BACK,
    CMD_FORWARD, CMD_UP, CMD_HOME, CMD_BOOKMARK, CMD_HIDDEN, CMD_LIST, CMD_GRID, CMD_COLUMNS,
    CMD_SORT, CMD_GRID_ZOOM_IN, CMD_GRID_ZOOM_OUT, CMD_GRID_ZOOM_RESET,
    CMD_SPLIT, CMD_OTHER_PANE, CMD_COPY_OTHER, CMD_MOVE_OTHER, CMD_INSPECTOR,
    CMD_REFRESH, CMD_NEXT_TAB, CMD_PREVIOUS_TAB, CMD_PALETTE, CMD_ABOUT, CMD_QUIT, CMD_SEPARATOR
} CommandId;

typedef struct {
    CommandId id;
    const char *name;
    const char *label;
    const char *accelerator;
} Command;

static const Command commands[] = {
    { CMD_NEW_TAB, "new-tab", "New Tab", "<Primary>t" },
    { CMD_CLOSE_TAB, "close-tab", "Close Tab", "<Primary>w" },
    { CMD_NEW_FOLDER, "new-folder", "New Folder…", "<Primary><Shift>n" },
    { CMD_NEW_FILE, "new-file", "New File…", "<Primary><Alt>n" },
    { CMD_OPEN, "open", "Open", NULL },
    { CMD_RENAME, "rename", "Rename…", "F2" },
    { CMD_TRASH, "trash", "Move to Trash…", "Delete" },
    { CMD_DELETE, "delete-permanently", "Delete Permanently…", "<Shift>Delete" },
    { CMD_COMPRESS, "compress", "Compress…", NULL },
    { CMD_EXTRACT_HERE, "extract-here", "Extract Here", NULL },
    { CMD_EXTRACT_TO, "extract-to", "Extract To…", NULL },
    { CMD_CUT, "cut", "Cut", "<Primary>x" },
    { CMD_COPY, "copy", "Copy", "<Primary>c" },
    { CMD_PASTE, "paste", "Paste", "<Primary>v" },
    { CMD_SELECT_ALL, "select-all", "Select All", "<Primary>a" },
    { CMD_FILTER, "filter", "Find in Folder", "<Primary>f" },
    { CMD_LOCATION, "location", "Go to Location", "<Primary>l" },
    { CMD_BACK, "back", "Back", "<Alt>Left" },
    { CMD_FORWARD, "forward", "Forward", "<Alt>Right" },
    { CMD_UP, "up", "Open Parent Folder", "<Alt>Up" },
    { CMD_HOME, "home", "Open Home", "<Alt>Home" },
    { CMD_BOOKMARK, "bookmark", "Toggle Folder Bookmark", "<Primary>d" },
    { CMD_HIDDEN, "hidden", "Show Hidden Files", "<Primary>period" },
    { CMD_LIST, "list", "List View", "<Primary>1" },
    { CMD_GRID, "grid", "Grid View", "<Primary>2" },
    { CMD_COLUMNS, "columns", "Columns…", NULL },
    { CMD_SORT, "sort", "Sort…", NULL },
    { CMD_GRID_ZOOM_IN, "grid-zoom-in", "Zoom In", "<Primary>plus" },
    { CMD_GRID_ZOOM_OUT, "grid-zoom-out", "Zoom Out", "<Primary>minus" },
    { CMD_GRID_ZOOM_RESET, "grid-zoom-reset", "Reset Zoom", "<Primary>0" },
    { CMD_SPLIT, "split", "Split View", "F3" },
    { CMD_OTHER_PANE, "other-pane", "Focus Other Pane", "F6" },
    { CMD_COPY_OTHER, "copy-other", "Copy to Other Pane", "F7" },
    { CMD_MOVE_OTHER, "move-other", "Move to Other Pane", "<Shift>F7" },
    { CMD_INSPECTOR, "inspector", "Show Inspector", "<Primary>i" },
    { CMD_REFRESH, "refresh", "Refresh Folder", "F5" },
    { CMD_NEXT_TAB, "next-tab", "Next Tab", "<Primary>Tab" },
    { CMD_PREVIOUS_TAB, "previous-tab", "Previous Tab", "<Primary><Shift>Tab" },
    { CMD_PALETTE, "palette", "Command Palette…", "<Primary>k" },
    { CMD_ABOUT, "about", "About Filemote", NULL },
    { CMD_QUIT, "quit", "Quit", "<Primary>q" },
};

typedef struct _App App;

typedef struct {
    App *app;
    GtkWidget *marker, *content, *label, *tab;
    FmPane *left, *right, *active;
    guint tab_hover;
} Workspace;

typedef struct {
    App *app;
    GtkWindow *window;
    GtkWidget *entry;
    GtkListBox *list;
    GtkAdjustment *scroll;
    char *query;
} Palette;

struct _App {
    GtkApplication *application;
    GtkWindow *window;
    GtkWidget *notebook, *workspaces, *status, *notice;
    GtkWidget *grid_zoom_controls, *grid_zoom_reset;
    GtkPaned *sidebar_split;
    FmInspector *inspector;
    FmPlaces *places;
    Workspace *current;
    FmActions *actions;
    FmSettings settings;
    GSettings *interface_settings;
    GtkCssProvider *desktop_css;
    guint notice_timeout;
    char **arguments;
    gboolean initial_split, closing;
};

static void update_chrome(App *app);
static void command_run(App *app, CommandId id);
static Workspace *make_workspace(App *app, GFile *initial, GFile *right);
static void select_workspace(App *app, Workspace *workspace);

static FmPane *active_pane(gpointer data)
{
    App *app = data;
    return app->current ? app->current->active : NULL;
}

static FmPane *other_pane(Workspace *workspace)
{
    return workspace->active == workspace->left ? workspace->right : workspace->left;
}

static GFile *pane_path(FmPane *pane)
{
    GFile *file = fm_pane_requested_location(pane);
    return file ? file : fm_pane_saved_location(pane);
}

static Workspace *workspace_at(App *app, int page)
{
    GtkWidget *marker = gtk_notebook_get_nth_page(GTK_NOTEBOOK(app->notebook), page);
    return marker ? g_object_get_data(G_OBJECT(marker), "filemote-workspace") : NULL;
}

static gboolean clear_notice(gpointer data)
{
    App *app = data;
    app->notice_timeout = 0;
    gtk_label_set_text(GTK_LABEL(app->notice), "");
    gtk_widget_set_tooltip_text(app->notice, NULL);
    return G_SOURCE_REMOVE;
}

static void report(const char *text, gpointer data)
{
    App *app = data;
    if (app->closing)
        return;

    if (app->notice_timeout)
        g_source_remove(app->notice_timeout);
    app->notice_timeout = 0;

    g_autofree char *line = g_strdup(text);
    for (char *c = line; *c; c++) {
        if (*c == '\n')
            *c = ' ';
    }
    gtk_label_set_text(GTK_LABEL(app->notice), line);
    gtk_widget_set_tooltip_text(app->notice, text);
    if (!fm_actions_busy(app->actions))
        app->notice_timeout = g_timeout_add_seconds(12, clear_notice, app);
}

static void refresh_affected(FmPane *pane, const FmOperation *operation)
{
    /* Recovery and formatting have no single set of file operation paths. */
    if (!operation || fm_operation_affects_folder(operation, fm_pane_saved_location(pane)) ||
        fm_operation_affects_folder(operation, fm_pane_requested_location(pane)))
        fm_pane_refresh(pane);
}

static void refresh_panes(const FmOperation *operation, gpointer data)
{
    App *app = data;
    int count = gtk_notebook_get_n_pages(GTK_NOTEBOOK(app->notebook));
    for (int i = 0; i < count; i++) {
        Workspace *workspace = workspace_at(app, i);
        refresh_affected(workspace->left, operation);
        if (workspace->right)
            refresh_affected(workspace->right, operation);
    }
    update_chrome(app);
}

static GPtrArray *collect_tabs(App *app, guint *active)
{
    GPtrArray *tabs = fm_session_new();
    GtkNotebook *notebook = GTK_NOTEBOOK(app->notebook);
    int count = gtk_notebook_get_n_pages(notebook);
    int current = gtk_notebook_get_current_page(notebook);
    for (int i = 0; i < count; i++) {
        Workspace *workspace = workspace_at(app, i);
        GFile *left = fm_pane_saved_location(workspace->left);
        GFile *right = workspace->right ? fm_pane_saved_location(workspace->right) : NULL;
        if (!left)
            continue;
        if (i <= current)
            *active = tabs->len;
        int divider = gtk_paned_get_position(GTK_PANED(workspace->content));
        g_ptr_array_add(tabs, fm_saved_tab_new(left, right, divider, workspace->active == workspace->right));
    }
    return tabs;
}

static void capture_geometry(gpointer data)
{
    App *app = data;
    FmPreferences *prefs = &app->settings.prefs;
    gtk_window_get_default_size(app->window, &prefs->width, &prefs->height);
    prefs->maximized = gtk_window_is_maximized(app->window);
    prefs->sidebar_width = gtk_paned_get_position(app->sidebar_split);
    fm_inspector_remember_width(app->inspector);
}

static void save_settings(App *app, gboolean remember_tabs)
{
    capture_geometry(app);
    guint active = 0;
    g_autoptr(GPtrArray) tabs = remember_tabs ? collect_tabs(app, &active) : NULL;
    g_autoptr(GError) error = NULL;
    if (!fm_settings_save(&app->settings, tabs, active, &error))
        report(error->message, app);
}

static void preview_resized(gpointer data)
{
    App *app = data;
    if (app->settings.prefs.preview_height != app->settings.saved.preview_height)
        save_settings(app, FALSE);
}

static void apply_desktop_theme(App *app)
{
    if (g_getenv("GTK_THEME"))
        return;

    GtkSettings *settings = gtk_settings_get_default();
    gboolean dark = FALSE;
    g_autofree char *theme = NULL;
    g_object_get(settings, "gtk-theme-name", &theme, "gtk-application-prefer-dark-theme", &dark, NULL);
    g_autofree char *lower = g_ascii_strdown(theme ? theme : "Adwaita", -1);
    dark = dark || g_str_has_suffix(lower, "-dark");

#if GTK_CHECK_VERSION(4, 20, 0)
    GtkInterfaceColorScheme scheme;
    g_object_get(settings, "gtk-interface-color-scheme", &scheme, NULL);
    if (scheme != GTK_INTERFACE_COLOR_SCHEME_UNSUPPORTED)
        dark = scheme == GTK_INTERFACE_COLOR_SCHEME_DARK;
#endif
    if (app->interface_settings) {
        g_autofree char *preference = g_settings_get_string(app->interface_settings, "color-scheme");
        if (g_str_equal(preference, "prefer-dark") || g_str_equal(preference, "prefer-light"))
            dark = g_str_equal(preference, "prefer-dark");
    }

    if (theme && g_str_has_suffix(lower, "-dark"))
        theme[strlen(theme) - 5] = '\0';

    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gtk_css_provider_load_named(app->desktop_css, theme && *theme ? theme : "Adwaita", dark ? "dark" : NULL);
    G_GNUC_END_IGNORE_DEPRECATIONS
#if GTK_CHECK_VERSION(4, 20, 0)
    g_object_set(app->desktop_css, "prefers-color-scheme",
                 dark ? GTK_INTERFACE_COLOR_SCHEME_DARK : GTK_INTERFACE_COLOR_SCHEME_LIGHT, NULL);
#endif
}

static void desktop_appearance_changed(GObject *object, gpointer detail, gpointer data)
{
    (void) object;
    (void) detail;
    apply_desktop_theme(data);
}

static void load_appearance(App *app)
{
    GdkDisplay *display = gdk_display_get_default();
    g_autoptr(GtkCssProvider) style = gtk_css_provider_new();
    gtk_css_provider_load_from_resource(style, "/io/github/filemote/Filemote/style.css");
    gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(style),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    if (g_getenv("GTK_THEME"))
        return;

    app->desktop_css = gtk_css_provider_new();
    gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(app->desktop_css),
                                               GTK_STYLE_PROVIDER_PRIORITY_SETTINGS + 1);
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE) : NULL;
    if (schema && g_settings_schema_has_key(schema, "color-scheme")) {
        app->interface_settings = g_settings_new_full(schema, NULL, NULL);
        g_signal_connect(app->interface_settings, "changed::color-scheme",
                         G_CALLBACK(desktop_appearance_changed), app);
    }
    GtkSettings *settings = gtk_settings_get_default();
    g_signal_connect(settings, "notify::gtk-theme-name", G_CALLBACK(desktop_appearance_changed), app);
    g_signal_connect(settings, "notify::gtk-application-prefer-dark-theme",
                     G_CALLBACK(desktop_appearance_changed), app);
#if GTK_CHECK_VERSION(4, 20, 0)
    g_signal_connect(settings, "notify::gtk-interface-color-scheme",
                     G_CALLBACK(desktop_appearance_changed), app);
#endif
    apply_desktop_theme(app);
}

static void mount_removed(GFile *root, gpointer data)
{
    App *app = data;
    gboolean affected = FALSE;
    int count = gtk_notebook_get_n_pages(GTK_NOTEBOOK(app->notebook));
    for (int i = 0; i < count; i++) {
        Workspace *workspace = workspace_at(app, i);
        affected |= fm_pane_mount_removed(workspace->left, root);
        if (workspace->right)
            affected |= fm_pane_mount_removed(workspace->right, root);
    }
    if (affected && !fm_actions_device_busy(app->actions))
        report("Drive disconnected.", app);
}

static void enable(App *app, const char *name, gboolean enabled)
{
    GAction *action = g_action_map_lookup_action(G_ACTION_MAP(app->window), name);
    g_simple_action_set_enabled(G_SIMPLE_ACTION(action), enabled);
}

static void check(App *app, const char *name, gboolean state)
{
    GAction *action = g_action_map_lookup_action(G_ACTION_MAP(app->window), name);
    g_simple_action_set_state(G_SIMPLE_ACTION(action), g_variant_new_boolean(state));
}

static void update_status(App *app, FmPane *pane, guint count, guint selected)
{
    g_autoptr(GString) summary = g_string_new(NULL);
    if (fm_pane_is_unavailable(pane)) {
        g_string_append(summary, "Folder unavailable");
    } else if (fm_pane_is_filtered(pane)) {
        guint total = fm_pane_unfiltered_count(pane);
        g_string_append_printf(summary, total == 1 ? "%u of %u item" : "%u of %u items", count, total);
    } else {
        g_string_append_printf(summary, count == 1 ? "%u item" : "%u items", count);
    }

    if (selected) {
        g_string_append_printf(summary, "  ·  %u selected", selected);
        guint64 bytes;
        if (fm_pane_selection_size(pane, &bytes)) {
            g_autofree char *size = g_format_size(bytes);
            g_string_append_printf(summary, "  ·  %s", size);
        }
    }

    gtk_label_set_text(GTK_LABEL(app->status), summary->str);
    gtk_widget_set_tooltip_text(app->status, summary->str);
}

static void update_file_commands(App *app, FmPane *pane, guint selected)
{
    GFile *location = fm_pane_location(pane);
    gboolean idle = !fm_actions_busy(app->actions);
    FmPane *other = other_pane(app->current);
    g_autoptr(GFile) transfer_folder = fm_pane_drop_folder(pane, NULL);
    g_autoptr(GFile) other_folder = other ? fm_pane_drop_folder(other, NULL) : NULL;
    gboolean can_write_here = transfer_folder && idle;
    gboolean transfer = selected && can_write_here && other_folder;
    enable(app, "copy-other", transfer);
    enable(app, "move-other", transfer);
    gboolean writable_action = location && idle;
    enable(app, "rename", selected == 1 && writable_action);
    enable(app, "trash", selected > 0 && writable_action && !g_file_has_uri_scheme(location, "trash"));
    enable(app, "delete-permanently", selected > 0 && writable_action);
    enable(app, "paste", can_write_here);
    enable(app, "new-file", can_write_here);
    enable(app, "new-folder", can_write_here);
    enable(app, "compress", selected && can_write_here);
    gboolean extract = can_write_here && fm_pane_selection_is_archives(pane);
    enable(app, "extract-here", extract);
    enable(app, "extract-to", extract);
}

static void busy_changed(gpointer data)
{
    App *app = data;
    FmPane *pane = active_pane(app);
    if (pane && !app->closing)
        update_file_commands(app, pane, fm_pane_selection_count(pane));
}

static void update_chrome(App *app)
{
    FmPane *pane = active_pane(app);
    if (!pane || app->closing)
        return;

    GFile *location = fm_pane_location(pane);
    guint selected = fm_pane_selection_count(pane);
    guint count = fm_pane_count(pane);
    gboolean split = app->current->right != NULL;
    GFile *display = fm_pane_saved_location(pane);
    g_autofree char *name = display ? fm_location_label(display) : NULL;
    g_autofree char *title = name ? g_strdup_printf("%s — Filemote", name) : g_strdup("Filemote");
    gtk_window_set_title(app->window, title);

    GFile *tab_file = pane_path(app->current->left);
    g_autofree char *tab_name = tab_file ? fm_location_label(tab_file) : g_strdup("Folder");
    gtk_label_set_text(GTK_LABEL(app->current->label), tab_name);
    g_autofree char *tab_path = tab_file ? fm_display_path(tab_file) : NULL;
    gtk_widget_set_tooltip_text(app->current->label, tab_path);
    fm_inspector_update(app->inspector, pane, selected);
    fm_places_highlight(app->places);

    update_status(app, pane, count, selected);

    check(app, "hidden", app->settings.prefs.hidden);
    check(app, "split", split);
    check(app, "inspector", app->settings.prefs.inspector_visible);
    gboolean grid = fm_pane_is_grid(pane);
    int zoom = fm_pane_grid_zoom(pane);
    check(app, "list", !grid);
    check(app, "grid", grid);
    gtk_widget_set_visible(app->grid_zoom_controls, grid);
    g_autofree char *zoom_label = g_strdup_printf("%d%%", zoom);
    gtk_button_set_label(GTK_BUTTON(app->grid_zoom_reset), zoom_label);
    enable(app, "sort", location && !fm_pane_is_unavailable(pane));
    enable(app, "grid-zoom-in", grid && zoom < FM_GRID_ZOOM_MAX);
    enable(app, "grid-zoom-out", grid && zoom > FM_GRID_ZOOM_MIN);
    enable(app, "grid-zoom-reset", grid && zoom != FM_GRID_ZOOM_DEFAULT);
    enable(app, "back", fm_pane_can_back(pane));
    enable(app, "forward", fm_pane_can_forward(pane));
    g_autoptr(GFile) parent = location ? g_file_get_parent(location) : NULL;
    enable(app, "up", parent != NULL);
    enable(app, "refresh", display != NULL);
    enable(app, "bookmark", location != NULL);
    enable(app, "other-pane", split);
    enable(app, "open", count > 0);
    enable(app, "select-all", count > 0);
    enable(app, "copy", selected > 0);
    enable(app, "cut", selected > 0);
    update_file_commands(app, pane, selected);
    gboolean multiple = gtk_notebook_get_n_pages(GTK_NOTEBOOK(app->notebook)) > 1;
    enable(app, "next-tab", multiple);
    enable(app, "previous-tab", multiple);
}

static void pane_changed(FmPane *pane, gpointer data)
{
    Workspace *workspace = data;
    App *app = workspace->app;
    if (pane == workspace->left) {
        GFile *file = pane_path(pane);
        g_autofree char *name = file ? fm_location_label(file) : g_strdup("Folder");
        g_autofree char *path = file ? fm_display_path(file) : NULL;
        gtk_label_set_text(GTK_LABEL(workspace->label), name);
        gtk_widget_set_tooltip_text(workspace->label, path);
    }
    if (app->current == workspace && (pane == workspace->active || pane == other_pane(workspace)))
        update_chrome(app);
}

static void pane_focused(FmPane *pane, gpointer data)
{
    Workspace *workspace = data;
    if (workspace->active == pane)
        return;
    if (workspace->active)
        fm_pane_set_active(workspace->active, FALSE);
    workspace->active = pane;
    fm_pane_set_active(pane, TRUE);
    if (workspace->app->current == workspace)
        update_chrome(workspace->app);
}

static void pane_open(FmPane *pane, GFile *file, gpointer data)
{
    (void) pane;
    Workspace *workspace = data;
    fm_actions_open(workspace->app->actions, file);
}

static void pane_report(const char *message, gpointer data)
{
    Workspace *workspace = data;
    if (workspace->app->current == workspace)
        report(message, workspace->app);
}

static gboolean can_receive_files(gpointer data)
{
    Workspace *workspace = data;
    return !workspace->app->closing && !fm_actions_busy(workspace->app->actions);
}

static gboolean pane_receive_files(FmPane *pane, GPtrArray *files, GFile *folder, FmTransferMode mode, gpointer data)
{
    Workspace *workspace = data;
    if (!can_receive_files(workspace))
        return FALSE;
    pane_focused(pane, workspace);
    fm_pane_focus(pane);
    fm_actions_transfer(workspace->app->actions, files, folder, mode);
    return TRUE;
}

static const Command *get_command(CommandId id)
{
    return &commands[id];
}

static void menu_add(GMenu *menu, CommandId id)
{
    const Command *command = get_command(id);
    g_autofree char *action = g_strconcat("win.", command->name, NULL);
    g_menu_append(menu, command->label, action);
}

static GMenu *menu_section(GMenu *menu)
{
    GMenu *section = g_menu_new();
    g_menu_append_section(menu, NULL, G_MENU_MODEL(section));
    g_object_unref(section);
    return section;
}

static void pane_menu(FmPane *pane, GtkWidget *parent, const GdkRectangle *position, GFileInfo *info, gpointer data)
{
    Workspace *workspace = data;
    pane_focused(pane, data);
    g_autoptr(GMenu) menu = g_menu_new();
    GMenu *section = menu_section(menu);
    if (fm_pane_selection_count(pane)) {
        menu_add(section, CMD_OPEN);
        GFile *location = fm_pane_location(pane);
        if (location && info && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY) {
            g_autoptr(GFile) folder = g_file_get_child(location, g_file_info_get_name(info));
            fm_places_append_bookmark_action(workspace->app->places, section, folder);
        }
        section = menu_section(menu);
        menu_add(section, CMD_COMPRESS);
        if (fm_pane_selection_is_archives(pane)) {
            menu_add(section, CMD_EXTRACT_HERE);
            menu_add(section, CMD_EXTRACT_TO);
        }
        section = menu_section(menu);
        menu_add(section, CMD_CUT);
        menu_add(section, CMD_COPY);
        menu_add(section, CMD_PASTE);
        if (other_pane(workspace)) {
            menu_add(section, CMD_COPY_OTHER);
            menu_add(section, CMD_MOVE_OTHER);
        }
        section = menu_section(menu);
        menu_add(section, CMD_RENAME);
        if (location && !g_file_has_uri_scheme(location, "trash"))
            menu_add(section, CMD_TRASH);
        menu_add(section, CMD_DELETE);
    } else {
        menu_add(section, CMD_NEW_FOLDER);
        menu_add(section, CMD_NEW_FILE);
        menu_add(section, CMD_PASTE);
        section = menu_section(menu);
        menu_add(section, CMD_REFRESH);
    }

    fm_pane_popup_at(GTK_POPOVER(gtk_popover_menu_new_from_model(G_MENU_MODEL(menu))), parent, position);
}

static void pane_columns_changed(FmPane *pane, const FmColumnLayout *layout, gpointer data)
{
    Workspace *workspace = data;
    App *app = workspace->app;
    app->settings.prefs.column_layout = *layout;
    int count = gtk_notebook_get_n_pages(GTK_NOTEBOOK(app->notebook));
    for (int i = 0; i < count; i++) {
        Workspace *tab = workspace_at(app, i);
        if (tab->left != pane)
            fm_pane_apply_columns(tab->left, layout);
        if (tab->right && tab->right != pane)
            fm_pane_apply_columns(tab->right, layout);
    }
}

static FmFolderView pane_folder_view(GFile *folder, gpointer data)
{
    App *app = ((Workspace *) data)->app;
    FmFolderView *changed = g_hash_table_lookup(app->settings.changed_folder_views, folder);
    return changed ? *changed : fm_folder_view_load(app->settings.config, folder);
}

static void apply_view_to_matching_pane(FmPane *target, FmPane *source, GFile *folder, const FmFolderView *view)
{
    if (!target || target == source)
        return;
    GFile *location = fm_pane_location(target);
    if (location && g_file_equal(location, folder))
        fm_pane_apply_folder_view(target, view);
}

static void pane_folder_view_changed(FmPane *pane, GFile *folder, const FmFolderView *view, gpointer data)
{
    App *app = ((Workspace *) data)->app;
    g_hash_table_replace(app->settings.changed_folder_views, g_object_ref(folder), g_memdup2(view, sizeof *view));

    int count = gtk_notebook_get_n_pages(GTK_NOTEBOOK(app->notebook));
    for (int i = 0; i < count; i++) {
        Workspace *workspace = workspace_at(app, i);
        apply_view_to_matching_pane(workspace->left, pane, folder, view);
        apply_view_to_matching_pane(workspace->right, pane, folder, view);
    }
}

static FmPane *new_pane(Workspace *workspace, GFile *location)
{
    FmPaneCallbacks callbacks = {
        .focused = pane_focused,
        .changed = pane_changed,
        .open = pane_open,
        .menu = pane_menu,
        .can_receive = can_receive_files,
        .receive = pane_receive_files,
        .report = pane_report,
        .columns_changed = pane_columns_changed,
        .folder_view = pane_folder_view,
        .folder_view_changed = pane_folder_view_changed,
        .data = workspace
    };
    FmPane *pane = fm_pane_new(location, workspace->app->settings.prefs.hidden, &callbacks);
    fm_pane_apply_columns(pane, &workspace->app->settings.prefs.column_layout);
    return pane;
}

static void split_workspace(Workspace *workspace, GFile *right_location, gboolean focus_new)
{
    GtkPaned *paned = GTK_PANED(workspace->content);
    if (workspace->right) {
        if (workspace->active == workspace->right) {
            FmPane *right = workspace->right;
            g_autoptr(GtkWidget) retained = g_object_ref(fm_pane_widget(right));
            gtk_paned_set_end_child(paned, NULL);
            gtk_paned_set_start_child(paned, retained);
            workspace->left = right;
        } else {
            gtk_paned_set_end_child(paned, NULL);
        }
        workspace->right = NULL;
        fm_pane_set_compact(workspace->left, FALSE);
        fm_pane_focus(workspace->left);
        return;
    }

    g_autoptr(GFile) home = NULL;
    if (!right_location) {
        home = g_file_new_for_path(g_get_home_dir());
        right_location = pane_path(workspace->left);
        if (!right_location)
            right_location = home;
    }
    workspace->right = new_pane(workspace, right_location);
    fm_pane_set_compact(workspace->left, TRUE);
    fm_pane_set_compact(workspace->right, TRUE);
    gtk_paned_set_end_child(paned, fm_pane_widget(workspace->right));
    gtk_paned_set_position(paned, gtk_widget_get_width(workspace->content) > 10 ?
                          gtk_widget_get_width(workspace->content) / 2 : 370);
    if (focus_new) {
        pane_focused(workspace->right, workspace);
        fm_pane_focus(workspace->right);
    }
}

static void close_workspace(Workspace *workspace)
{
    App *app = workspace->app;
    if (gtk_notebook_get_n_pages(GTK_NOTEBOOK(app->notebook)) == 1) {
        gtk_window_close(app->window);
        return;
    }

    GtkWidget *content = workspace->content;
    int page = gtk_notebook_page_num(GTK_NOTEBOOK(app->notebook), workspace->marker);
    gtk_notebook_remove_page(GTK_NOTEBOOK(app->notebook), page);
    gtk_stack_remove(GTK_STACK(app->workspaces), content);
    update_chrome(app);
}

static void tab_close_clicked(GtkButton *button, gpointer data)
{
    (void) button;
    close_workspace(data);
}

static void select_workspace(App *app, Workspace *workspace)
{
    if (app->closing || !workspace || app->current == workspace)
        return;

    FmPane *active = workspace->active;
    app->current = workspace;
    gtk_stack_set_visible_child(GTK_STACK(app->workspaces), workspace->content);
    pane_focused(active, workspace);
    if (!gtk_widget_has_focus(app->notebook))
        fm_pane_focus(active);
    update_chrome(app);
}

static void tab_switched(GtkNotebook *notebook, GtkWidget *page, guint index, gpointer data)
{
    (void) notebook;
    (void) index;
    select_workspace(data, g_object_get_data(G_OBJECT(page), "filemote-workspace"));
}

static void tab_label_changed(GtkLabel *label, GParamSpec *property, gpointer data)
{
    (void) property;
    GtkWidget *widget = GTK_WIDGET(label);
    int width;

    /* The notebook allocates each tab's minimum width before scrolling. */
    gtk_widget_set_size_request(widget, -1, -1);
    gtk_widget_measure(widget, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &width, NULL, NULL);
    gtk_widget_set_size_request(widget, width, -1);
    gtk_widget_queue_resize(data);
}

static void activate_drag_tab(Workspace *workspace)
{
    App *app = workspace->app;
    if (app->closing || app->current == workspace)
        return;
    GtkNotebook *notebook = GTK_NOTEBOOK(app->notebook);
    int page = gtk_notebook_page_num(notebook, workspace->marker);
    if (page >= 0)
        gtk_notebook_set_current_page(notebook, page);
}

static gboolean tab_drag_hovered(gpointer data)
{
    Workspace *workspace = data;
    workspace->tab_hover = 0;
    activate_drag_tab(workspace);
    return G_SOURCE_REMOVE;
}

static void tab_drag_enter(GtkDropControllerMotion *motion, double x, double y, gpointer data)
{
    (void) x;
    (void) y;
    Workspace *workspace = data;
    if (!workspace->tab_hover && workspace->app->current != workspace &&
        fm_is_file_drop(gtk_drop_controller_motion_get_drop(motion)))
        workspace->tab_hover = g_timeout_add(TAB_DRAG_HOVER_MS, tab_drag_hovered, workspace);
}

static void tab_drag_leave(GtkDropControllerMotion *motion, gpointer data)
{
    (void) motion;
    Workspace *workspace = data;
    g_clear_handle_id(&workspace->tab_hover, g_source_remove);
}

static GFile *resolve_tab_drop(double x, double y, const char **filesystem, GtkWidget **highlight, gpointer data)
{
    (void) x;
    (void) y;
    Workspace *workspace = data;
    if (!can_receive_files(workspace))
        return NULL;
    *highlight = workspace->tab;
    return fm_pane_drop_folder(workspace->active, filesystem);
}

static gboolean receive_tab_drop(GPtrArray *files, GFile *folder, FmTransferMode mode, gpointer data)
{
    Workspace *workspace = data;
    activate_drag_tab(workspace);
    return pane_receive_files(workspace->active, files, folder, mode, workspace);
}

static void workspace_free(gpointer data)
{
    Workspace *workspace = data;
    g_clear_handle_id(&workspace->tab_hover, g_source_remove);
    g_free(workspace);
}

static Workspace *make_workspace(App *app, GFile *initial, GFile *right)
{
    Workspace *workspace = g_new0(Workspace, 1);
    workspace->app = app;
    workspace->content = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_add_css_class(workspace->content, "workspace");
    gtk_paned_set_shrink_start_child(GTK_PANED(workspace->content), FALSE);
    gtk_paned_set_shrink_end_child(GTK_PANED(workspace->content), FALSE);
    gtk_paned_set_resize_end_child(GTK_PANED(workspace->content), TRUE);
    g_object_set_data_full(G_OBJECT(workspace->content), "filemote-workspace", workspace, workspace_free);

    workspace->marker = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_object_set_data(G_OBJECT(workspace->marker), "filemote-workspace", workspace);

    GtkWidget *tab = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    g_autofree char *name = fm_location_label(initial);
    workspace->label = gtk_label_new(name);
    gtk_label_set_ellipsize(GTK_LABEL(workspace->label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(workspace->label), 20);
    gtk_box_append(GTK_BOX(tab), workspace->label);
    GtkWidget *close = fm_flat_icon("window-close-symbolic", "Close Tab (Ctrl+W)", NULL);
    g_signal_connect(close, "clicked", G_CALLBACK(tab_close_clicked), workspace);
    gtk_box_append(GTK_BOX(tab), close);

    workspace->left = new_pane(workspace, initial);
    workspace->active = workspace->left;
    fm_pane_set_active(workspace->left, TRUE);
    gtk_paned_set_start_child(GTK_PANED(workspace->content), fm_pane_widget(workspace->left));
    gtk_stack_add_child(GTK_STACK(app->workspaces), workspace->content);
    if (right)
        split_workspace(workspace, right, FALSE);

    int index = gtk_notebook_append_page(GTK_NOTEBOOK(app->notebook), workspace->marker, tab);
    workspace->tab = gtk_widget_get_parent(tab);
    GtkEventController *hover = gtk_drop_controller_motion_new();
    g_signal_connect(hover, "enter", G_CALLBACK(tab_drag_enter), workspace);
    g_signal_connect(hover, "leave", G_CALLBACK(tab_drag_leave), workspace);
    gtk_widget_add_controller(workspace->tab, hover);
    fm_drop_files_on(workspace->tab, resolve_tab_drop, receive_tab_drop, workspace);
    GtkWidget *tab_strip = gtk_widget_get_parent(app->notebook);
    tab_label_changed(GTK_LABEL(workspace->label), NULL, tab_strip);
    g_signal_connect_object(workspace->label, "notify::label", G_CALLBACK(tab_label_changed), tab_strip, 0);
    gtk_notebook_set_tab_reorderable(GTK_NOTEBOOK(app->notebook), workspace->marker, TRUE);
    gtk_notebook_set_current_page(GTK_NOTEBOOK(app->notebook), index);
    select_workspace(app, workspace);
    update_chrome(app);
    return workspace;
}

static void cycle_tab(App *app, int step)
{
    GtkNotebook *notebook = GTK_NOTEBOOK(app->notebook);
    int count = gtk_notebook_get_n_pages(notebook);
    int current = gtk_notebook_get_current_page(notebook);
    if (count > 1)
        gtk_notebook_set_current_page(notebook, (current + count + step) % count);
}

static void palette_free(Palette *palette)
{
    g_free(palette->query);
    g_free(palette);
}

static gboolean palette_filter(GtkListBoxRow *row, gpointer data)
{
    Palette *palette = data;
    const Command *command = g_object_get_data(G_OBJECT(row), "filemote-command");
    return fm_matches(command->label, palette->query);
}

static void palette_select_next(Palette *palette, int direction)
{
    GtkListBoxRow *current = gtk_list_box_get_selected_row(palette->list);
    int index = current ? gtk_list_box_row_get_index(current) : -1;
    if (!current && direction < 0)
        return;

    GtkListBoxRow *row;
    while ((row = gtk_list_box_get_row_at_index(palette->list, index += direction))) {
        if (gtk_widget_get_child_visible(GTK_WIDGET(row))) {
            gtk_list_box_select_row(palette->list, row);
            graphene_rect_t bounds;
            if (gtk_widget_compute_bounds(GTK_WIDGET(row), GTK_WIDGET(palette->list), &bounds))
                gtk_adjustment_clamp_page(palette->scroll, bounds.origin.y,
                                          bounds.origin.y + bounds.size.height);
            return;
        }
    }
}

static void palette_changed(GtkEditable *entry, gpointer data)
{
    Palette *palette = data;
    g_free(palette->query);
    palette->query = fm_fold_text(gtk_editable_get_text(entry));
    gtk_list_box_invalidate_filter(palette->list);
    gtk_adjustment_set_value(palette->scroll, 0);
    gtk_list_box_unselect_all(palette->list);
    palette_select_next(palette, 1);
}

static void palette_activate(GtkListBox *list, GtkListBoxRow *row, gpointer data)
{
    (void) list;
    Palette *palette = data;
    App *app = palette->app;
    const Command *command = g_object_get_data(G_OBJECT(row), "filemote-command");
    gtk_window_destroy(palette->window);
    command_run(app, command->id);
}

static gboolean palette_key(GtkEventControllerKey *controller, guint key, guint code,
                            GdkModifierType modifiers, gpointer data)
{
    (void) controller;
    (void) code;
    (void) modifiers;
    Palette *palette = data;
    switch (key) {
    case GDK_KEY_Escape:
        gtk_window_destroy(palette->window);
        return TRUE;
    case GDK_KEY_Up:
    case GDK_KEY_Down:
        palette_select_next(palette, key == GDK_KEY_Down ? 1 : -1);
        return TRUE;
    case GDK_KEY_Return:
    case GDK_KEY_KP_Enter: {
        GtkListBoxRow *row = gtk_list_box_get_selected_row(palette->list);
        if (row)
            palette_activate(palette->list, row, palette);
        return TRUE;
    }
    default:
        return FALSE;
    }
}

static void open_palette(App *app)
{
    Palette *palette = g_new0(Palette, 1);
    palette->app = app;
    palette->window = GTK_WINDOW(gtk_window_new());
    g_object_set_data_full(G_OBJECT(palette->window), "filemote-palette", palette, (GDestroyNotify) palette_free);
    gtk_window_set_title(palette->window, "Command Palette");
    gtk_window_set_default_size(palette->window, 485, 390);
    gtk_window_set_transient_for(palette->window, app->window);
    gtk_window_set_destroy_with_parent(palette->window, TRUE);
    gtk_window_set_modal(palette->window, TRUE);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 9);
    gtk_widget_add_css_class(box, "command-palette");
    gtk_window_set_child(palette->window, box);
    palette->entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(palette->entry), "Search commands");
    gtk_entry_set_icon_from_icon_name(GTK_ENTRY(palette->entry), GTK_ENTRY_ICON_PRIMARY, "system-search-symbolic");
    gtk_accessible_update_property(GTK_ACCESSIBLE(palette->entry), GTK_ACCESSIBLE_PROPERTY_LABEL, "Search commands", -1);
    gtk_box_append(GTK_BOX(box), palette->entry);

    GtkWidget *scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroller, TRUE);
    gtk_widget_add_css_class(scroller, "palette-surface");
    palette->scroll = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller));
    gtk_box_append(GTK_BOX(box), scroller);
    palette->list = GTK_LIST_BOX(gtk_list_box_new());
    gtk_list_box_set_selection_mode(palette->list, GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(palette->list, TRUE);
    gtk_list_box_set_filter_func(palette->list, palette_filter, palette, NULL);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), GTK_WIDGET(palette->list));

    GtkWidget *empty = gtk_label_new("No matching commands");
    gtk_widget_add_css_class(empty, "dim-label");
    gtk_list_box_set_placeholder(palette->list, empty);
    for (guint i = 0; i < G_N_ELEMENTS(commands); i++) {
        const Command *command = &commands[i];
        if (command->id == CMD_PALETTE ||
            !g_action_group_get_action_enabled(G_ACTION_GROUP(app->window), command->name))
            continue;

        GtkWidget *row = gtk_list_box_row_new();
        g_object_set_data(G_OBJECT(row), "filemote-command", (gpointer) command);
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class(line, "palette-row");
        GtkWidget *label = fm_text_label(command->label);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_box_append(GTK_BOX(line), label);
        if (command->accelerator) {
            GtkWidget *shortcut = gtk_shortcut_label_new(command->accelerator);
            gtk_widget_add_css_class(shortcut, "dim-label");
            gtk_box_append(GTK_BOX(line), shortcut);
        }
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), line);
        gtk_list_box_append(palette->list, row);
    }

    g_signal_connect(palette->entry, "changed", G_CALLBACK(palette_changed), palette);
    g_signal_connect(palette->list, "row-activated", G_CALLBACK(palette_activate), palette);
    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(palette_key), palette);
    gtk_widget_add_controller(GTK_WIDGET(palette->window), keys);
    gtk_window_set_focus(palette->window, palette->entry);
    palette_select_next(palette, 1);
    gtk_window_present(palette->window);
}

static void command_run(App *app, CommandId id)
{
    FmPane *pane = active_pane(app);
    if (!pane && id != CMD_QUIT)
        return;
    GFile *folder = pane ? fm_pane_location(pane) : NULL;
    g_autoptr(GFile) transfer_folder = pane ? fm_pane_drop_folder(pane, NULL) : NULL;
    g_autoptr(GFile) home = NULL;
    g_autoptr(GPtrArray) selected = NULL;
    switch (id) {
    case CMD_NEW_TAB:
        home = g_file_new_for_path(g_get_home_dir());
        make_workspace(app, folder ? folder : home, NULL);
        break;
    case CMD_CLOSE_TAB:
        close_workspace(app->current);
        return;
    case CMD_NEW_FOLDER:
    case CMD_NEW_FILE:
        if (transfer_folder)
            fm_actions_name(app->actions, id == CMD_NEW_FOLDER ? FM_NEW_FOLDER : FM_NEW_FILE, transfer_folder, NULL);
        break;
    case CMD_OPEN:
        fm_pane_open_selection(pane);
        break;
    case CMD_RENAME:
        selected = fm_pane_selection(pane);
        if (selected->len == 1)
            fm_actions_name(app->actions, FM_RENAME, folder, g_ptr_array_index(selected, 0));
        break;
    case CMD_TRASH:
    case CMD_DELETE:
        if (folder) {
            selected = fm_pane_selection(pane);
            fm_actions_delete(app->actions, selected, id == CMD_DELETE || g_file_has_uri_scheme(folder, "trash"));
        }
        break;
    case CMD_COMPRESS:
        if (transfer_folder) {
            selected = fm_pane_selection(pane);
            fm_actions_compress(app->actions, selected, transfer_folder);
        }
        break;
    case CMD_EXTRACT_HERE:
    case CMD_EXTRACT_TO:
        if (transfer_folder && fm_pane_selection_is_archives(pane)) {
            selected = fm_pane_selection(pane);
            FmPane *other = id == CMD_EXTRACT_TO ? other_pane(app->current) : NULL;
            g_autoptr(GFile) initial = other ? fm_pane_drop_folder(other, NULL) : NULL;
            fm_actions_extract(app->actions, selected, initial ? initial : transfer_folder, id == CMD_EXTRACT_TO);
        }
        break;
    case CMD_COPY:
    case CMD_CUT:
        selected = fm_pane_selection(pane);
        fm_actions_clip(app->actions, selected, id == CMD_CUT);
        break;
    case CMD_PASTE:
        if (transfer_folder)
            fm_actions_paste(app->actions, transfer_folder);
        break;
    case CMD_SELECT_ALL: fm_pane_select_all(pane); break;
    case CMD_FILTER: fm_pane_find(pane); break;
    case CMD_LOCATION: fm_pane_edit_location(pane); break;
    case CMD_BACK: fm_pane_back(pane); break;
    case CMD_FORWARD: fm_pane_forward(pane); break;
    case CMD_UP: fm_pane_up(pane); break;
    case CMD_HOME:
        home = g_file_new_for_path(g_get_home_dir());
        fm_pane_go(pane, home);
        break;
    case CMD_BOOKMARK:
        if (folder)
            fm_places_toggle_bookmark(app->places, folder);
        break;
    case CMD_HIDDEN:
        app->settings.prefs.hidden = !app->settings.prefs.hidden;
        for (int i = 0; i < gtk_notebook_get_n_pages(GTK_NOTEBOOK(app->notebook)); i++) {
            Workspace *workspace = workspace_at(app, i);
            fm_pane_set_hidden(workspace->left, app->settings.prefs.hidden);
            if (workspace->right)
                fm_pane_set_hidden(workspace->right, app->settings.prefs.hidden);
        }
        break;
    case CMD_LIST: fm_pane_set_grid(pane, FALSE); break;
    case CMD_GRID: fm_pane_set_grid(pane, TRUE); break;
    case CMD_COLUMNS: fm_pane_show_columns(pane); break;
    case CMD_SORT: fm_pane_show_sort(pane); break;
    case CMD_GRID_ZOOM_IN: fm_pane_set_grid_zoom(pane, fm_pane_grid_zoom(pane) + FM_GRID_ZOOM_STEP); break;
    case CMD_GRID_ZOOM_OUT: fm_pane_set_grid_zoom(pane, fm_pane_grid_zoom(pane) - FM_GRID_ZOOM_STEP); break;
    case CMD_GRID_ZOOM_RESET: fm_pane_set_grid_zoom(pane, FM_GRID_ZOOM_DEFAULT); break;
    case CMD_SPLIT: split_workspace(app->current, NULL, TRUE); break;
    case CMD_OTHER_PANE: {
        FmPane *other = other_pane(app->current);
        if (other) {
            pane_focused(other, app->current);
            fm_pane_focus(other);
        }
        break;
    }
    case CMD_COPY_OTHER:
    case CMD_MOVE_OTHER: {
        FmPane *other = other_pane(app->current);
        g_autoptr(GFile) other_folder = other ? fm_pane_drop_folder(other, NULL) : NULL;
        if (transfer_folder && other_folder) {
            selected = fm_pane_selection(pane);
            fm_actions_transfer(app->actions, selected, other_folder,
                                id == CMD_MOVE_OTHER ? FM_TRANSFER_MOVE : FM_TRANSFER_COPY);
        }
        break;
    }
    case CMD_INSPECTOR: fm_inspector_toggle(app->inspector); break;
    case CMD_REFRESH:
        /* Reload from the refreshed selection, even if all metadata matches. */
        fm_inspector_cancel(app->inspector);
        fm_pane_refresh(pane);
        return;
    case CMD_NEXT_TAB: cycle_tab(app, 1); break;
    case CMD_PREVIOUS_TAB: cycle_tab(app, -1); break;
    case CMD_PALETTE: open_palette(app); break;
    case CMD_ABOUT:
        gtk_show_about_dialog(app->window,
                              "program-name", "Filemote",
                              "version", APP_VERSION,
                              "logo-icon-name", APP_ID,
                              "comments", "A keyboard-friendly file explorer for Linux.",
                              NULL);
        break;
    case CMD_QUIT:
        gtk_window_close(app->window);
        return;
    case CMD_SEPARATOR:
        g_assert_not_reached();
    }
    update_chrome(app);
}

static void command_activated(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    (void) parameter;
    command_run(data, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(action), "filemote-command")));
}

static void register_commands(App *app)
{
    for (guint i = 0; i < G_N_ELEMENTS(commands); i++) {
        const Command *command = &commands[i];
        gboolean stateful = command->id == CMD_HIDDEN || command->id == CMD_SPLIT ||
                            command->id == CMD_INSPECTOR || command->id == CMD_LIST ||
                            command->id == CMD_GRID;
        GSimpleAction *action = stateful ?
            g_simple_action_new_stateful(command->name, NULL, g_variant_new_boolean(FALSE)) :
            g_simple_action_new(command->name, NULL);
        g_object_set_data(G_OBJECT(action), "filemote-command", GINT_TO_POINTER(command->id));
        g_signal_connect(action, "activate", G_CALLBACK(command_activated), app);
        g_action_map_add_action(G_ACTION_MAP(app->window), G_ACTION(action));
        g_object_unref(action);

        /* File deletion shortcuts are handled by the file view and leave editable controls alone. */
        if (command->accelerator && command->id != CMD_TRASH && command->id != CMD_DELETE) {
            g_autofree char *name = g_strconcat("win.", command->name, NULL);
            const char *accelerators[] = {
                command->accelerator,
                command->id == CMD_GRID_ZOOM_IN ? "<Primary>equal" : NULL,
                NULL
            };
            gtk_application_set_accels_for_action(app->application, name, accelerators);
        }
    }
}

static void add_menu(GMenu *bar, const char *title, const CommandId *ids, gsize count)
{
    g_autoptr(GMenu) menu = g_menu_new();
    GMenu *section = menu_section(menu);
    for (gsize i = 0; i < count; i++) {
        if (ids[i] == CMD_SEPARATOR)
            section = menu_section(menu);
        else
            menu_add(section, ids[i]);
    }
    g_menu_append_submenu(bar, title, G_MENU_MODEL(menu));
}

static GtkWidget *make_titlebar(App *app)
{
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    gtk_widget_add_css_class(row, "filemote-titlebar");
    GtkWidget *start = gtk_window_controls_new(GTK_PACK_START);
    g_object_bind_property(start, "empty", start, "visible",
                           G_BINDING_SYNC_CREATE | G_BINDING_INVERT_BOOLEAN);
    gtk_box_append(GTK_BOX(row), start);

    g_autoptr(GMenu) bar = g_menu_new();
    const CommandId file[] = { CMD_NEW_TAB, CMD_CLOSE_TAB, CMD_SEPARATOR, CMD_OPEN, CMD_NEW_FOLDER, CMD_NEW_FILE,
                               CMD_RENAME, CMD_TRASH, CMD_DELETE, CMD_SEPARATOR, CMD_QUIT };
    const CommandId edit[] = { CMD_CUT, CMD_COPY, CMD_PASTE, CMD_SELECT_ALL, CMD_SEPARATOR, CMD_FILTER, CMD_PALETTE };
    const CommandId view[] = { CMD_LIST, CMD_GRID, CMD_SORT, CMD_COLUMNS, CMD_HIDDEN,
                               CMD_SEPARATOR, CMD_GRID_ZOOM_IN, CMD_GRID_ZOOM_OUT, CMD_GRID_ZOOM_RESET,
                               CMD_SEPARATOR, CMD_SPLIT, CMD_INSPECTOR,
                               CMD_SEPARATOR, CMD_NEXT_TAB, CMD_PREVIOUS_TAB, CMD_REFRESH };
    const CommandId go[] = { CMD_LOCATION, CMD_BACK, CMD_FORWARD, CMD_UP, CMD_HOME, CMD_BOOKMARK,
                             CMD_SEPARATOR, CMD_OTHER_PANE, CMD_COPY_OTHER, CMD_MOVE_OTHER };
    const CommandId help[] = { CMD_ABOUT };
    add_menu(bar, "_File", file, G_N_ELEMENTS(file));
    add_menu(bar, "_Edit", edit, G_N_ELEMENTS(edit));
    add_menu(bar, "_View", view, G_N_ELEMENTS(view));
    add_menu(bar, "_Go", go, G_N_ELEMENTS(go));
    add_menu(bar, "_Help", help, G_N_ELEMENTS(help));
    GtkWidget *menu = gtk_popover_menu_bar_new_from_model(G_MENU_MODEL(bar));
    gtk_widget_set_valign(menu, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row), menu);

    app->notebook = gtk_notebook_new();
    gtk_widget_add_css_class(app->notebook, "filemote-tabs");
    gtk_notebook_set_show_border(GTK_NOTEBOOK(app->notebook), FALSE);
    g_signal_connect(app->notebook, "switch-page", G_CALLBACK(tab_switched), app);

    GtkWidget *new_tab = fm_flat_icon("list-add-symbolic", "New Tab (Ctrl+T)", "win.new-tab");
    GtkWidget *tab_strip = fm_tab_strip_new(app->notebook, new_tab);
    gtk_widget_set_margin_start(tab_strip, 5);
    gtk_widget_set_valign(tab_strip, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row), tab_strip);

    /* Keep window dragging in the blank space beside the tabs. */
    GtkWidget *handle = gtk_window_handle_new();
    gtk_widget_set_size_request(handle, 16, -1);
    gtk_widget_set_hexpand(handle, TRUE);
    gtk_box_append(GTK_BOX(row), handle);

    GtkWidget *tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_set_valign(tools, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(tools, "title-tools");
    gtk_box_append(GTK_BOX(tools), fm_flat_icon("utilities-terminal-symbolic", "Command Palette (Ctrl+K)", "win.palette"));
    gtk_box_append(GTK_BOX(tools), fm_toggle_icon("view-dual-symbolic", "Split View (F3)", "win.split"));
    gtk_box_append(GTK_BOX(tools), fm_toggle_icon("document-properties-symbolic", "Inspector (Ctrl+I)", "win.inspector"));
    gtk_box_append(GTK_BOX(row), tools);

    GtkWidget *end = gtk_window_controls_new(GTK_PACK_END);
    g_object_bind_property(end, "empty", end, "visible",
                           G_BINDING_SYNC_CREATE | G_BINDING_INVERT_BOOLEAN);
    gtk_box_append(GTK_BOX(row), end);
    return row;
}

static GtkWidget *make_status(App *app)
{
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(bar, "filemote-status");
    app->status = fm_text_label("0 items");
    gtk_label_set_ellipsize(GTK_LABEL(app->status), PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(bar), app->status);
    gtk_box_append(GTK_BOX(bar), gtk_separator_new(GTK_ORIENTATION_VERTICAL));
    app->notice = fm_text_label(NULL);
    gtk_label_set_ellipsize(GTK_LABEL(app->notice), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(app->notice, TRUE);
    gtk_box_append(GTK_BOX(bar), app->notice);
    gtk_box_append(GTK_BOX(bar), fm_actions_make_transfer_status(app->actions));

    app->grid_zoom_controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_visible(app->grid_zoom_controls, FALSE);
    GtkBox *zoom = GTK_BOX(app->grid_zoom_controls);
    gtk_box_append(zoom, fm_flat_icon("zoom-out-symbolic", "Zoom out (Ctrl+-)", "win.grid-zoom-out"));
    app->grid_zoom_reset = gtk_button_new_with_label("100%");
    gtk_widget_add_css_class(app->grid_zoom_reset, "flat");
    gtk_widget_set_focus_on_click(app->grid_zoom_reset, FALSE);
    gtk_widget_set_tooltip_text(app->grid_zoom_reset, "Reset grid zoom (Ctrl+0)");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(app->grid_zoom_reset), "win.grid-zoom-reset");
    gtk_box_append(zoom, app->grid_zoom_reset);
    gtk_box_append(zoom, fm_flat_icon("zoom-in-symbolic", "Zoom in (Ctrl++)", "win.grid-zoom-in"));
    gtk_box_append(zoom, gtk_separator_new(GTK_ORIENTATION_VERTICAL));
    gtk_box_append(GTK_BOX(bar), app->grid_zoom_controls);

    GtkWidget *hidden = gtk_toggle_button_new_with_label("Hidden");
    gtk_widget_add_css_class(hidden, "flat");
    gtk_widget_set_focus_on_click(hidden, FALSE);
    gtk_widget_set_tooltip_text(hidden, "Show hidden files (Ctrl+.)");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(hidden), "win.hidden");
    gtk_box_append(GTK_BOX(bar), hidden);
    gtk_box_append(GTK_BOX(bar), gtk_separator_new(GTK_ORIENTATION_VERTICAL));
    gtk_box_append(GTK_BOX(bar), fm_toggle_icon("view-list-symbolic", "List View (Ctrl+1)", "win.list"));
    gtk_box_append(GTK_BOX(bar), fm_toggle_icon("view-grid-symbolic", "Grid View (Ctrl+2)", "win.grid"));
    return bar;
}

static void window_pressed(GtkGestureClick *gesture, int count, double x, double y, gpointer data)
{
    (void) gesture;
    (void) count;
    App *app = data;
    FmPane *pane = active_pane(app);
    if (pane)
        fm_pane_dismiss_location_outside(pane, gtk_widget_pick(GTK_WIDGET(app->window), x, y, GTK_PICK_DEFAULT));
}

static gboolean focus_section(App *app, FmPane *pane, GtkWidget *focus, gboolean backward)
{
    GtkWidget *places = gtk_paned_get_start_child(app->sidebar_split);
    GtkWidget *tabs = gtk_widget_get_parent(app->notebook);

    if (focus == places || gtk_widget_is_ancestor(focus, places)) {
        if (backward)
            fm_pane_focus(pane);
        else
            gtk_widget_grab_focus(app->notebook);
    } else if (focus == tabs || gtk_widget_is_ancestor(focus, tabs)) {
        if (backward)
            fm_places_focus(app->places);
        else
            fm_pane_focus(pane);
    } else if (focus == app->workspaces || gtk_widget_is_ancestor(focus, app->workspaces)) {
        if (backward)
            gtk_widget_grab_focus(app->notebook);
        else
            fm_places_focus(app->places);
    } else {
        return FALSE;
    }
    return TRUE;
}

static gboolean window_keys(GtkEventControllerKey *controller, guint key, guint code,
                            GdkModifierType modifiers, gpointer data)
{
    (void) code;
    App *app = data;
    FmPane *pane = active_pane(app);
    GtkWidget *focus = gtk_window_get_focus(app->window);
    if (!pane || !focus || GTK_IS_EDITABLE(focus) || gtk_widget_get_ancestor(focus, GTK_TYPE_POPOVER))
        return FALSE;

    GdkModifierType mask = modifiers & gtk_accelerator_get_default_mod_mask();
    if (!(mask & ~GDK_SHIFT_MASK) && (key == GDK_KEY_Tab || key == GDK_KEY_KP_Tab || key == GDK_KEY_ISO_Left_Tab))
        return focus_section(app, pane, focus, (mask & GDK_SHIFT_MASK) || key == GDK_KEY_ISO_Left_Tab);

    if (focus == app->notebook && !mask && (key == GDK_KEY_Down || key == GDK_KEY_KP_Down)) {
        fm_pane_focus_files(pane);
        return TRUE;
    }

    GtkWidget *browser = fm_pane_widget(pane);
    if (focus != browser && !gtk_widget_is_ancestor(focus, browser))
        return FALSE;

    if ((key == GDK_KEY_Delete || key == GDK_KEY_KP_Delete) && (!mask || mask == GDK_SHIFT_MASK)) {
        command_run(app, mask ? CMD_DELETE : CMD_TRASH);
        return TRUE;
    }
    GdkEvent *event = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(controller));
    if ((!event || !gdk_key_event_is_modifier(event)) && fm_pane_type_select(pane, focus, key, mask))
        return TRUE;
    if (key == GDK_KEY_space && !mask && !GTK_IS_BUTTON(focus)) {
        command_run(app, CMD_INSPECTOR);
        return TRUE;
    }
    if ((key == GDK_KEY_Menu && !mask) || (key == GDK_KEY_F10 && mask == GDK_SHIFT_MASK)) {
        fm_pane_show_menu(pane);
        return TRUE;
    }
    if (key == GDK_KEY_BackSpace && !mask) {
        fm_pane_up(pane);
        return TRUE;
    }
    return FALSE;
}

static gboolean window_closing(GtkWindow *window, gpointer data)
{
    (void) window;
    App *app = data;
    if (fm_actions_busy(app->actions)) {
        report("Wait for the current file operation to finish.", app);
        return TRUE;
    }

    save_settings(app, TRUE);
    app->closing = TRUE;
    fm_places_close(app->places);
    fm_inspector_cancel(app->inspector);
    if (app->notice_timeout) {
        g_source_remove(app->notice_timeout);
        app->notice_timeout = 0;
    }
    return FALSE;
}

static gboolean restore_session(App *app)
{
    guint active;
    g_autoptr(GPtrArray) tabs = fm_session_load(app->settings.config, &active);
    for (guint i = 0; i < tabs->len; i++) {
        FmSavedTab *saved = g_ptr_array_index(tabs, i);
        Workspace *workspace = make_workspace(app, saved->left, saved->right);
        if (workspace->right && saved->divider > 0)
            gtk_paned_set_position(GTK_PANED(workspace->content), saved->divider);
        if (saved->active_right)
            pane_focused(workspace->right, workspace);
    }
    if (!tabs->len)
        return FALSE;

    gtk_notebook_set_current_page(GTK_NOTEBOOK(app->notebook), active);
    fm_pane_focus(active_pane(app));
    return TRUE;
}

static void activate(GtkApplication *application, gpointer data)
{
    App *app = data;
    if (app->window) {
        gtk_window_present(app->window);
        return;
    }

    app->application = application;
    fm_settings_load(&app->settings);
    load_appearance(app);
    app->window = GTK_WINDOW(gtk_application_window_new(application));
    gtk_window_set_title(app->window, "Filemote");
    gtk_window_set_icon_name(app->window, APP_ID);
    gtk_window_set_default_size(app->window, app->settings.prefs.width, app->settings.prefs.height);
    if (app->settings.prefs.maximized)
        gtk_window_maximize(app->window);
    g_signal_connect(app->window, "close-request", G_CALLBACK(window_closing), app);

    register_commands(app);
    app->actions = fm_actions_new(app->window, report, refresh_panes, busy_changed, app);
    gtk_window_set_titlebar(app->window, make_titlebar(app));
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(app->window, root);
    app->sidebar_split = GTK_PANED(gtk_paned_new(GTK_ORIENTATION_HORIZONTAL));
    GtkWidget *body = GTK_WIDGET(app->sidebar_split);
    gtk_widget_add_css_class(body, "sidebar-split");
    gtk_widget_set_vexpand(body, TRUE);
    gtk_paned_set_resize_start_child(app->sidebar_split, FALSE);
    gtk_paned_set_shrink_start_child(app->sidebar_split, FALSE);
    gtk_paned_set_shrink_end_child(app->sidebar_split, FALSE);
    const FmPlacesCallbacks callbacks = {
        .active_pane = active_pane,
        .mount_removed = mount_removed,
        .capture_geometry = capture_geometry,
        .report = report,
        .data = app,
    };
    app->places = fm_places_new(app->window, app->actions, &app->settings, &callbacks);
    gtk_paned_set_start_child(app->sidebar_split, fm_places_widget(app->places));
    gtk_box_append(GTK_BOX(root), body);

    GtkPaned *inspector_split = GTK_PANED(gtk_paned_new(GTK_ORIENTATION_HORIZONTAL));
    GtkWidget *browser = GTK_WIDGET(inspector_split);
    gtk_widget_set_hexpand(browser, TRUE);
    gtk_paned_set_resize_end_child(inspector_split, FALSE);
    gtk_paned_set_shrink_start_child(inspector_split, FALSE);
    gtk_paned_set_shrink_end_child(inspector_split, FALSE);
    gtk_paned_set_end_child(app->sidebar_split, browser);
    gtk_paned_set_position(app->sidebar_split, app->settings.prefs.sidebar_width);
    app->workspaces = gtk_stack_new();
    gtk_stack_set_hhomogeneous(GTK_STACK(app->workspaces), FALSE);
    gtk_stack_set_vhomogeneous(GTK_STACK(app->workspaces), FALSE);
    gtk_paned_set_start_child(inspector_split, app->workspaces);
    app->inspector = fm_inspector_new(inspector_split, &app->settings.prefs, preview_resized, app);
    gtk_box_append(GTK_BOX(root), make_status(app));

    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(window_keys), app);
    gtk_widget_add_controller(GTK_WIDGET(app->window), keys);

    GtkGesture *click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
    g_signal_connect(click, "pressed", G_CALLBACK(window_pressed), app);
    gtk_widget_add_controller(GTK_WIDGET(app->window), GTK_EVENT_CONTROLLER(click));

    guint count = app->arguments ? g_strv_length(app->arguments) : 0;
    if (!count && !app->initial_split && restore_session(app)) {
        gtk_window_present(app->window);
        fm_actions_resume_moves(app->actions);
        return;
    }
    g_autoptr(GFile) initial = count ? g_file_new_for_commandline_arg(app->arguments[0]) :
                                     g_file_new_for_path(g_get_home_dir());
    g_autoptr(GFile) right = NULL;
    if (app->initial_split)
        right = count > 1 ? g_file_new_for_commandline_arg(app->arguments[1]) : g_object_ref(initial);
    make_workspace(app, initial, right);
    for (guint i = right ? 2 : 1; i < count; i++) {
        g_autoptr(GFile) location = g_file_new_for_commandline_arg(app->arguments[i]);
        make_workspace(app, location, NULL);
    }
    gtk_notebook_set_current_page(GTK_NOTEBOOK(app->notebook), 0);
    gtk_window_present(app->window);
    fm_actions_resume_moves(app->actions);
}

int main(int argc, char **argv)
{
    App app = { 0 };
    gboolean version = FALSE;
    GOptionEntry options[] = {
        { "version", 0, 0, G_OPTION_ARG_NONE, &version, "Print the Filemote version", NULL },
        { "split", 's', 0, G_OPTION_ARG_NONE, &app.initial_split, "Open the first two locations side by side", NULL },
        { G_OPTION_REMAINING, 0, 0, G_OPTION_ARG_FILENAME_ARRAY, &app.arguments, NULL, "FOLDER…" },
        { 0 }
    };
    g_autoptr(GOptionContext) context = g_option_context_new(NULL);
    g_option_context_set_summary(context, "Filemote — a GTK file explorer for Linux");
    g_option_context_add_main_entries(context, options, NULL);
    g_autoptr(GError) error = NULL;
    if (!g_option_context_parse(context, &argc, &argv, &error)) {
        g_printerr("%s\n", error->message);
        return 1;
    }
    if (version) {
        g_print("Filemote %s\n", APP_VERSION);
        g_strfreev(app.arguments);
        return 0;
    }

    g_autoptr(GtkApplication) application = gtk_application_new(APP_ID, G_APPLICATION_NON_UNIQUE);
    g_signal_connect(application, "activate", G_CALLBACK(activate), &app);
    int status = g_application_run(G_APPLICATION(application), argc, argv);

    g_clear_pointer(&app.places, fm_places_free);
    if (app.desktop_css)
        g_signal_handlers_disconnect_by_data(gtk_settings_get_default(), &app);
    g_clear_object(&app.interface_settings);
    g_clear_object(&app.desktop_css);
    fm_settings_clear(&app.settings);
    g_clear_pointer(&app.actions, fm_actions_free);
    g_strfreev(app.arguments);
    return status;
}
