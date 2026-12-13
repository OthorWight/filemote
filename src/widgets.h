#pragma once

#include <gtk/gtk.h>

GtkWidget *fm_flat_icon(const char *icon, const char *description, const char *action);
GtkWidget *fm_toggle_icon(const char *icon, const char *description, const char *action);
GtkWidget *fm_text_label(const char *text);
