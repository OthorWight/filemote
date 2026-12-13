#pragma once

#include "session.h"

enum { MIN_SIDEBAR_WIDTH = 124, MIN_INSPECTOR_WIDTH = 248, MIN_PREVIEW_HEIGHT = 96, MAX_PREVIEW_HEIGHT = 1600 };

typedef struct {
    int width, height, sidebar_width, inspector_width, preview_height;
    gboolean maximized, hidden, inspector_visible;
    FmColumnLayout column_layout;
} FmPreferences;

typedef struct {
    GKeyFile *config;
    GPtrArray *bookmarks;
    GHashTable *changed_folder_views;
    FmPreferences prefs, saved;
} FmSettings;

void fm_settings_load(FmSettings *settings);
void fm_settings_clear(FmSettings *settings);
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(FmSettings, fm_settings_clear)

/* Only a closing window supplies tabs. */
gboolean fm_settings_save(FmSettings *settings, GPtrArray *tabs, guint active, GError **error);
gboolean fm_settings_set_bookmark(FmSettings *settings, GFile *folder, gboolean add, GError **error);
