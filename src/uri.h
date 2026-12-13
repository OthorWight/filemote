#pragma once

#include <gio/gio.h>

/* For display and persistence only. Invalid URIs have no safe representation. */
char *fm_uri_without_credentials(const char *uri);
char *fm_file_uri(GFile *file);
char *fm_display_path(GFile *file);
