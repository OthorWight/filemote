#pragma once

#include "pane.h"
#include "settings.h"

typedef struct _FmInspector FmInspector;

/* The inspector is owned by the panel installed at the end of split. */
FmInspector *fm_inspector_new(GtkPaned *split, FmPreferences *prefs, void (*resized)(gpointer), gpointer data);
void fm_inspector_update(FmInspector *inspector, FmPane *pane, guint selected);
void fm_inspector_cancel(FmInspector *inspector);
void fm_inspector_toggle(FmInspector *inspector);
void fm_inspector_remember_width(FmInspector *inspector);
