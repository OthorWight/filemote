#pragma once

#include "files.h"

typedef struct _FmActions FmActions;

FmActions *fm_actions_new(GtkWindow *window, void (*report)(const char *, gpointer),
                          void (*refresh)(const FmOperation *, gpointer), void (*busy_changed)(gpointer), gpointer data);
void fm_actions_free(FmActions *actions);
gboolean fm_actions_busy(FmActions *actions);
gboolean fm_actions_device_busy(FmActions *actions);
gboolean fm_actions_begin_device_change(FmActions *actions);
void fm_actions_end_device_change(FmActions *actions);
GtkWidget *fm_actions_make_transfer_status(FmActions *actions);
void fm_actions_resume_moves(FmActions *actions);
void fm_actions_open(FmActions *actions, GFile *file);
void fm_actions_name(FmActions *actions, FmOperationKind kind, GFile *folder, GFile *file);
void fm_actions_delete(FmActions *actions, GPtrArray *files, gboolean permanent);
void fm_actions_clip(FmActions *actions, GPtrArray *files, gboolean move);
void fm_actions_paste(FmActions *actions, GFile *folder);
void fm_actions_transfer(FmActions *actions, GPtrArray *files, GFile *folder, FmTransferMode mode);
void fm_actions_compress(FmActions *actions, GPtrArray *files, GFile *folder);
void fm_actions_extract(FmActions *actions, GPtrArray *files, GFile *initial, gboolean choose_destination);
void fm_actions_format(FmActions *actions, const char *device, gboolean whole_drive);
