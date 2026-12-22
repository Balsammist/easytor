#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <tlhelp32.h>
#include "windows-platform.h"

struct WindowsNetwork {
    HANDLE route, address_interface;
    gint changed;
};

static VOID CALLBACK route_changed(PVOID data, PMIB_IPFORWARD_ROW2 row, MIB_NOTIFICATION_TYPE type)
{
    (void)row;
    (void)type;
    WindowsNetwork *watch = data;
    g_atomic_int_set(&watch->changed, 1);
}

static VOID CALLBACK interface_changed(PVOID data, PMIB_IPINTERFACE_ROW row, MIB_NOTIFICATION_TYPE type)
{
    (void)row;
    (void)type;
    WindowsNetwork *watch = data;
    g_atomic_int_set(&watch->changed, 1);
}

WindowsNetwork *windows_network_watch(void)
{
    WindowsNetwork *watch = g_new0(WindowsNetwork, 1);
    NotifyRouteChange2(AF_UNSPEC, route_changed, watch, FALSE, &watch->route);
    NotifyIpInterfaceChange(AF_UNSPEC, interface_changed, watch, FALSE, &watch->address_interface);
    return watch;
}

gboolean windows_network_changed(WindowsNetwork *watch)
{
    return g_atomic_int_compare_and_exchange(&watch->changed, 1, 0);
}

void windows_network_free(WindowsNetwork *watch)
{
    if (watch->route)
        CancelMibChangeNotify2(watch->route);
    if (watch->address_interface)
        CancelMibChangeNotify2(watch->address_interface);
    g_free(watch);
}

char *windows_executable(void)
{
    g_autofree wchar_t *path = g_new(wchar_t, 32768);
    DWORD count = GetModuleFileNameW(NULL, path, 32768);
    return count && count < 32768 ? g_utf16_to_utf8(path, count, NULL, NULL, NULL) : NULL;
}

char *windows_system_program(const char *name)
{
    wchar_t path[MAX_PATH];
    UINT count = GetSystemDirectoryW(path, G_N_ELEMENTS(path));
    g_autofree char *directory = count && count < G_N_ELEMENTS(path) ?
        g_utf16_to_utf8(path, count, NULL, NULL, NULL) : NULL;
    return directory ? g_build_filename(directory, name, NULL) : g_strdup(name);
}

gpointer windows_state_lock(const char *directory)
{
    g_autofree char *name = g_build_filename(directory, "instance.lock", NULL);
    g_autofree gunichar2 *wide_dir = g_utf8_to_utf16(directory, -1, NULL, NULL, NULL);
    g_autofree gunichar2 *wide_name = g_utf8_to_utf16(name, -1, NULL, NULL, NULL);
    if (!wide_dir || !wide_name)
        return NULL;
    DWORD attributes = GetFileAttributesW(wide_dir);
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return NULL;
    HANDLE lock = CreateFileW(wide_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (lock == INVALID_HANDLE_VALUE)
        return NULL;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(lock, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
        CloseHandle(lock);
        return NULL;
    }
    return lock;
}

void windows_state_unlock(gpointer lock)
{
    CloseHandle(lock);
}

static gboolean owned_child(DWORD process, DWORD supervisor)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return FALSE;
    PROCESSENTRY32W entry = { .dwSize = sizeof entry };
    gboolean found = FALSE;
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (entry.th32ProcessID == process) {
            found = entry.th32ParentProcessID == supervisor;
            break;
        }
    }
    CloseHandle(snapshot);
    return found;
}

gboolean windows_control_owner(GSocketConnection *connection, gint64 supervisor)
{
    g_autoptr(GSocketAddress) local = g_socket_connection_get_local_address(connection, NULL);
    g_autoptr(GSocketAddress) remote = g_socket_connection_get_remote_address(connection, NULL);
    if (!G_IS_INET_SOCKET_ADDRESS(local) || !G_IS_INET_SOCKET_ADDRESS(remote))
        return FALSE;
    guint16 client = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(local));
    guint16 server = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(remote));
    DWORD size = 0;
    g_autofree MIB_TCPTABLE_OWNER_PID *table = NULL;
    DWORD code = GetExtendedTcpTable(NULL, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    for (guint i = 0; i < 3 && code == ERROR_INSUFFICIENT_BUFFER; i++) {
        table = g_realloc(table, size);
        code = GetExtendedTcpTable(table, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    }
    if (code != NO_ERROR || !table)
        return FALSE;
    const DWORD loopback = htonl(INADDR_LOOPBACK);
    for (DWORD i = 0; i < table->dwNumEntries; i++) {
        const MIB_TCPROW_OWNER_PID *row = &table->table[i];
        if (row->dwState == MIB_TCP_STATE_ESTAB && row->dwLocalAddr == loopback &&
            row->dwRemoteAddr == loopback && ntohs((u_short)row->dwLocalPort) == server &&
            ntohs((u_short)row->dwRemotePort) == client)
            return owned_child(row->dwOwningPid, (DWORD)supervisor);
    }
    return FALSE;
}

void windows_show_start_error(void)
{
    MessageBoxW(NULL, L"The EasyTor state directory is already in use or inaccessible.",
                L"EasyTor", MB_OK | MB_ICONWARNING);
}
