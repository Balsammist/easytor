#include "discord.h"
#include "language.h"
#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#define ENTRY G_KEY_FILE_DESKTOP_GROUP
#define BUS_PATH "/io/github/balsammist/EasyTor/Connection"
#define BUS_INTERFACE "io.github.balsammist.EasyTor.Connection"

static const struct {
    const char *id, *name, *program, *config;
} known[] = {
    { "vesktop.desktop", "Vesktop", "vesktop", "vesktop" },
    { "dev.vencord.Vesktop.desktop", "Vesktop", "vesktop", "vesktop" },
    { "discord.desktop", "Discord", "discord", "discord" },
    { "com.discordapp.Discord.desktop", "Discord", "discord", "discord" },
};

static void client_free(gpointer data)
{
    DiscordClient *client = data;
    g_free(client->program);
    g_free(client->desktop);
    g_free(client->record);
    g_free(client);
}

static char *desktop_source(const char *user, const char *id)
{
    if (g_file_test(user, G_FILE_TEST_IS_REGULAR))
        return g_strdup(user);
    for (const char *const *dir = g_get_system_data_dirs(); *dir; dir++) {
        g_autofree char *path = g_build_filename(*dir, "applications", id, NULL);
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
            return g_steal_pointer(&path);
    }
    return NULL;
}

static char *native_program(const char *desktop, const char *program)
{
    g_autoptr(GKeyFile) entry = g_key_file_new();
    if (!desktop || !g_key_file_load_from_file(entry, desktop, G_KEY_FILE_NONE, NULL))
        return NULL;
    g_autofree char *exec = g_key_file_get_string(entry, ENTRY, G_KEY_FILE_DESKTOP_KEY_EXEC, NULL);
    g_auto(GStrv) args = NULL;
    if (!exec || !g_shell_parse_argv(exec, NULL, &args, NULL))
        return NULL;
    g_autofree char *basename = g_path_get_basename(args[0]);
    if (g_ascii_strcasecmp(basename, program))
        return NULL;
    return g_find_program_in_path(args[0]);
}

static gboolean sandboxed_entry(const char *exec)
{
    g_auto(GStrv) args = NULL;
    if (!exec || !g_shell_parse_argv(exec, NULL, &args, NULL))
        return TRUE;
    g_autofree char *basename = g_path_get_basename(args[0]);
    return g_str_equal(basename, "flatpak") || g_str_equal(basename, "snap");
}

GPtrArray *discord_detect(const char *state)
{
    GPtrArray *clients = g_ptr_array_new_with_free_func(client_free);
    for (guint i = 0; i < G_N_ELEMENTS(known); i++) {
        g_autofree char *desktop = g_build_filename(g_get_user_data_dir(), "applications", known[i].id, NULL);
        g_autofree char *filename = g_strconcat("integration-", known[i].id, ".ini", NULL);
        g_autofree char *record = g_build_filename(state, filename, NULL);
        gboolean installed = g_file_test(record, G_FILE_TEST_IS_REGULAR);
        g_autofree char *source = desktop_source(desktop, known[i].id);
        g_autofree char *program = native_program(source, known[i].program);
        if (!program) {
            for (const char *const *dir = g_get_system_data_dirs(); *dir && !program; dir++) {
                g_autofree char *system = g_build_filename(*dir, "applications", known[i].id, NULL);
                program = native_program(system, known[i].program);
            }
        }
        if (!program)
            program = g_find_program_in_path(known[i].program);
        if (!program && installed) {
            g_autoptr(GKeyFile) saved = g_key_file_new();
            if (g_key_file_load_from_file(saved, record, G_KEY_FILE_NONE, NULL)) {
                g_autofree char *previous = g_key_file_get_string(saved, "Integration", "program", NULL);
                if (previous && g_path_is_absolute(previous) && g_file_test(previous, G_FILE_TEST_IS_EXECUTABLE))
                    program = g_steal_pointer(&previous);
            }
        }
        if (!installed && (!source || !program))
            continue;

        g_autoptr(GKeyFile) entry = g_key_file_new();
        g_autofree char *exec = NULL;
        if (source && g_key_file_load_from_file(entry, source, G_KEY_FILE_NONE, NULL))
            exec = g_key_file_get_string(entry, ENTRY, G_KEY_FILE_DESKTOP_KEY_EXEC, NULL);
        if (!installed && sandboxed_entry(exec))
            continue;

        DiscordClient *client = g_new0(DiscordClient, 1);
        client->id = known[i].id;
        client->name = known[i].name;
        client->program = g_steal_pointer(&program);
        client->desktop = g_steal_pointer(&desktop);
        client->record = g_steal_pointer(&record);
        client->installed = installed;
        g_ptr_array_add(clients, client);
    }
    return clients;
}

