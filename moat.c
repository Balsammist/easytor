#include "bridges.h"
#include <gio/gio.h>
#include <gio/gunixinputstream.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <unistd.h>

static void stop_with_parent(gpointer data)
{
    pid_t parent = GPOINTER_TO_INT(data);
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
        _exit(1);
}

static GSubprocessLauncher *launcher(GSubprocessFlags flags)
{
    GSubprocessLauncher *launch = g_subprocess_launcher_new(flags);
    const char *proxy_variables[] = { "http_proxy", "HTTP_PROXY", "https_proxy", "HTTPS_PROXY",
        "all_proxy", "ALL_PROXY", "TOR_PT_PROXY", NULL };
    for (guint i = 0; proxy_variables[i]; i++)
        g_subprocess_launcher_unsetenv(launch, proxy_variables[i]);
    g_subprocess_launcher_set_child_setup(launch, stop_with_parent, GINT_TO_POINTER(getpid()), NULL);
    return launch;
}

static char *request(const char *body, const char *proxy)
{
    g_autoptr(GSubprocessLauncher) launch = launcher(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
        G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    g_autoptr(GSubprocess) curl = g_subprocess_launcher_spawn(launch, NULL, "curl", "-q",
        "--fail", "--silent", "--max-time", proxy ? "18" : "6",
        "--max-filesize", "32768", "--proto", "=https", "--noproxy", proxy ? "" : "*",
        "--proxy", proxy ? proxy : "", "--header", "Content-Type: application/json",
        "--data-binary", body, "https://bridges.torproject.org/moat/circumvention/settings", NULL);
    g_autofree char *output = NULL;
    if (!curl || !g_subprocess_communicate_utf8(curl, NULL, NULL, &output, NULL, NULL) ||
        !g_subprocess_get_successful(curl))
        return NULL;
    g_autofree char *bridges = bridges_from_moat(output);
    return bridges ? g_steal_pointer(&output) : NULL;
}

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
    if (argc != 4)
        return 2;
    g_autofree char *output = request(argv[1], NULL);
    if (!output)
        output = request_via_meek(argv[1], argv[2], argv[3]);
    return output && fputs(output, stdout) != EOF ? 0 : 1;
}
