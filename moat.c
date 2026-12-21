#include "bridges.h"
#include <gio/gio.h>
#ifdef G_OS_WIN32
#include <glib/gwin32.h>
#include "windows-platform.h"
#else
#include <gio/gunixinputstream.h>
#endif
#include <glib/gstdio.h>
#include <signal.h>
#include <stdio.h>
#ifndef G_OS_WIN32
#include <sys/prctl.h>
#include <unistd.h>
#endif

#ifndef G_OS_WIN32
static void stop_with_parent(gpointer data)
{
    pid_t parent = GPOINTER_TO_INT(data);
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
        _exit(1);
}

#endif

static GSubprocessLauncher *launcher(GSubprocessFlags flags)
{
    GSubprocessLauncher *launch = g_subprocess_launcher_new(flags);
    const char *proxy_variables[] = { "http_proxy", "HTTP_PROXY", "https_proxy", "HTTPS_PROXY",
        "all_proxy", "ALL_PROXY", "TOR_PT_PROXY", NULL };
    for (guint i = 0; proxy_variables[i]; i++)
        g_subprocess_launcher_unsetenv(launch, proxy_variables[i]);
#ifndef G_OS_WIN32
    g_subprocess_launcher_set_child_setup(launch, stop_with_parent, GINT_TO_POINTER(getpid()), NULL);
#endif
    return launch;
}

static char *request(const char *body, const char *proxy)
{
    g_autoptr(GSubprocessLauncher) launch = launcher(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
        G_SUBPROCESS_FLAGS_STDERR_SILENCE);
#ifdef G_OS_WIN32
    g_autofree char *curl_path = windows_system_program("curl.exe");
#else
    const char *curl_path = "curl";
#endif
    const char *args[] = { curl_path, "-q", "--fail", "--silent", "--max-time", proxy ? "18" : "6",
        "--max-filesize", "32768", "--proto", "=https",
        proxy ? "--proxy" : "--noproxy", proxy ? proxy : "*",
        "--header", "Content-Type: application/json", "--data-binary", body,
        "https://bridges.torproject.org/moat/circumvention/settings", NULL };
    g_autoptr(GSubprocess) curl = g_subprocess_launcher_spawnv(launch, args, NULL);
    g_autofree char *output = NULL;
    if (!curl || !g_subprocess_communicate_utf8(curl, NULL, NULL, &output, NULL, NULL) ||
        !g_subprocess_get_successful(curl))
        return NULL;
    g_autofree char *bridges = bridges_from_moat(output);
    return bridges ? g_steal_pointer(&output) : NULL;
}

#ifndef G_OS_WIN32
static char *meek_endpoint(GSubprocess *transport)
{
    GInputStream *stream = g_subprocess_get_stdout_pipe(transport);
    GPollFD poll = { .fd = g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(stream)), .events = G_IO_IN };
    g_autoptr(GString) reply = g_string_new(NULL);
    g_autoptr(GRegex) method = g_regex_new(
        "^CMETHOD meek_lite socks5 (127\\.0\\.0\\.1:[0-9]{1,5})\\r?\\n",
        G_REGEX_MULTILINE, 0, NULL);
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (reply->len < 4096) {
        gint64 remaining = deadline - g_get_monotonic_time();
        if (remaining <= 0 || g_poll(&poll, 1, (remaining + 999) / 1000) <= 0)
            break;
        char chunk[1024];
        gssize count = g_input_stream_read(stream, chunk, sizeof chunk, NULL, NULL);
        if (count <= 0)
            break;
        g_string_append_len(reply, chunk, count);
        g_autoptr(GMatchInfo) match = NULL;
        if (g_regex_match(method, reply->str, 0, &match))
            return g_match_info_fetch(match, 1);
    }
    return NULL;
}

#else
typedef struct {
    GMainLoop *loop;
    GSubprocess *transport;
    guint size;
    char *endpoint;
} EndpointRead;

static gboolean meek_timeout(gpointer data)
{
    EndpointRead *read = data;
    g_subprocess_force_exit(read->transport);
    return G_SOURCE_REMOVE;
}