/* Exec has its own quoting in addition to the desktop file's string escaping. */
static char *exec_quote(const char *value)
{
    GString *quoted = g_string_new("\"");
    for (const char *p = value; *p; p++) {
        if (strchr("\"\\$`", *p))
            g_string_append_c(quoted, '\\');
        if (*p == '%')
            g_string_append_c(quoted, '%');
        g_string_append_c(quoted, *p);
    }
    g_string_append_c(quoted, '"');
    return g_string_free(quoted, FALSE);
}

static gboolean file_matches(const char *path, const char *expected)
{
    g_autofree char *data = NULL;
    gsize size = 0;
    if (!expected || !g_file_get_contents(path, &data, &size, NULL))
        return FALSE;
    g_autofree char *actual = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (guchar *)data, size);
    return g_str_equal(actual, expected);
}

static gboolean remove_file(const char *path, GError **error)
{
    if (!g_unlink(path) || errno == ENOENT)
        return TRUE;
    g_set_error_literal(error, G_FILE_ERROR, g_file_error_from_errno(errno), g_strerror(errno));
    return FALSE;
}

typedef struct {
    const char *group;
    const char *path;
    char *output;
    gsize size;
} LauncherPatch;

static gboolean prepare_launcher(LauncherPatch *patch, const char *source, const char *command,
                                 const char *arguments, GKeyFile *saved, GError **error)
{
    if (g_file_test(patch->path, G_FILE_TEST_IS_SYMLINK)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            tr("The Discord launcher is a symbolic link. Choose a standard desktop launcher."));
        return FALSE;
    }
    g_autoptr(GKeyFile) desktop = g_key_file_new();
    g_autofree char *original = NULL;
    gsize size = 0;
    if (!g_file_get_contents(source, &original, &size, error) ||
        !g_key_file_load_from_data(desktop, original, size, G_KEY_FILE_KEEP_COMMENTS | G_KEY_FILE_KEEP_TRANSLATIONS, error))
        return FALSE;
    if (g_str_equal(source, patch->path)) {
        g_autofree char *backup = g_base64_encode((const guchar *)original, size);
        g_autofree char *prior_digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)original, size);
        g_key_file_set_string(saved, patch->group, "previous", backup);
        g_key_file_set_string(saved, patch->group, "previous-digest", prior_digest);
    }
    g_autofree char *original_exec = g_key_file_get_string(desktop, ENTRY, G_KEY_FILE_DESKTOP_KEY_EXEC, NULL);
    g_auto(GStrv) args = NULL;
    gboolean minimized = original_exec && g_shell_parse_argv(original_exec, NULL, &args, NULL) &&
        g_strv_contains((const char *const *)args, "--start-minimized");
    g_autofree char *exec = g_strconcat(command, minimized ? " --start-minimized" : "", arguments, NULL);
    g_key_file_set_string(desktop, ENTRY, G_KEY_FILE_DESKTOP_KEY_EXEC, exec);
    g_key_file_remove_key(desktop, ENTRY, G_KEY_FILE_DESKTOP_KEY_TRY_EXEC, NULL);
    g_key_file_remove_key(desktop, ENTRY, G_KEY_FILE_DESKTOP_KEY_ACTIONS, NULL);
    g_key_file_set_boolean(desktop, ENTRY, G_KEY_FILE_DESKTOP_KEY_DBUS_ACTIVATABLE, FALSE);
    patch->output = g_key_file_to_data(desktop, &patch->size, error);
    if (!patch->output)
        return FALSE;
    g_autofree char *digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)patch->output, patch->size);
    g_key_file_set_string(saved, patch->group, "digest", digest);

    g_autofree char *directory = g_path_get_dirname(patch->path);
    if (!g_mkdir_with_parents(directory, 0755))
        return TRUE;
    g_set_error_literal(error, G_FILE_ERROR, g_file_error_from_errno(errno), g_strerror(errno));
    return FALSE;
}

