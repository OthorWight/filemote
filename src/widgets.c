#include "widgets.h"

static GtkWidget *configure_button(GtkWidget *button, const char *description, const char *action)
{
    gtk_widget_add_css_class(button, "flat");
    gtk_widget_set_focus_on_click(button, FALSE);
    gtk_widget_set_tooltip_text(button, description);
    gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, description, -1);
    if (action)
        gtk_actionable_set_action_name(GTK_ACTIONABLE(button), action);
    return button;
}

GtkWidget *fm_flat_icon(const char *icon, const char *description, const char *action)
{
    return configure_button(gtk_button_new_from_icon_name(icon), description, action);
}

GtkWidget *fm_toggle_icon(const char *icon, const char *description, const char *action)
{
    GtkWidget *button = gtk_toggle_button_new();
    gtk_button_set_icon_name(GTK_BUTTON(button), icon);
    return configure_button(button, description, action);
}

GtkWidget *fm_text_label(const char *text)
{
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    return label;
}