static void meek_line(GObject *source, GAsyncResult *result, gpointer data)
{
    EndpointRead *read = data;
    gsize length = 0;
    GDataInputStream *input = G_DATA_INPUT_STREAM(source);
    g_autofree char *line = g_data_input_stream_read_line_finish(input, result, &length, NULL);
    static const char prefix[] = "CMETHOD meek_lite socks5 127.0.0.1:";
    guint64 port;
    if (line && length < 4096 && g_str_has_prefix(line, prefix) &&
        g_ascii_string_to_unsigned(line + sizeof prefix - 1, 10, 1, 65535, &port, NULL)) {
        read->endpoint = g_strdup_printf("127.0.0.1:%" G_GUINT64_FORMAT, port);
    } else if (line && length < 4096 && (read->size += length + 1) < 4096) {
        g_data_input_stream_read_line_async(input, G_PRIORITY_DEFAULT, NULL, meek_line, read);
        return;
    }
    g_main_loop_quit(read->loop);
}

static char *meek_endpoint(GSubprocess *transport)
{
    g_autoptr(GDataInputStream) input = g_data_input_stream_new(g_subprocess_get_stdout_pipe(transport));
    g_data_input_stream_set_newline_type(input, G_DATA_STREAM_NEWLINE_TYPE_ANY);
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    EndpointRead state = { .loop = loop, .transport = transport };
    g_autoptr(GSource) timeout = g_timeout_source_new_seconds(5);
    g_source_set_callback(timeout, meek_timeout, &state, NULL);
    g_source_attach(timeout, NULL);
    g_data_input_stream_read_line_async(input, G_PRIORITY_DEFAULT, NULL, meek_line, &state);
    g_main_loop_run(loop);
    g_source_destroy(timeout);
    return state.endpoint;
}
#endif

static char *request_via_meek(const char *body, const char *lyrebird, const char *state)
{
    g_autofree char *pt_state = g_build_filename(state, "moat-transport", NULL);
    if (g_mkdir_with_parents(pt_state, 0700) != 0)
        return NULL;
    g_autoptr(GSubprocessLauncher) launch = launcher(G_SUBPROCESS_FLAGS_STDIN_PIPE |
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    g_subprocess_launcher_setenv(launch, "TOR_PT_MANAGED_TRANSPORT_VER", "1", TRUE);
    g_subprocess_launcher_setenv(launch, "TOR_PT_CLIENT_TRANSPORTS", "meek_lite", TRUE);
    g_subprocess_launcher_setenv(launch, "TOR_PT_STATE_LOCATION", pt_state, TRUE);
    g_subprocess_launcher_setenv(launch, "TOR_PT_EXIT_ON_STDIN_CLOSE", "1", TRUE);
    g_autoptr(GSubprocess) transport = g_subprocess_launcher_spawn(launch, NULL, lyrebird, NULL);
    if (!transport)
        return NULL;
    g_autofree char *endpoint = meek_endpoint(transport);
    g_autofree char *output = NULL;
    if (endpoint) {
        /* Tor Browser's BridgeDB target, using managed transport SOCKS credentials. */
        const char targets[] = "targets=https://1723079976.rsc.cdn77.org|cdn.zk.mk+www.cdn77.com";
        gsize split = (sizeof targets - 1) / 2;
        g_autofree char *first = g_strndup(targets, split);
        g_autofree char *user = g_uri_escape_string(first, NULL, FALSE);
        g_autofree char *password = g_uri_escape_string(targets + split, NULL, FALSE);
        g_autofree char *proxy = g_strdup_printf("socks5h://%s:%s@%s", user, password, endpoint);
        output = request(body, proxy);
    }
    g_subprocess_force_exit(transport);
    g_subprocess_wait(transport, NULL, NULL);
    return g_steal_pointer(&output);
}

int main(int argc, char **argv)
{
#ifdef G_OS_WIN32
    g_auto(GStrv) utf8_argv = g_win32_get_command_line();
    argc = g_strv_length(utf8_argv);
    argv = utf8_argv;
#endif
    if (argc != 4)
        return 2;
    g_autofree char *output = request(argv[1], NULL);
    if (!output)
        output = request_via_meek(argv[1], argv[2], argv[3]);
    return output && fputs(output, stdout) != EOF ? 0 : 1;
}