static gboolean launcher_unchanged(const LauncherPatch *patch, GKeyFile *saved)
{
    if (!g_key_file_has_group(saved, patch->group))
        return TRUE;
    g_autofree char *digest = g_key_file_get_string(saved, patch->group, "digest", NULL);
    g_autofree char *prior = g_key_file_get_string(saved, patch->group, "previous-digest", NULL);
    return file_matches(patch->path, digest) || (prior ? file_matches(patch->path, prior) :
                                               !g_file_test(patch->path, G_FILE_TEST_EXISTS));
}

static gboolean restore_launcher(const LauncherPatch *patch, GKeyFile *saved, GError **error)
{
    if (!g_key_file_has_group(saved, patch->group))
        return TRUE;
    g_autofree char *backup = g_key_file_get_string(saved, patch->group, "previous", NULL);
    if (!backup)
        return remove_file(patch->path, error);
    gsize size;
    g_autofree guchar *data = g_base64_decode(backup, &size);
    return g_file_set_contents_full(patch->path, (const char *)data, size,
                                    G_FILE_SET_CONTENTS_CONSISTENT, 0644, error);
}

static char *autostart_source(const char *user, const char *id)
{
    if (g_file_test(user, G_FILE_TEST_IS_REGULAR))
        return g_strdup(user);
    for (const char *const *dir = g_get_system_config_dirs(); *dir; dir++) {
        g_autofree char *path = g_build_filename(*dir, "autostart", id, NULL);
        if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
            return g_steal_pointer(&path);
    }
    return NULL;
}

gboolean discord_set_installed(DiscordClient *client, const char *state, const char *easytor,
                               gboolean install, GError **error)
{
    g_autofree char *autostart = g_build_filename(g_get_user_config_dir(), "autostart", client->id, NULL);
    LauncherPatch desktop = { .group = "Integration", .path = client->desktop };
    LauncherPatch startup = { .group = "Autostart", .path = autostart };
    g_autoptr(GKeyFile) saved = g_key_file_new();
    if (client->installed) {
        if (install)
            return TRUE;
        if (!g_key_file_load_from_file(saved, client->record, G_KEY_FILE_NONE, error))
            return FALSE;
        if (!launcher_unchanged(&desktop, saved) || !launcher_unchanged(&startup, saved)) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                tr("The Discord launcher was changed outside EasyTor."));
            return FALSE;
        }
        return restore_launcher(&desktop, saved, error) && restore_launcher(&startup, saved, error) &&
               remove_file(client->record, error);
    }

    if (!install)
        return TRUE;
    g_autofree char *source = desktop_source(client->desktop, client->id);
    if (!source) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, tr("The Discord launcher could not be found."));
        return FALSE;
    }

    g_autofree char *binary = exec_quote(easytor);
    g_autofree char *state_arg = exec_quote(state);
    g_autofree char *command = g_strdup_printf("%s --state %s --discord-client=%s --", binary, state_arg, client->id);
    g_autofree char *startup_source = autostart_source(autostart, client->id);
    gboolean prepared = prepare_launcher(&desktop, source, command, " %U", saved, error) &&
        (!startup_source || prepare_launcher(&startup, startup_source, command, "", saved, error));
    g_autofree char *desktop_output = desktop.output;
    g_autofree char *startup_output = startup.output;
    if (!prepared)
        return FALSE;
    g_key_file_set_string(saved, desktop.group, "program", client->program);
    gsize record_size;
    g_autofree char *record_data = g_key_file_to_data(saved, &record_size, NULL);
    if (!g_file_set_contents_full(client->record, record_data, record_size,
                                  G_FILE_SET_CONTENTS_CONSISTENT, 0600, error))
        return FALSE;
    gboolean written = g_file_set_contents_full(desktop.path, desktop_output, desktop.size,
                                               G_FILE_SET_CONTENTS_CONSISTENT, 0644, error) &&
        (!startup_output || g_file_set_contents_full(startup.path, startup_output, startup.size,
                                                     G_FILE_SET_CONTENTS_CONSISTENT, 0644, error));
    if (!written && launcher_unchanged(&desktop, saved) && launcher_unchanged(&startup, saved) &&
        restore_launcher(&desktop, saved, NULL) && restore_launcher(&startup, saved, NULL))
        remove_file(client->record, NULL);
    return written;
}

