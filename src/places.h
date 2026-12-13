#pragma once

#include "actions.h"
#include "pane.h"
#include "settings.h"

typedef struct _FmPlaces FmPlaces;

typedef struct {
    FmPane *(*active_pane)(gpointer);
    void (*mount_removed)(GFile *, gpointer);
    void (*capture_geometry)(gpointer);
    void (*report)(const char *, gpointer);
    gpointer data;
} FmPlacesCallbacks;

FmPlaces *fm_places_new(GtkWindow *window, FmActions *actions, FmSettings *settings, const FmPlacesCallbacks *callbacks);
GtkWidget *fm_places_widget(FmPlaces *sidebar);
void fm_places_highlight(FmPlaces *sidebar);
void fm_places_focus(FmPlaces *sidebar);
void fm_places_toggle_bookmark(FmPlaces *sidebar, GFile *folder);
void fm_places_append_bookmark_action(FmPlaces *sidebar, GMenu *menu, GFile *folder);

/* Cancel requests at window close. Free after pending application holds drain. */
void fm_places_close(FmPlaces *sidebar);
void fm_places_free(FmPlaces *sidebar);
