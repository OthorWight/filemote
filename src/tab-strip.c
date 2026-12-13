/*
 * Adapted from Quillmote.
 * Copyright (c) 2026 Quillmote contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "tab-strip.h"

typedef struct {
    GtkWidget parent_instance;
    GtkWidget *notebook;
    GtkWidget *new_tab;
} FmTabStrip;

typedef GtkWidgetClass FmTabStripClass;

G_DEFINE_TYPE(FmTabStrip, fm_tab_strip, GTK_TYPE_WIDGET)

enum { BUTTON_SPACING = 3 };

/* A scrollable notebook can request only one tab's width. Measure each tab
 * to keep the add button beside the tabs while there's room to show them all. */
static int tabs_width(FmTabStrip *strip)
{
    GtkNotebook *notebook = GTK_NOTEBOOK(strip->notebook);
    int count = gtk_notebook_get_n_pages(notebook);
    int width = 0;
    for (int i = 0; i < count; i++) {
        GtkWidget *page = gtk_notebook_get_nth_page(notebook, i);
        GtkWidget *label = gtk_notebook_get_tab_label(notebook, page);
        GtkWidget *tab = gtk_widget_get_parent(label);
        int natural;
        gtk_widget_measure(tab, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &natural, NULL, NULL);
        width += natural;
    }
    return width;
}

static void fm_tab_strip_measure(GtkWidget *widget, GtkOrientation orientation, int for_size,
                                 int *minimum, int *natural, int *min_baseline, int *nat_baseline)
{
    (void) for_size;
    FmTabStrip *strip = (FmTabStrip *) widget;
    int notebook_min, notebook_nat, button_min, button_nat;
    gtk_widget_measure(strip->notebook, orientation, -1, &notebook_min, &notebook_nat, NULL, NULL);
    gtk_widget_measure(strip->new_tab, orientation, -1, &button_min, &button_nat, NULL, NULL);

    if (orientation == GTK_ORIENTATION_HORIZONTAL) {
        *minimum = notebook_min + BUTTON_SPACING + button_min;
        *natural = MAX(notebook_nat, tabs_width(strip)) + BUTTON_SPACING + button_nat;
    } else {
        *minimum = MAX(notebook_min, button_min);
        *natural = MAX(notebook_nat, button_nat);
    }
    *min_baseline = *nat_baseline = -1;
}

static void fm_tab_strip_allocate(GtkWidget *widget, int width, int height, int baseline)
{
    (void) baseline;
    FmTabStrip *strip = (FmTabStrip *) widget;
    int button_width, button_height, notebook_min;
    gtk_widget_measure(strip->new_tab, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &button_width, NULL, NULL);
    gtk_widget_measure(strip->new_tab, GTK_ORIENTATION_VERTICAL, button_width, NULL, &button_height, NULL, NULL);
    gtk_widget_measure(strip->notebook, GTK_ORIENTATION_HORIZONTAL, -1, &notebook_min, NULL, NULL, NULL);

    int available = MAX(0, width - button_width - BUTTON_SPACING);
    int notebook_width = MIN(MAX(notebook_min, tabs_width(strip)), available);
    gboolean rtl = gtk_widget_get_direction(widget) == GTK_TEXT_DIR_RTL;
    graphene_point_t notebook_at = GRAPHENE_POINT_INIT(rtl ? width - notebook_width : 0, 0);
    gtk_widget_allocate(strip->notebook, notebook_width, height, -1,
                        gsk_transform_translate(NULL, &notebook_at));

    button_height = MIN(height, button_height);
    int button_at = notebook_width + BUTTON_SPACING;
    graphene_point_t button_position = GRAPHENE_POINT_INIT(
        rtl ? width - button_at - button_width : button_at, (height - button_height) / 2);
    gtk_widget_allocate(strip->new_tab, button_width, button_height, -1,
                        gsk_transform_translate(NULL, &button_position));
}

static void fm_tab_strip_snapshot(GtkWidget *widget, GtkSnapshot *snapshot)
{
    FmTabStrip *strip = (FmTabStrip *) widget;
    gtk_widget_snapshot_child(widget, strip->notebook, snapshot);
    gtk_widget_snapshot_child(widget, strip->new_tab, snapshot);
}

static void fm_tab_strip_dispose(GObject *object)
{
    FmTabStrip *strip = (FmTabStrip *) object;
    g_clear_pointer(&strip->notebook, gtk_widget_unparent);
    g_clear_pointer(&strip->new_tab, gtk_widget_unparent);
    G_OBJECT_CLASS(fm_tab_strip_parent_class)->dispose(object);
}

static void fm_tab_strip_class_init(FmTabStripClass *class)
{
    GtkWidgetClass *widget = GTK_WIDGET_CLASS(class);
    widget->measure = fm_tab_strip_measure;
    widget->size_allocate = fm_tab_strip_allocate;
    widget->snapshot = fm_tab_strip_snapshot;
    gtk_widget_class_set_accessible_role(widget, GTK_ACCESSIBLE_ROLE_GROUP);
    G_OBJECT_CLASS(class)->dispose = fm_tab_strip_dispose;
}

static void fm_tab_strip_init(FmTabStrip *strip)
{
    gtk_widget_set_hexpand(GTK_WIDGET(strip), FALSE);
}

static void pages_changed(GtkNotebook *notebook, GtkWidget *page, guint position, gpointer data)
{
    (void) page;
    (void) position;
    gtk_notebook_set_scrollable(notebook, gtk_notebook_get_n_pages(notebook) > 1);
    gtk_widget_queue_resize(data);
}

GtkWidget *fm_tab_strip_new(GtkWidget *notebook, GtkWidget *new_tab)
{
    FmTabStrip *strip = g_object_new(fm_tab_strip_get_type(), NULL);
    strip->notebook = notebook;
    strip->new_tab = new_tab;
    gtk_widget_set_parent(notebook, GTK_WIDGET(strip));
    gtk_widget_set_parent(new_tab, GTK_WIDGET(strip));
    g_signal_connect_object(notebook, "page-added", G_CALLBACK(pages_changed), strip, 0);
    g_signal_connect_object(notebook, "page-removed", G_CALLBACK(pages_changed), strip, 0);
    return GTK_WIDGET(strip);
}