char *discord_bus_name(const char *state)
{
    g_autofree char *digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, state, -1);
    return g_strconcat("io.github.balsammist.EasyTor.Connection.s", digest, NULL);
}

static void dismiss_error(GObject *dialog, GAsyncResult *result, gpointer loop)
{
    gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(dialog), result, NULL);
    g_main_loop_quit(loop);
}

static int launch_error(const char *message)
{
    g_printerr("%s\n", tr(message));
    if (gtk_init_check()) {
        g_autoptr(GtkAlertDialog) dialog = gtk_alert_dialog_new("%s", tr(message));
        const char *buttons[] = { tr("Close"), NULL };
        gtk_alert_dialog_set_buttons(dialog, buttons);
        g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
        gtk_alert_dialog_choose(dialog, NULL, NULL, dismiss_error, loop);
        g_main_loop_run(loop);
    }
    return 1;
}

static GVariant *connection_call(GDBusConnection *bus, const char *name, const char *method)
{
    return g_dbus_connection_call_sync(bus, name, BUS_PATH, BUS_INTERFACE, method, NULL,
                                      G_VARIANT_TYPE("(i)"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                      1000, NULL, NULL);
}

/* Electron reuses the process owning the normal profile's SingletonLock. */
static gboolean existing_client_conflicts(const char *id, const char *proxy)
{
    const char *config = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(known); i++)
        if (g_str_equal(known[i].id, id))
            config = known[i].config;
    if (!config)
        return FALSE;
    g_autofree char *lock = g_build_filename(g_get_user_config_dir(), config, "SingletonLock", NULL);
    g_autofree char *target = g_file_read_link(lock, NULL);
    if (!target)
        return FALSE;
    const char *suffix = strrchr(target, '-');
    if (!suffix)
        return FALSE;
    g_autofree char *host = g_strndup(target, suffix - target);
    if (!g_str_equal(host, g_get_host_name()))
        return TRUE;
    guint64 pid;
    if (!g_ascii_string_to_unsigned(suffix + 1, 10, 1, G_MAXINT, &pid, NULL))
        return TRUE;
    g_autofree char *proc = g_strdup_printf("/proc/%" G_GUINT64_FORMAT "/cmdline", pid);
    g_autofree char *cmdline = NULL;
    gsize size;
    if (!g_file_get_contents(proc, &cmdline, &size, NULL) || !size)
        return FALSE;
    gboolean integrated = FALSE, correct_port = FALSE;
    for (const char *arg = cmdline; arg < cmdline + size; arg += strlen(arg) + 1) {
        integrated |= g_str_equal(arg, "--easytor-discord-integration");
        correct_port |= g_str_equal(arg, proxy);
    }
    return !integrated || !correct_port;
}

