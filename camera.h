#pragma once
#include <gtk/gtk.h>

typedef struct CameraScan CameraScan;
typedef void (*CameraDone)(gpointer data, const char *bridges, gboolean cancelled, int exit_code);

CameraScan *camera_scan_start(GtkWindow *parent, const char *helper, const char *device,
                              CameraDone done, gpointer data);
void camera_scan_cancel(CameraScan *scan);
