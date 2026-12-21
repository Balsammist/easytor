#pragma once
#include <gio/gio.h>

#ifdef G_OS_WIN32
typedef struct WindowsNetwork WindowsNetwork;
WindowsNetwork *windows_network_watch(void);
gboolean windows_network_changed(WindowsNetwork *watch);
void windows_network_free(WindowsNetwork *watch);
char *windows_executable(void);
char *windows_system_program(const char *name);
gpointer windows_state_lock(const char *directory);
void windows_state_unlock(gpointer lock);
void windows_show_start_error(void);
gboolean windows_control_owner(GSocketConnection *connection, gint64 supervisor);
#endif