static char *preload_path(const char *library)
{
    if (!strpbrk(library, " :\t\r\n"))
        return g_strdup(library);

    /* The dynamic loader treats spaces and colons in LD_PRELOAD as separators. */
    g_autofree char *directory = g_build_filename(g_get_user_runtime_dir(), "easytor-discord", NULL);
    struct stat status;
    if (strpbrk(directory, " :\t\r\n") || g_mkdir_with_parents(directory, 0700) ||
        lstat(directory, &status) || !S_ISDIR(status.st_mode) || status.st_uid != getuid() ||
        (status.st_mode & 0077))
        return NULL;
    g_autofree char *digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, library, -1);
    g_autofree char *path = g_build_filename(directory, digest, NULL);
    if (symlink(library, path)) {
        if (errno != EEXIST)
            return NULL;
        g_autofree char *target = g_file_read_link(path, NULL);
        if (g_strcmp0(library, target))
            return NULL;
    }
    return g_steal_pointer(&path);
}

int discord_launch(const char *id, const char *state, const char *easytor,
                   const char *library, char *const *uris)
{
    g_autoptr(GPtrArray) clients = discord_detect(state);
    DiscordClient *client = NULL;
    for (guint i = 0; i < clients->len; i++) {
        DiscordClient *match = g_ptr_array_index(clients, i);
        if (g_str_equal(match->id, id) && match->installed) {
            client = match;
            break;
        }
    }
    if (!client || !client->program || !g_file_test(library, G_FILE_TEST_IS_REGULAR))
        return launch_error("Discord integration is unavailable. Check EasyTor settings.");

    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus)
        return launch_error("Could not reach the EasyTor session.");
    g_autofree char *name = discord_bus_name(state);
    g_autoptr(GVariant) response = connection_call(bus, name, "Connect");
    gboolean requested = response != NULL;
    if (!requested) {
        g_autoptr(GSubprocess) started = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, NULL,
                                                       easytor, "--state", state, "--connect", NULL);
        if (!started)
            return launch_error("Could not start EasyTor.");
    }
    int port = 0;
    gint64 deadline = g_get_monotonic_time() + 120 * G_TIME_SPAN_SECOND;
    do {
        if (response) {
            g_variant_get(response, "(i)", &port);
            g_clear_pointer(&response, g_variant_unref);
            if (port > 0)
                break;
            if (port < 0)
                return launch_error("EasyTor could not connect. Open EasyTor to check the connection.");
        }
        g_usleep(350000);
        response = connection_call(bus, name, requested ? "GetPort" : "Connect");
        requested |= response != NULL;
    } while (g_get_monotonic_time() < deadline);
    if (port <= 0)
        return launch_error("EasyTor could not connect. Open EasyTor to check the connection.");

    g_autofree char *proxy = g_strdup_printf("--proxy-server=socks5://127.0.0.1:%d", port);
    if (existing_client_conflicts(id, proxy))
        return launch_error("Quit Discord from the tray, then open it again with its usual launcher.");

    g_autoptr(GPtrArray) args = g_ptr_array_new();
    g_ptr_array_add(args, client->program);
    g_ptr_array_add(args, proxy);
    g_ptr_array_add(args, "--easytor-discord-integration");
    for (guint i = 0; uris && uris[i]; i++)
        if (g_str_has_prefix(uris[i], "discord://") || g_str_equal(uris[i], "--start-minimized"))
            g_ptr_array_add(args, uris[i]);
    g_ptr_array_add(args, NULL);

    g_autofree char *preload = preload_path(library);
    if (!preload)
        return launch_error("Could not load the Discord voice component.");
    /* Apply the library and socket settings to this launch only. */
    g_autoptr(GSubprocessLauncher) launch = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
    g_subprocess_launcher_setenv(launch, "LD_PRELOAD", preload, TRUE);
    g_subprocess_launcher_setenv(launch, "BYPASS_DELAY", "50", TRUE);
    g_subprocess_launcher_setenv(launch, "BYPASS_FAKE_PACKETS", "1", TRUE);
    g_subprocess_launcher_setenv(launch, "BYPASS_USE_FAKE_BLOB", "0", TRUE);
    g_autoptr(GSubprocess) child = g_subprocess_launcher_spawnv(launch, (const char *const *)args->pdata, NULL);
    return child ? 0 : launch_error("Could not start Discord.");
}
