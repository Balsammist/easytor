#include "tor-control.h"
#include "windows-platform.h"
#ifndef G_OS_WIN32
#include <gio/gunixsocketaddress.h>
#endif

static void record(GHashTable *statuses, const char *field, BridgeStatus status)
{
    if (!field || strlen(field) < 41 || field[0] != '$' ||
        (field[41] && !strchr("=~,", field[41])))
        return;
    for (guint i = 1; i <= 40; i++)
        if (!g_ascii_isxdigit(field[i]))
            return;
    g_autofree char *fingerprint = g_ascii_strup(field + 1, 40);
    if ((BridgeStatus)GPOINTER_TO_INT(g_hash_table_lookup(statuses, fingerprint)) < status)
        g_hash_table_replace(statuses, g_steal_pointer(&fingerprint), GINT_TO_POINTER(status));
}

GHashTable *bridge_status_parse(const char *guards, const char *circuits)
{
    GHashTable *result = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_auto(GStrv) guard_lines = g_strsplit(guards, "\n", -1);
    for (guint i = 0; guard_lines[i]; i++) {
        g_auto(GStrv) fields = g_strsplit(guard_lines[i], " ", 3);
        if (!fields[0] || !fields[1])
            continue;
        if (!g_strcmp0(fields[1], "up"))
            record(result, fields[0], BRIDGE_REACHABLE);
        else if (!g_strcmp0(fields[1], "down") || !g_strcmp0(fields[1], "unusable"))
            record(result, fields[0], BRIDGE_DOWN);
    }
    g_auto(GStrv) circuit_lines = g_strsplit(circuits, "\n", -1);
    for (guint i = 0; circuit_lines[i]; i++) {
        g_auto(GStrv) fields = g_strsplit(circuit_lines[i], " ", 4);
        if (fields[0] && fields[1] && fields[2] && fields[3] &&
            !g_strcmp0(fields[1], "BUILT") && strstr(fields[3], "PURPOSE=GENERAL"))
            record(result, fields[2], BRIDGE_CIRCUIT);
    }
    return result;
}

static char *command(GIOStream *stream, GDataInputStream *input, const char *request)
{
    GOutputStream *output = g_io_stream_get_output_stream(stream);
    if (!g_output_stream_write_all(output, request, strlen(request), NULL, NULL, NULL))
        return NULL;
    g_autoptr(GString) response = g_string_new(NULL);
    gboolean data = FALSE;
    for (guint i = 0; i < 2048; i++) {
        g_autofree char *line = g_data_input_stream_read_line(input, NULL, NULL, NULL);
        if (!line)
            return NULL;
        if (data) {
            if (!strcmp(line, ".")) {
                data = FALSE;
                continue;
            }
            g_string_append_printf(response, "%s\n", g_str_has_prefix(line, "..") ? line + 1 : line);
        } else if (g_str_has_prefix(line, "250+")) {
            data = TRUE;
        } else if (g_str_has_prefix(line, "250-")) {
            const char *value = strchr(line + 4, '=');
            if (value)
                g_string_append_printf(response, "%s\n", value + 1);
        } else if (g_str_has_prefix(line, "250 ")) {
            return g_string_free(g_steal_pointer(&response), FALSE);
        } else {
            return NULL;
        }
    }
    return NULL;
}

GHashTable *tor_control_query(const char *socket_path, const char *cookie_path,
                             gint64 pid, gboolean renew)
{
    g_autoptr(GSocketClient) client = g_socket_client_new();
    g_socket_client_set_timeout(client, 2);
#ifdef G_OS_WIN32
    g_autofree char *endpoint = NULL;
    if (!g_file_get_contents(socket_path, &endpoint, NULL, NULL) ||
        !g_str_has_prefix(endpoint, "PORT=127.0.0.1:"))
        return NULL;
    g_strchomp(endpoint);
    guint64 port;
    if (!g_ascii_string_to_unsigned(endpoint + strlen("PORT=127.0.0.1:"), 10, 1, 65535, &port, NULL))
        return NULL;
    g_autoptr(GInetAddress) loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    g_autoptr(GSocketAddress) address = g_inet_socket_address_new(loopback, port);
    g_socket_client_set_enable_proxy(client, FALSE);
#else
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(socket_path);
#endif
    g_autoptr(GSocketConnection) connection = g_socket_client_connect(client,
        G_SOCKET_CONNECTABLE(address), NULL, NULL);
    if (!connection)
        return NULL;
#ifdef G_OS_WIN32
    if (!windows_control_owner(connection, pid))
        return NULL;
#else
    g_autoptr(GCredentials) peer = g_socket_get_credentials(g_socket_connection_get_socket(connection), NULL);
    if (!peer || g_credentials_get_unix_pid(peer, NULL) != pid)
        return NULL;
#endif
    g_autofree char *cookie = NULL;
    gsize length = 0;
    if (!g_file_get_contents(cookie_path, &cookie, &length, NULL) || length != 32)
        return NULL;
    char auth[sizeof "AUTHENTICATE " + 64 + 2] = "AUTHENTICATE ";
    char *hex = auth + strlen(auth);
    for (guint i = 0; i < 32; i++)
        g_snprintf(hex + i * 2, 3, "%02x", (unsigned char)cookie[i]);
    memcpy(hex + 64, "\r\n", 3);
    GIOStream *stream = G_IO_STREAM(connection);
    g_autoptr(GDataInputStream) input = g_data_input_stream_new(g_io_stream_get_input_stream(stream));
    g_data_input_stream_set_newline_type(input, G_DATA_STREAM_NEWLINE_TYPE_CR_LF);
    g_autofree char *authorized = command(stream, input, auth);
    if (!authorized)
        return NULL;
    if (renew) {
        g_autofree char *sent = command(stream, input, "SIGNAL NEWNYM\r\n");
        if (!sent)
            return NULL;
    }
    g_autofree char *guards = command(stream, input, "GETINFO entry-guards\r\n");
    g_autofree char *circuits = command(stream, input, "GETINFO circuit-status\r\n");
    if (!guards || !circuits)
        return renew ? bridge_status_parse("", "") : NULL;
    return bridge_status_parse(guards, circuits);
}
