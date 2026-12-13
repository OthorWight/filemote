#pragma once

#include <gtk/gtk.h>
#include "transfer.h"

typedef GFile *(*FmDropFolder)(double x, double y, const char **filesystem, GtkWidget **highlight, gpointer data);
typedef gboolean (*FmReceiveFiles)(GPtrArray *files, GFile *folder, FmTransferMode mode, gpointer data);

GdkContentProvider *fm_file_drag_content(GPtrArray *files, const char *filesystem);
gboolean fm_is_file_drop(GdkDrop *drop);
void fm_drop_files_on(GtkWidget *widget, FmDropFolder resolve, FmReceiveFiles receive, gpointer data);
