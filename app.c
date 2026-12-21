#include "bridges.h"
#include "tor-control.h"
#include "camera.h"
#include "language.h"
#include <gtk/gtk.h>
#include "windows-platform.h"
#ifdef G_OS_WIN32
#include <glib/gwin32.h>
#include <process.h>
#define EXE ".exe"
#define TOR_TRANSPORT "pluggable_transports/lyrebird.exe"
#define NULL_DEVICE "NUL"
#else
#include "discord.h"
#include <glib-unix.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#define EXE ""
#define NULL_DEVICE "/dev/null"
#endif
#include <glib/gstdio.h>
#include <errno.h>
#include <json-glib/json-glib.h>
#include <signal.h>
#include <stdio.h>

typedef enum { IDLE, FETCH, QR, STARTING, ONLINE, STOPPING, RETRY, WAIT_NET } Phase;
typedef enum {
    PICK_DEFAULT, PICK_MANUAL, PICK_AUTO, PICK_DIRECT, PICK_SNOWFLAKE, PICK_OBFS4, PICK_MEEK, PICK_FETCH
} BridgeChoice;
static const char *const mode_ids[] = {
    "smart", "manual", "fetched", "direct", "snowflake", "obfs4", "meek", NULL
};
static const char *const mode_labels[] = {
    "Automatic", "Manual bridges", "Fetched bridges", "Direct Tor", "Snowflake", "obfs4", "Meek", NULL
};
typedef struct {
    GtkApplication *gui;
    GtkWindow *window;
    GtkStack *pages;
    GtkWidget *log_page, *bridge_page, *bridge_text, *bridge_rows, *pick_manual, *pick_auto, *pick_fetch;
    GtkWidget *catalog_status, *settings_button, *mode_picker, *import_status, *active_method, *method_stack;
    GKeyFile *settings, *disabled;
    BridgeChoice mode, session_mode, current_mode;
    gboolean saving_mode, catalog_dirty, retry_fallback;
    guint smart_step;
    BridgeChoice initial_mode;
    char *settings_path, *disabled_path, *catalog_message;
    const char *catalog_transport;
    gboolean catalog_via_tor;
    int port_override;
    gboolean country_override;
    GtkAdjustment *log_scroll;
    guint log_pin, log_pin_frames;
    BridgeChoice next_choice;
    GHashTable *bridge_status, *bridge_success;
    char *control_path, *cookie_path, *choice_path;
    gboolean control_busy, renewed, prefer_auto, resume_after_stop;
    GtkTextBuffer *log_buffer;
    GtkTextView *log_view;
    GtkWidget *status, *endpoint, *details, *monitor, *progress, *toggle, *fetch, *image, *camera, *paste;
    CameraScan *scan;
    GQueue log;
    GMainLoop *loop;
    GSubprocess *tor, *helper, *catalog_fetch, *probe, *probe_owner, *qr_reader;
    GCancellable *image_dialog;
    GDataInputStream *output;
    char *self, *home, *prefix, *bundle, *state, *saved, *auto_saved, *config, *device, *country, *qr_file;
    char *active_bridges, *status_message;
    gboolean verify_bridges;
    gint bootstrap_stall;
    gint64 bootstrap_started, bootstrap_progress;
    int port, configured_port, attempt, bridge_count, check_interval, misses;
#ifdef G_OS_WIN32
    gpointer lock;
    WindowsNetwork *route_watch;
    guint route_timer;
    char *pending_client, *pending_proxy_template;
#else
    int lock;
#endif
    gboolean restarted_for_health, probe_reported, usable;
    guint health_timer, network_probe;
    GNetworkMonitor *network;
    gulong network_signal;
    gboolean network_available, fetch_interrupted, want_fresh, terminating;
    char *last_ok;
    gint64 probe_started;
    gboolean manual;
    gboolean wanted, quitting, headless, failed, autoconnect, verbose;
    gint percent;
    guint timer;
    Phase phase;
} App;

static void start_tor(App *app, const char *bridges);
static void start_fetch(App *app);
static void stop(App *app, gboolean quit);
static void quit_if_done(App *app);
static void stop_health(App *app);
static gboolean check_health(gpointer data);
static void resume_network(App *app);
static void connect_selected(App *app, BridgeChoice choice);
static void update_bridge_page(App *app);
static void restart_after_probe(App *app);
static void control_refresh(App *app, gboolean renew);
static void pin_log(App *app);
static gboolean start_builtin(App *app, BridgeChoice mode);
static gboolean next_smart_mode(App *app);
static void sync_mode_selection(App *app, BridgeChoice choice);
static void build_window_content(App *app);
static void build_method_picker(App *app, GtkBox *parent);
static GtkWidget *build_import_menu(App *app);
static void settings_clicked(GtkButton *button, gpointer data);
static void change_source(App *app, BridgeChoice choice);
static void update_catalog_actions(App *app);
static void update_import_actions(App *app);
#ifdef G_OS_WIN32
static void windows_client_clicked(GtkButton *button, gpointer data);
#endif
static void probe_after_network_change(App *app);
static char *curl_program(App *app);
static GSubprocess *spawn_curl(const char *const *args);
#ifdef G_OS_WIN32
static void launch_pending_client(App *app);
#endif
static char *enabled_bridges(App *app, gboolean manual);

static void add_log(App *app, const char *scope, const char *message)
{
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree char *time = g_date_time_format(now, "%H:%M:%S");
    char *line = g_strdup_printf("%s  %s  %s\n", time, tr(scope), tr(message));
    if (app->verbose)
        g_printerr("%s", line);
    g_queue_push_tail(&app->log, line);
    gboolean trim = g_queue_get_length(&app->log) > 400;
    if (trim)
        g_free(g_queue_pop_head(&app->log));
    if (app->log_buffer) {
        gboolean follow = app->log_scroll && gtk_widget_get_mapped(GTK_WIDGET(app->log_view)) &&
            gtk_adjustment_get_upper(app->log_scroll) - gtk_adjustment_get_page_size(app->log_scroll)
                - gtk_adjustment_get_value(app->log_scroll) < 24;
        if (trim) {
            GtkTextIter start, next;
            gtk_text_buffer_get_start_iter(app->log_buffer, &start);
            next = start;
            gtk_text_iter_forward_line(&next);
            gtk_text_buffer_delete(app->log_buffer, &start, &next);
        }
        GtkTextIter end;
        gtk_text_buffer_get_end_iter(app->log_buffer, &end);
        gtk_text_buffer_insert(app->log_buffer, &end, line, -1);
        if (follow)
            pin_log(app);
    }
}

static void log_tor(App *app, const char *line)
{
    if (g_str_has_suffix(line, "[notice] New control connection opened."))
        return;
    static GRegex *private_values;
    if (!private_values)
        private_values = g_regex_new(
            "https?://[^[:space:]\"']+|\\[[0-9a-f:]+\\](?::[0-9]+)?|"
            "\\b(?:[0-9]{1,3}\\.){3}[0-9]{1,3}(?::[0-9]+)?|"
            "\\b[0-9a-f]{40,}\\b", G_REGEX_CASELESS | G_REGEX_OPTIMIZE, 0, NULL);
    g_autofree char *valid = g_utf8_make_valid(line, -1);
    g_autofree char *safe = g_regex_replace_literal(private_values, valid, -1, 0, "[redacted]", 0, NULL);
    add_log(app, "Tor", safe);
}

static void update_details(App *app)
{
    if (!app->details)
        return;
    BridgeChoice mode = app->wanted ? app->current_mode : app->mode;
    const char *source = app->manual ? tr("imported manually") :
        app->verify_bridges ? tr("being checked") : tr("fetched automatically");
    int count = app->bridge_count;
    if (!app->wanted && (mode == PICK_MANUAL || mode == PICK_AUTO)) {
        g_autofree char *bridges = enabled_bridges(app, mode == PICK_MANUAL);
        count = bridges_count(bridges);
        source = tr(mode == PICK_MANUAL ? "imported manually" : "fetched automatically");
    }
    g_autofree char *text = count
        ? g_strdup_printf(tr("Bridges: %d · %s"), count, source)
        : g_strdup(tr("No bridges configured yet"));
    if (mode >= PICK_DIRECT && mode <= PICK_MEEK)
        gtk_label_set_text(GTK_LABEL(app->details), tr("Manage saved bridges independently of this connection."));
    else
        gtk_label_set_text(GTK_LABEL(app->details), text);
}

static void set_monitor(App *app, const char *message)
{
    if (app->monitor)
        gtk_label_set_text(GTK_LABEL(app->monitor), tr(message));
}

static void update_endpoint(App *app)
{
    if (app->endpoint) {
        g_autofree char *endpoint = g_strdup_printf("SOCKS5  ·  127.0.0.1:%d", app->port);
        gtk_label_set_text(GTK_LABEL(app->endpoint), endpoint);
    }
}

static void sync_connection_widgets(App *app)
{
    Phase phase = app->phase;
    gboolean idle = phase == IDLE;
    gtk_label_set_text(GTK_LABEL(app->status), tr(phase == ONLINE && !app->usable ?
        "Checking SOCKS5…" : app->status_message));
    if (app->method_stack) {
        gtk_stack_set_visible_child_name(GTK_STACK(app->method_stack), idle ? "choice" : "active");
        gtk_label_set_text(GTK_LABEL(app->active_method), tr(mode_labels[app->current_mode]));
    }
    update_catalog_actions(app);
    update_import_actions(app);
    update_details(app);
    update_bridge_page(app);
    gtk_widget_set_sensitive(app->toggle, phase != STOPPING);
    gtk_button_set_label(GTK_BUTTON(app->toggle), tr(idle ? "Connect" :
                         phase == ONLINE ? "Disconnect" : "Cancel"));
#ifdef G_OS_WIN32
    gtk_widget_set_visible(app->progress, phase == STARTING);
#else
    gtk_widget_set_opacity(app->progress, phase == STARTING ? 1 : 0);
#endif
    gtk_accessible_update_state(GTK_ACCESSIBLE(app->progress), GTK_ACCESSIBLE_STATE_HIDDEN,
        phase != STARTING, -1);
}

static void display(App *app, Phase phase, const char *message)
{
    app->phase = phase;
    if (phase == IDLE)
        app->port = app->configured_port;
    update_endpoint(app);
#ifdef G_OS_WIN32
    if (phase == IDLE) {
        g_clear_pointer(&app->pending_client, g_free);
        g_clear_pointer(&app->pending_proxy_template, g_free);
    }
#endif
    g_free(app->status_message);
    app->status_message = g_strdup(message);
    add_log(app, "Application", message);
    if (app->headless) {
        g_print("%s\n", tr(message));
        return;
    }
    sync_connection_widgets(app);
    if (phase == IDLE || phase == STOPPING)
        set_monitor(app, "SOCKS5 check paused");
    else if (phase == STARTING)
        set_monitor(app, "SOCKS5 checks start after connecting");
    else if (phase == RETRY)
        set_monitor(app, "Restoring SOCKS5");
    else if (phase == WAIT_NET)
        set_monitor(app, "SOCKS5 checks paused");
}

static void failure(App *app, const char *message)
{
    app->wanted = FALSE;
    display(app, IDLE, message);
    if (app->headless) {
        app->failed = TRUE;
        stop(app, TRUE);
    }
}

static void clear_timer(App *app)
{
    if (app->timer) {
        g_source_remove(app->timer);
        app->timer = 0;
    }
}

static char *read_bridges(const char *path, const char *kind)
{
    g_autofree char *data = NULL;
    if (!g_file_get_contents(path, &data, NULL, NULL) || !g_str_has_prefix(data, kind))
        return NULL;
    return bridges_parse(data + strlen(kind));
}

static char *read_automatic(App *app)
{
    if (g_file_test(app->auto_saved, G_FILE_TEST_EXISTS))
        return read_bridges(app->auto_saved, "automatic\n");
    return read_bridges(app->saved, "automatic\n");
}

static char *bridge_key(const char *line)
{
    return g_compute_checksum_for_string(G_CHECKSUM_SHA256, line, -1);
}

static gboolean bridge_enabled(App *app, const char *line, gboolean manual)
{
    g_autofree char *key = bridge_key(line);
    return !g_key_file_get_boolean(app->disabled, manual ? "manual" : "fetched", key, NULL);
}

static char *enabled_bridges(App *app, gboolean manual)
{
    g_autofree char *saved = manual ? read_bridges(app->saved, "manual\n") : read_automatic(app);
    if (!saved)
        return NULL;
    g_auto(GStrv) lines = g_strsplit(saved, "\n", -1);
    g_autoptr(GString) enabled = g_string_new(NULL);
    for (guint i = 0; lines[i] && *lines[i]; i++)
        if (bridge_enabled(app, lines[i], manual))
            g_string_append_printf(enabled, "%s\n", lines[i]);
    return enabled->len ? g_string_free(g_steal_pointer(&enabled), FALSE) : NULL;
}

static char *load_bridges(App *app)
{
    char *bridges = app->prefer_auto ? enabled_bridges(app, FALSE) : NULL;
    app->manual = FALSE;
    if (!bridges) {
        bridges = enabled_bridges(app, TRUE);
        app->manual = bridges != NULL;
    }
    if (!bridges && !app->prefer_auto)
        bridges = enabled_bridges(app, FALSE);
    app->bridge_count = bridges_count(bridges);
    return bridges;
}

static void remember_source(App *app)
{
    app->prefer_auto = !app->manual;
    if (!g_file_set_contents_full(app->choice_path, app->manual ? "manual\n" : "automatic\n", -1,
        G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL))
        add_log(app, "Bridges", "Could not remember the bridge source");
}

static gboolean write_keyfile(GKeyFile *file, const char *path)
{
    g_autofree char *data = g_key_file_to_data(file, NULL, NULL);
    return g_file_set_contents_full(path, data, -1,
        G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, NULL);
}

static gboolean save_bridges(App *app, const char *bridges, gboolean manual)
{
    /* Preserve legacy automatic data before replacing its old shared file. */
    if (manual && !g_file_test(app->auto_saved, G_FILE_TEST_EXISTS)) {
        g_autofree char *legacy = read_automatic(app);
        if (legacy && !save_bridges(app, legacy, FALSE))
            return FALSE;
    }
    g_autofree char *data = g_strconcat(manual ? "manual\n" : "automatic\n", bridges, NULL);
    if (!g_file_set_contents_full(manual ? app->saved : app->auto_saved, data, -1,
        G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, NULL))
        return FALSE;
    app->catalog_dirty = TRUE;
    return TRUE;
}

static gboolean append_bridges(App *app, const char *bridges, gboolean manual)
{
    g_autofree char *saved = manual ? read_bridges(app->saved, "manual\n") : read_automatic(app);
    g_autofree char *combined = bridges_merge(saved, bridges);
    return combined && save_bridges(app, combined, manual);
}

static gboolean import_bridges(App *app, const char *bridges)
{
    if (!append_bridges(app, bridges, TRUE))
        return FALSE;
    g_autofree char *enabled = enabled_bridges(app, TRUE);
    if (enabled && (app->phase == IDLE || app->phase == QR)) {
        app->manual = TRUE;
        app->bridge_count = bridges_count(enabled);
        remember_source(app);
    }
    return TRUE;
}

static void quit_if_done(App *app)
{
    if (!app->quitting || app->tor || app->helper || app->catalog_fetch || app->scan || app->probe || app->control_busy ||
        app->qr_reader || app->image_dialog)
        return;
    if (app->gui)
        g_application_quit(G_APPLICATION(app->gui));
    if (app->loop)
        g_main_loop_quit(app->loop);
}

static void terminate_tor(App *app)
{
#ifdef G_OS_WIN32
    g_subprocess_force_exit(app->tor);
#else
    g_subprocess_send_signal(app->tor, SIGTERM);
#endif
}

static gboolean kill_tor(gpointer data)
{
    App *app = data;
    app->timer = 0;
    if (app->tor)
        g_subprocess_force_exit(app->tor);
    return G_SOURCE_REMOVE;
}

static void stop(App *app, gboolean quit)
{
    app->wanted = FALSE;
#ifdef G_OS_WIN32
    g_clear_pointer(&app->pending_client, g_free);
    g_clear_pointer(&app->pending_proxy_template, g_free);
#endif
    app->resume_after_stop &= !quit;
    app->quitting |= quit;
    clear_timer(app);
    stop_health(app);
    if (quit && app->scan)
        camera_scan_cancel(app->scan);
    if (quit && app->qr_reader)
        g_subprocess_force_exit(app->qr_reader);
    if (quit && app->image_dialog)
        g_cancellable_cancel(app->image_dialog);
    if (app->tor) {
        app->terminating = TRUE;
        terminate_tor(app);
        app->timer = g_timeout_add_seconds(4, kill_tor, app);
    }
    if (app->helper)
        g_subprocess_force_exit(app->helper);
    if (quit && app->catalog_fetch)
        g_subprocess_force_exit(app->catalog_fetch);
    if (app->tor || app->helper)
        display(app, STOPPING, "Stopping…");
    else if (!app->quitting)
        display(app, IDLE, "Disconnected");
    quit_if_done(app);
}

static gboolean restart(gpointer data)
{
    App *app = data;
    app->timer = 0;
    if (!app->wanted || !app->network_available)
        return G_SOURCE_REMOVE;
    if (app->retry_fallback) {
        app->retry_fallback = FALSE;
        if (!next_smart_mode(app))
            failure(app, "No automatic connection worked. Choose another method or add bridges.");
    } else if (app->want_fresh) {
        start_fetch(app);
    } else if (app->active_bridges) {
        start_tor(app, app->active_bridges);
    } else {
        connect_selected(app, app->session_mode);
    }
    return G_SOURCE_REMOVE;
}

static void wait_for_network(App *app)
{
    display(app, WAIT_NET, "Offline. Will reconnect automatically");
}

static void schedule_retry(App *app)
{
    if (!app->network_available) {
        wait_for_network(app);
        return;
    }
    guint delay = MIN(1u << app->attempt, 60u);
    app->attempt = MIN(app->attempt + 1, 6);
    g_autofree char *message = g_strdup_printf(tr("Retrying in %u s"), delay);
    display(app, RETRY, message);
    app->timer = g_timeout_add_seconds(delay, restart, app);
}

static void tor_exited(GObject *source, GAsyncResult *result, gpointer data)
{
    App *app = data;
    g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
    GSubprocess *process = G_SUBPROCESS(source);
    if (g_subprocess_get_if_exited(process)) {
        g_autofree char *message = g_strdup_printf(tr("Process exited with code %d"), g_subprocess_get_exit_status(process));
        add_log(app, "Tor", message);
    } else if (g_subprocess_get_if_signaled(process)) {
        g_autofree char *message = g_strdup_printf(tr("Process stopped by signal %d"), g_subprocess_get_term_sig(process));
        add_log(app, "Tor", message);
    }
    clear_timer(app);
    stop_health(app);
    g_clear_object(&app->tor);
    app->terminating = FALSE;
    g_clear_object(&app->output);
    g_clear_pointer(&app->bridge_status, g_hash_table_unref);
    if (app->control_path)
        g_unlink(app->control_path);
    g_unlink(app->config);
    if (app->quitting) {
        quit_if_done(app);
    } else if (app->resume_after_stop) {
        app->resume_after_stop = FALSE;
        connect_selected(app, app->next_choice);
    } else if (!app->wanted) {
        display(app, IDLE, "Disconnected");
    } else {
        if (app->phase == STARTING && app->network_available) {
            if (app->session_mode == PICK_DEFAULT) {
                app->retry_fallback = TRUE;
            } else {
                failure(app, "Could not connect with this method. Try another method or edit your bridges.");
                return;
            }
        }
        schedule_retry(app);
    }
}

static gboolean bootstrap_timeout(gpointer data)
{
    App *app = data;
    gint64 now = g_get_monotonic_time();
    gboolean stalled = app->session_mode == PICK_DEFAULT &&
        now - app->bootstrap_progress >= MAX(45, app->bootstrap_stall) * G_TIME_SPAN_SECOND;
    if (!stalled && now - app->bootstrap_started < 90 * G_TIME_SPAN_SECOND)
        return G_SOURCE_CONTINUE;
    app->timer = 0;
    add_log(app, "Tor", stalled ? "Tor bootstrap stalled" : "Connection timed out after 90 seconds");
    app->terminating = TRUE;
    terminate_tor(app);
    app->timer = g_timeout_add_seconds(4, kill_tor, app);
    return G_SOURCE_REMOVE;
}

static void arm_bootstrap_timer(App *app)
{
    app->bootstrap_started = app->bootstrap_progress = g_get_monotonic_time();
    app->timer = g_timeout_add_seconds(1, bootstrap_timeout, app);
}

static void start_health(App *app)
{
    display(app, ONLINE, "Connected");
    set_monitor(app, "Checking SOCKS5…");
    app->health_timer = g_timeout_add_seconds(app->check_interval, check_health, app);
    control_refresh(app, FALSE);
    check_health(app);
}

static void resume_network(App *app)
{
    if (!app->wanted || !app->network_available || app->terminating || app->helper)
        return;
    app->misses = 0;
    app->attempt = 0;
    if (!app->tor) {
        app->timer = g_timeout_add_seconds(1, restart, app);
        return;
    }
    if (app->percent >= 100) {
        start_health(app);
    } else {
        g_autofree char *message = g_strdup_printf(tr("Connecting to Tor · %d%%"), app->percent);
        display(app, STARTING, message);
        arm_bootstrap_timer(app);
    }
}

static void network_changed(GNetworkMonitor *monitor, gboolean available, gpointer data)
{
    (void)monitor;
    App *app = data;
    if (app->network_available == available) {
        if (available)
            probe_after_network_change(app);
        return;
    }
    app->network_available = available;
    add_log(app, "Network", available ? "Network route restored" : "Network route lost");
    if (!app->wanted)
        return;
    if (!available) {
        g_clear_pointer(&app->bridge_status, g_hash_table_unref);
        if (!app->terminating)
            clear_timer(app);
        stop_health(app);
        if (app->phase == FETCH && app->helper) {
            app->fetch_interrupted = TRUE;
            app->want_fresh = TRUE;
            g_subprocess_force_exit(app->helper);
        }
        wait_for_network(app);
    } else {
        resume_network(app);
    }
}

static void tor_line(GObject *source, GAsyncResult *result, gpointer data)
{
    App *app = data;
    g_autofree char *line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source), result, NULL, NULL);
    if (!line || source != G_OBJECT(app->output))
        return;
    log_tor(app, line);
    if (app->wanted && (app->phase == STARTING || app->phase == WAIT_NET)) {
        const char *marker = strstr(line, "[notice] Bootstrapped ");
        if (marker) {
            char *end = NULL;
            gint64 progress = g_ascii_strtoll(marker + strlen("[notice] Bootstrapped "), &end, 10);
            if (*end == '%' && progress > app->percent && progress <= 100) {
                app->percent = progress;
                app->bootstrap_progress = g_get_monotonic_time();
                if (app->progress)
                    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->progress), progress / 100.0);
                if (app->phase == STARTING) {
                    if (progress == 100) {
                        clear_timer(app);
                        start_health(app);
                    } else {
                        g_autofree char *message = g_strdup_printf(tr("Connecting to Tor · %d%%"), app->percent);
                        display(app, STARTING, message);
                    }
                }
            }
        }
    }
    g_data_input_stream_read_line_async(app->output, G_PRIORITY_DEFAULT, NULL, tor_line, app);
}

static void stop_health(App *app)
{
    app->usable = FALSE;
    g_clear_handle_id(&app->network_probe, g_source_remove);
    if (app->health_timer) {
        g_source_remove(app->health_timer);
        app->health_timer = 0;
    }
    if (app->probe) {
        g_clear_object(&app->probe_owner);
        g_subprocess_force_exit(app->probe);
    }
}

static gboolean tor_confirmed(const char *text)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!text || !json_parser_load_from_data(parser, text, -1, NULL))
        return FALSE;
    JsonNode *root = json_parser_get_root(parser);
    if (!root || !JSON_NODE_HOLDS_OBJECT(root))
        return FALSE;
    JsonNode *value = json_object_get_member(json_node_get_object(root), "IsTor");
    return value && JSON_NODE_HOLDS_VALUE(value) &&
           json_node_get_value_type(value) == G_TYPE_BOOLEAN && json_node_get_boolean(value);
}

static void run_probe(App *app, gboolean fallback);

static void probe_result(App *app, gboolean healthy, gboolean fallback)
{
    app->usable = healthy;
    if (app->status)
        gtk_label_set_text(GTK_LABEL(app->status), tr(healthy ? app->status_message : "Checking SOCKS5…"));
    if (healthy) {
#ifdef G_OS_WIN32
        launch_pending_client(app);
#endif
        gboolean report = !app->probe_reported || app->misses || app->renewed || app->restarted_for_health;
        app->probe_reported = TRUE;
        if ((app->current_mode == PICK_MANUAL || app->current_mode == PICK_AUTO) &&
            app->prefer_auto == app->manual)
            remember_source(app);
        app->renewed = FALSE;
        if (!app->headless && app->bridge_page && gtk_widget_get_mapped(app->bridge_page))
            control_refresh(app, FALSE);
        if (app->verify_bridges) {
            app->verify_bridges = FALSE;
            add_log(app, "Bridges", "Tor confirmed the fetched bridges work");
            update_details(app);
        }
        app->attempt = 0;
        app->misses = 0;
        app->restarted_for_health = FALSE;
        g_autoptr(GDateTime) now = g_date_time_new_now_local();
        g_clear_pointer(&app->last_ok, g_free);
        app->last_ok = g_date_time_format(now, "%H:%M:%S");
        gint64 elapsed = (g_get_monotonic_time() - app->probe_started) / 1000;
        g_autofree char *detail = g_strdup_printf(tr("SOCKS5 responding · %s · %" G_GINT64_FORMAT " ms%s"),
                                                 app->last_ok, elapsed, fallback ? tr(" · fallback check") : "");
        set_monitor(app, detail);
        if (report)
            add_log(app, "Health check", fallback ? "Fallback HTTPS check through SOCKS5 passed" : "Tor exit confirmed");
        return;
    }
    int threshold = app->probe_reported ? 3 : 2;
    if (++app->misses < threshold) {
        g_autofree char *detail = app->last_ok
            ? g_strdup_printf(tr("SOCKS5 failed · last response at %s"), app->last_ok)
            : g_strdup(tr("SOCKS5 did not respond · 1 of 2"));
        set_monitor(app, detail);
        if (app->misses == 1)
            add_log(app, "Health check", "Both HTTPS checks through SOCKS5 failed");
        return;
    }
    if (app->control_busy)
        return;
    if (!app->renewed && app->control_path && g_subprocess_get_identifier(app->tor)) {
        app->renewed = TRUE;
        set_monitor(app, "Requesting new Tor circuits…");
        control_refresh(app, TRUE);
        return;
    }
    restart_after_probe(app);
}

static void restart_after_probe(App *app)
{
    set_monitor(app, "SOCKS5 did not respond · reconnecting");
    add_log(app, "Health check", "Repeated checks failed. Restarting Tor");
    if (app->session_mode == PICK_DEFAULT && (app->verify_bridges || app->restarted_for_health))
        app->retry_fallback = TRUE;
    app->restarted_for_health = TRUE;
    app->misses = 0;
    stop_health(app);
    display(app, RETRY, "SOCKS5 is not responding. Reconnecting…");
    app->terminating = TRUE;
    terminate_tor(app);
    app->timer = g_timeout_add_seconds(4, kill_tor, app);
}

typedef struct {
    GSubprocess *owner;
    char *socket_path, *cookie_path;
    gboolean renew;
    gint64 pid;
} ControlWork;

static void free_control_work(gpointer data)
{
    ControlWork *work = data;
    g_clear_object(&work->owner);
    g_free(work->socket_path);
    g_free(work->cookie_path);
    g_free(work);
}

static void control_work(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source;
    (void)cancel;
    ControlWork *work = data;
    GHashTable *statuses = tor_control_query(work->socket_path, work->cookie_path, work->pid, work->renew);
    g_task_return_pointer(task, statuses, (GDestroyNotify)g_hash_table_unref);
}

static void control_finished(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source;
    App *app = data;
    ControlWork *work = g_task_get_task_data(G_TASK(result));
    g_autoptr(GHashTable) statuses = g_task_propagate_pointer(G_TASK(result), NULL);
    app->control_busy = FALSE;
    gboolean answered = statuses != NULL;
    if (app->tor == work->owner && app->wanted && app->phase == ONLINE) {
        if (statuses) {
            g_clear_pointer(&app->bridge_status, g_hash_table_unref);
            app->bridge_status = g_steal_pointer(&statuses);
            GHashTableIter iter;
            gpointer key, value;
            g_hash_table_iter_init(&iter, app->bridge_status);
            while (g_hash_table_iter_next(&iter, &key, &value))
                if (GPOINTER_TO_INT(value) == BRIDGE_CIRCUIT)
                    g_hash_table_add(app->bridge_success, g_strdup(key));
            update_bridge_page(app);
        }
        if (work->renew && app->renewed) {
            if (answered && app->misses) {
                app->misses = 0;
                add_log(app, "Tor", "Requested new circuits. The local SOCKS port stays available");
            } else if (app->misses) {
                restart_after_probe(app);
            }
        }
    }
    quit_if_done(app);
}

static void control_refresh(App *app, gboolean renew)
{
    if (!app->control_path || !app->tor || app->control_busy)
        return;
    const char *identifier = g_subprocess_get_identifier(app->tor);
    if (!identifier)
        return;
    ControlWork *work = g_new0(ControlWork, 1);
    work->pid = g_ascii_strtoll(identifier, NULL, 10);
    work->owner = g_object_ref(app->tor);
    work->socket_path = g_strdup(app->control_path);
    work->cookie_path = g_strdup(app->cookie_path);
    work->renew = renew;
    app->control_busy = TRUE;
    g_autoptr(GTask) task = g_task_new(NULL, NULL, control_finished, app);
    g_task_set_task_data(task, work, free_control_work);
    g_task_run_in_thread(task, control_work);
}

static void probe_done(GObject *source, GAsyncResult *result, gpointer data)
{
    App *app = data;
    g_autofree char *out = NULL;
    gboolean success = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &out, NULL, NULL) &&
                       g_subprocess_get_successful(G_SUBPROCESS(source));
    gboolean fallback = GPOINTER_TO_INT(g_object_get_data(source, "fallback"));
    gboolean current = app->phase == ONLINE && app->wanted && app->probe_owner == app->tor;
    g_clear_object(&app->probe);
    g_clear_object(&app->probe_owner);
    if (!current) {
        quit_if_done(app);
        return;
    }
    gboolean healthy = success && (fallback ? !g_strcmp0(out, "204") : tor_confirmed(out));
    if (!healthy && !fallback && !success) {
        run_probe(app, TRUE);
        return;
    }
    probe_result(app, healthy, fallback);
}

static void run_probe(App *app, gboolean fallback)
{
    g_autofree char *socks = g_strdup_printf("socks5h://127.0.0.1:%d", app->port);
    g_autofree char *curl = curl_program(app);
    const char *args[] = { curl, "-q", "--fail", "--silent", "--max-time", "10",
        "--connect-timeout", "5", "--max-filesize", "4096", "--proto", "=https",
#ifndef G_OS_WIN32
        "--noproxy", "",
#endif
        "--proxy", socks,
        fallback ? "--output" : "--header", fallback ? NULL_DEVICE : "Accept: application/json",
        fallback ? "--write-out" : "https://check.torproject.org/api/ip",
        fallback ? "%{http_code}" : NULL, fallback ? "https://www.gstatic.com/generate_204" : NULL, NULL };
    app->probe = spawn_curl(args);
    if (!app->probe) {
        probe_result(app, FALSE, fallback);
        return;
    }
    app->probe_started = g_get_monotonic_time();
    app->probe_owner = g_object_ref(app->tor);
    g_object_set_data(G_OBJECT(app->probe), "fallback", GINT_TO_POINTER(fallback));
    g_subprocess_communicate_utf8_async(app->probe, NULL, NULL, probe_done, app);
}

static gboolean check_health(gpointer data)
{
    App *app = data;
    if (app->phase == ONLINE && app->wanted && !app->probe)
        run_probe(app, FALSE);
    return G_SOURCE_CONTINUE;
}

static gboolean network_probe_due(gpointer data)
{
    App *app = data;
    if (app->probe)
        return G_SOURCE_CONTINUE;
    app->network_probe = 0;
    check_health(app);
    return G_SOURCE_REMOVE;
}

static void probe_after_network_change(App *app)
{
    if (app->phase == ONLINE && app->wanted && !app->network_probe)
        app->network_probe = g_timeout_add_seconds(2, network_probe_due, app);
}

#ifdef G_OS_WIN32
static gboolean poll_windows_routes(gpointer data)
{
    App *app = data;
    if (windows_network_changed(app->route_watch))
        probe_after_network_change(app);
    return G_SOURCE_CONTINUE;
}
#endif

static char *tor_quote(const char *path)
{
    g_autoptr(GString) quoted = g_string_new("\"");
    for (const char *p = path; *p; p++) {
#ifdef G_OS_WIN32
        if (*p == '\\') {
            g_string_append_c(quoted, '/');
            continue;
        }
#endif
        if (*p == '\\' || *p == '"')
            g_string_append_c(quoted, '\\');
        g_string_append_c(quoted, *p);
    }
    g_string_append_c(quoted, '"');
    return g_string_free(g_steal_pointer(&quoted), FALSE);
}

static char *find_asset(App *app, const char *directory, const char *name)
{
    char *local = g_build_filename(app->home, name, NULL);
    if (g_file_test(local, G_FILE_TEST_IS_REGULAR))
        return local;
    g_free(local);
    return g_build_filename(app->prefix, directory, "mostik-gui", name, NULL);
}

static char *curl_program(App *app)
{
#ifdef G_OS_WIN32
    g_autofree char *local = g_build_filename(app->home, "curl.exe", NULL);
    if (g_file_test(local, G_FILE_TEST_IS_REGULAR))
        return g_steal_pointer(&local);
    return windows_system_program("curl.exe");
#else
    (void)app;
    return g_strdup("curl");
#endif
}

static GSubprocess *spawn_curl(const char *const *args)
{
    GSubprocessFlags flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE;
#ifdef G_OS_WIN32
    /* The explicit SOCKS proxy must take precedence over inherited bypass lists. */
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(flags);
    g_subprocess_launcher_unsetenv(launcher, "NO_PROXY");
    g_subprocess_launcher_unsetenv(launcher, "no_proxy");
    return g_subprocess_launcher_spawnv(launcher, args, NULL);
#else
    return g_subprocess_newv(args, flags, NULL);
#endif
}

static void start_tor(App *app, const char *bridges)
{
    g_assert(bridges != NULL);
    g_autofree char *tor = app->bundle ? g_build_filename(app->bundle, "tor", "tor" EXE, NULL) :
                                      g_find_program_in_path("tor" EXE);
    g_autofree char *transport = app->bundle ?
        g_build_filename(app->bundle, "tor", "pluggable_transports", "lyrebird" EXE, NULL) :
        find_asset(app, "lib", "lyrebird" EXE);
    if (!tor || !g_file_test(tor, G_FILE_TEST_IS_EXECUTABLE) || (*bridges && !g_file_test(transport, G_FILE_TEST_IS_EXECUTABLE))) {
        failure(app, "Tor or Lyrebird is missing. Install the Arch package or specify a Tor Expert Bundle.");
        return;
    }
#ifdef G_OS_WIN32
    /* Tor still uses Windows narrow file APIs for its data directory. */
    g_autofree char *tor_state = g_win32_locale_filename_from_utf8(app->state);
    if (!tor_state) {
        failure(app, "Tor cannot use this state directory. Choose a different path with --state.");
        return;
    }
    g_autofree char *data_dir = g_strconcat(tor_state, "/data", NULL);
#else
    g_autofree char *data_dir = g_build_filename(app->state, "data", NULL);
#endif
    g_autofree char *dir = tor_quote(data_dir);
#ifndef G_OS_WIN32
    if (*bridges && strpbrk(transport, " \t#\\")) {
        failure(app, "The Lyrebird path may only contain plain path characters without spaces, # or backslashes.");
        return;
    }

#endif
    g_autoptr(GString) config = g_string_new(NULL);
    g_string_append_printf(config,
        "ClientOnly 1\nDataDirectory %s\nSocksPort 127.0.0.1:%d\n"
        "UseBridges %d\n"
        "GeoIPFile \"\"\nGeoIPv6File \"\"\nLog notice stdout\n"
        "SafeLogging 1\n", dir, app->port, *bridges != '\0');
#ifndef G_OS_WIN32
    g_string_append_printf(config, "__OwningControllerProcess %ld\n", (long)getpid());
#endif
    if (*bridges)
        g_string_append_printf(config,
            "ClientTransportPlugin webtunnel,obfs4,snowflake,meek_lite exec %s\n",
#ifdef G_OS_WIN32
            TOR_TRANSPORT);
#else
            transport);
#endif
    if (app->control_path) {
#ifdef G_OS_WIN32
        g_autofree char *port_file = g_strconcat(tor_state, "/control-port", NULL);
        g_autofree char *cookie_file = g_strconcat(tor_state, "/control-cookie", NULL);
        g_autofree char *socket_path = tor_quote(port_file);
        g_autofree char *cookie_path = tor_quote(cookie_file);
#else
        g_autofree char *socket_path = tor_quote(app->control_path);
        g_autofree char *cookie_path = tor_quote(app->cookie_path);
#endif
        g_unlink(app->control_path);
        g_unlink(app->cookie_path);
#ifdef G_OS_WIN32
        g_string_append_printf(config, "ControlPort 127.0.0.1:auto\nControlPortWriteToFile %s\n",
                               socket_path);
#else
        g_string_append_printf(config, "ControlSocket %s\n", socket_path);
#endif
        g_string_append_printf(config, "CookieAuthentication 1\nCookieAuthFile %s\n", cookie_path);
    }
    app->renewed = FALSE;
    app->probe_reported = FALSE;
    if (bridges != app->active_bridges) {
        g_free(app->active_bridges);
        app->active_bridges = g_strdup(bridges);
    }
    g_auto(GStrv) lines = g_strsplit(bridges, "\n", -1);
    for (guint i = 0; lines[i] && *lines[i]; i++)
        g_string_append_printf(config, "Bridge %s\n", lines[i]);
    app->bridge_count = bridges_count(bridges);
    if (!g_file_set_contents_full(app->config, config->str, config->len,
        G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL)) {
        failure(app, "Could not write the Tor configuration.");
        return;
    }
    g_autoptr(GError) launch_error = NULL;
    g_autoptr(GSubprocessLauncher) launch = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
    const char *proxy_variables[] = { "http_proxy", "HTTP_PROXY", "https_proxy", "HTTPS_PROXY",
        "all_proxy", "ALL_PROXY", "TOR_PT_PROXY", NULL };
    for (guint i = 0; proxy_variables[i]; i++)
        g_subprocess_launcher_unsetenv(launch, proxy_variables[i]);
    g_subprocess_launcher_setenv(launch, "LC_ALL", "C", TRUE);
    g_subprocess_launcher_setenv(launch, "GOMEMLIMIT", "12MiB", FALSE);
    g_subprocess_launcher_setenv(launch, "GOMAXPROCS", "2", FALSE);
    g_subprocess_launcher_setenv(launch, "GOGC", "60", FALSE);
    g_subprocess_launcher_setenv(launch, "MALLOC_ARENA_MAX", "2", FALSE);
#ifdef G_OS_WIN32
    g_autofree char *directory = g_path_get_dirname(tor);
    g_autofree char *parent = g_strdup_printf("%ld", (long)getpid());
    g_autofree char *supervisor = find_asset(app, "lib", "mostik-tor.exe");
    app->tor = g_subprocess_launcher_spawn(launch, &launch_error, supervisor, parent, tor, app->config, directory, NULL);
#else
    if (app->bundle) {
        g_autofree char *lib = g_path_get_dirname(tor);
        g_subprocess_launcher_setenv(launch, "LD_LIBRARY_PATH", lib, TRUE);
    }
    app->tor = g_subprocess_launcher_spawn(launch, &launch_error, tor, "-f", app->config, NULL);
#endif
    if (!app->tor) {
        if (app->headless)
            g_printerr("%s\n", launch_error->message);
        else
            add_log(app, "Tor", launch_error->message);
        g_unlink(app->config);
        failure(app, "Could not start Tor.");
        return;
    }
    app->percent = 0;
    if (app->progress)
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->progress), 0);
    display(app, STARTING, "Connecting to Tor…");
    app->output = g_data_input_stream_new(g_subprocess_get_stdout_pipe(app->tor));
    g_data_input_stream_set_newline_type(app->output, G_DATA_STREAM_NEWLINE_TYPE_ANY);
    g_data_input_stream_read_line_async(app->output, G_PRIORITY_DEFAULT, NULL, tor_line, app);
    g_subprocess_wait_async(app->tor, NULL, tor_exited, app);
    arm_bootstrap_timer(app);
}

static void helper_done(GObject *source, GAsyncResult *result, gpointer data)
{
    App *app = data;
    const gboolean interrupted = app->fetch_interrupted;
    app->fetch_interrupted = FALSE;
    const gboolean fetching = app->phase == FETCH;
    g_autofree char *out = NULL;
    gboolean success = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &out, NULL, NULL) &&
                       g_subprocess_get_successful(G_SUBPROCESS(source));
    gboolean cancelled = app->phase == STOPPING;
    int status = g_subprocess_get_if_exited(G_SUBPROCESS(source)) ?
                 g_subprocess_get_exit_status(G_SUBPROCESS(source)) : 2;
    g_clear_object(&app->helper);
    if (app->quitting) {
        quit_if_done(app);
        return;
    }
    if (cancelled) {
        if (app->resume_after_stop) {
            app->resume_after_stop = FALSE;
            connect_selected(app, app->next_choice);
        } else {
            display(app, IDLE, "Disconnected");
        }
        return;
    }
    if (interrupted) {
        resume_network(app);
        return;
    }
    g_autofree char *bridges = success ?
        (fetching ? bridges_from_moat(out) : bridges_parse(out)) : NULL;
    if (fetching) {
        if (!bridges || !append_bridges(app, bridges, FALSE)) {
            add_log(app, "Bridges", "Could not fetch and save bridges");
            if (app->session_mode == PICK_DEFAULT && next_smart_mode(app))
                return;
            failure(app, "Could not fetch and save bridges");
            return;
        }
        app->manual = FALSE;
        app->current_mode = PICK_AUTO;
        app->verify_bridges = TRUE;
        add_log(app, "Bridges", "New bridges received. Checking the connection");
        g_auto(GStrv) received = g_strsplit(bridges, "\n", -1);
        g_autoptr(GString) selected = g_string_new(NULL);
        for (guint i = 0; received[i] && *received[i]; i++)
            if (bridge_enabled(app, received[i], FALSE))
                g_string_append_printf(selected, "%s\n", received[i]);
        g_free(bridges);
        bridges = selected->len ? g_string_free(g_steal_pointer(&selected), FALSE) : NULL;
        if (!bridges) {
            if (app->session_mode == PICK_DEFAULT && next_smart_mode(app))
                return;
            failure(app, "All bridges in this list are disabled.");
            return;
        }
    } else {
        if (!bridges) {
            failure(app, status == 2 ? "Could not open the image." :
                     "No supported Tor bridge QR code was found in the image.");
            return;
        }
        if (!import_bridges(app, bridges)) {
            failure(app, "Could not save bridges.");
            return;
        }
        g_clear_pointer(&bridges, g_free);
        bridges = enabled_bridges(app, TRUE);
        app->current_mode = PICK_MANUAL;
        if (!bridges && app->wanted) {
            failure(app, "All bridges in this list are disabled.");
            return;
        }
    }
    if (app->wanted && app->network_available)
        start_tor(app, bridges);
    else if (app->wanted) {
        g_free(app->active_bridges);
        app->active_bridges = g_steal_pointer(&bridges);
        wait_for_network(app);
    }
    else
        display(app, IDLE, "Bridges imported from QR code");
}

static void run_helper(App *app, const char *const *args, Phase phase, const char *message)
{
    app->helper = g_subprocess_newv(args, G_SUBPROCESS_FLAGS_STDOUT_PIPE |
        G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
    if (!app->helper) {
        failure(app, "Could not start the helper.");
        return;
    }
    display(app, phase, message);
    g_subprocess_communicate_utf8_async(app->helper, NULL, NULL, helper_done, app);
}

static GSubprocess *fetch_process(App *app, const char *transport, gboolean via_tor)
{
    g_autofree char *body = g_strdup_printf("{\"country\":\"%s\",\"transports\":[%s]}",
        app->country, transport);
    if (!via_tor) {
        g_autofree char *helper = find_asset(app, "lib", "mostik-moat" EXE);
        g_autofree char *lyrebird = app->bundle ?
            g_build_filename(app->bundle, "tor", "pluggable_transports", "lyrebird" EXE, NULL) :
            find_asset(app, "lib", "lyrebird" EXE);
        return g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
            NULL, helper, body, lyrebird, app->state, NULL);
    }
    g_autofree char *proxy = g_strdup_printf("socks5h://127.0.0.1:%d", app->port);
    g_autofree char *curl = curl_program(app);
    const char *args[] = { curl, "-q", "--fail", "--silent", "--max-time", "12",
        "--max-filesize", "32768", "--proto", "=https", "--header", "Content-Type: application/json",
#ifndef G_OS_WIN32
        "--noproxy", "",
#endif
        "--proxy", proxy, "--data-binary", body,
        "https://bridges.torproject.org/moat/circumvention/settings", NULL };
    return spawn_curl(args);
}

static void start_fetch(App *app)
{
    app->want_fresh = FALSE;
    app->helper = fetch_process(app, "\"webtunnel\",\"obfs4\",\"snowflake\",\"meek\"", FALSE);
    if (!app->helper) {
        if (app->session_mode == PICK_DEFAULT && next_smart_mode(app))
            return;
        failure(app, "Could not start the helper.");
        return;
    }
    display(app, FETCH, "Fetching bridges from Tor Project…");
    g_subprocess_communicate_utf8_async(app->helper, NULL, NULL, helper_done, app);
}

static void catalog_notice(App *app, const char *message)
{
    g_free(app->catalog_message);
    app->catalog_message = g_strdup(message);
    if (app->phase == IDLE) {
        g_autofree char *selected = load_bridges(app);
        update_details(app);
    }
    update_catalog_actions(app);
    update_bridge_page(app);
}

static void catalog_done(GObject *source, GAsyncResult *result, gpointer data)
{
    App *app = data;
    g_autofree char *out = NULL;
    gboolean success = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &out, NULL, NULL)
                       && g_subprocess_get_successful(G_SUBPROCESS(source));
    g_clear_object(&app->catalog_fetch);
    if (app->quitting) {
        quit_if_done(app);
        return;
    }
    g_autofree char *incoming = success ? bridges_from_moat(out) : NULL;
    if (!incoming && !app->catalog_via_tor && app->phase == ONLINE && app->tor) {
        app->catalog_via_tor = TRUE;
        app->catalog_fetch = fetch_process(app, app->catalog_transport, TRUE);
        if (app->catalog_fetch) {
            g_subprocess_communicate_utf8_async(app->catalog_fetch, NULL, NULL, catalog_done, app);
            return;
        }
    }
    g_autofree char *previous = read_automatic(app);
    g_autofree char *merged = incoming ? bridges_merge(previous, incoming) : NULL;
    int new_count = bridges_count(merged) - bridges_count(previous);
    if (!success)
        catalog_notice(app, "Could not reach Tor Project. Try Telegram or import bridge lines.");
    else if (!incoming)
        catalog_notice(app, "Tor Project did not return usable bridges. Try another transport or import bridge lines.");
    else if (!merged || (new_count && !save_bridges(app, merged, FALSE)))
        catalog_notice(app, "Could not save bridges. Check storage or remove unused bridges.");
    else if (!new_count)
        catalog_notice(app, "Tor Project returned bridges already in your list.");
    else
        catalog_notice(app, "New bridges added. Choose fetched bridges to use them.");
}

static gboolean can_import(App *app)
{
    return !app->quitting && app->phase != STOPPING && !app->scan && !app->qr_reader &&
           !app->image_dialog;
}

static void update_import_actions(App *app)
{
    if (!app->image)
        return;
    gboolean available = can_import(app);
    gtk_widget_set_sensitive(app->image, available);
    gtk_widget_set_sensitive(app->camera, available);
    gtk_widget_set_sensitive(app->paste, available);
}

static void import_notice(App *app, const char *message)
{
    add_log(app, "Bridges", message);
    if (app->import_status)
        gtk_label_set_text(GTK_LABEL(app->import_status), tr(message));
}

static void qr_finished(GObject *source, GAsyncResult *result, gpointer data)
{
    App *app = data;
    g_autofree char *out = NULL;
    gboolean read = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &out, NULL, NULL);
    int status = read && g_subprocess_get_if_exited(G_SUBPROCESS(source)) ?
                 g_subprocess_get_exit_status(G_SUBPROCESS(source)) : 2;
    g_clear_object(&app->qr_reader);
    if (app->quitting) {
        quit_if_done(app);
        return;
    }
    update_import_actions(app);
    g_autofree char *bridges = status == 0 ? bridges_parse(out) : NULL;
    if (!bridges) {
        import_notice(app, status == 2 ? "Could not open the image." :
            "No supported Tor bridge QR code was found in the image.");
        return;
    }
    import_notice(app, import_bridges(app, bridges) ? "Bridges imported from QR code" :
        "Could not save bridges.");
    update_details(app);
    update_bridge_page(app);
}

static void start_qr(App *app, const char *target)
{
    g_autofree char *helper = find_asset(app, "lib", "mostik-qr" EXE);
    const char *args[] = { helper, "image", target, NULL };
    if (app->headless) {
        run_helper(app, args, QR, "Reading QR code from image…");
        return;
    }
    if (!can_import(app))
        return;
    app->qr_reader = g_subprocess_newv(args, G_SUBPROCESS_FLAGS_STDOUT_PIPE |
        G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
    if (!app->qr_reader) {
        import_notice(app, "Could not start the helper.");
        return;
    }
    import_notice(app, "Reading QR code from image…");
    update_import_actions(app);
    g_subprocess_communicate_utf8_async(app->qr_reader, NULL, NULL, qr_finished, app);
}

static gboolean port_available(App *app)
{
    g_autoptr(GSocket) socket = g_socket_new(G_SOCKET_FAMILY_IPV4,
        G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL);
    g_autoptr(GInetAddress) loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    g_autoptr(GSocketAddress) address = g_inet_socket_address_new(loopback, app->port);
#ifdef G_OS_WIN32
    gboolean reuse = FALSE;
#else
    gboolean reuse = TRUE;
#endif
    if (socket && g_socket_bind(socket, address, reuse, NULL))
        return TRUE;
    g_autofree char *message = g_strdup_printf(tr("Port 127.0.0.1:%d is unavailable. Choose a different port."), app->port);
    failure(app, message);
    return FALSE;
}

static gboolean start_builtin(App *app, BridgeChoice mode)
{
    g_autofree char *bridges = NULL;
    if (mode == PICK_DIRECT) {
        bridges = g_strdup("");
    } else {
        g_autofree char *path = app->bundle ?
            g_build_filename(app->bundle, "tor", "pluggable_transports", "pt_config.json", NULL) :
            find_asset(app, "share", "pt_config.json");
        g_autofree char *json = NULL;
        if (g_file_get_contents(path, &json, NULL, NULL))
            bridges = bridges_builtin(json, mode_ids[mode]);
    }
    if (!bridges)
        return FALSE;
    app->current_mode = mode;
    app->verify_bridges = FALSE;
    if (app->network_available) {
        start_tor(app, bridges);
    } else {
        app->active_bridges = g_steal_pointer(&bridges);
        wait_for_network(app);
    }
    return TRUE;
}

static gboolean next_smart_mode(App *app)
{
    app->verify_bridges = FALSE;
    const BridgeChoice methods[] = { PICK_MANUAL, PICK_AUTO, PICK_FETCH, PICK_SNOWFLAKE, PICK_OBFS4, PICK_MEEK };
    while (app->smart_step < G_N_ELEMENTS(methods)) {
        BridgeChoice method = methods[app->smart_step++];
        if (method == PICK_MANUAL || method == PICK_AUTO) {
            if (app->initial_mode == method)
                continue;
            g_autofree char *bridges = enabled_bridges(app, method == PICK_MANUAL);
            if (!bridges)
                continue;
            app->manual = method == PICK_MANUAL;
            app->current_mode = method;
            start_tor(app, bridges);
        } else if (method == PICK_FETCH) {
            start_fetch(app);
        } else if (!start_builtin(app, method)) {
            continue;
        }
        return TRUE;
    }
    return FALSE;
}

static void connect_selected(App *app, BridgeChoice choice)
{
    if (!app->wanted)
        app->port = app->configured_port;
    update_endpoint(app);
    if (!port_available(app))
        return;
    app->session_mode = choice;
    app->current_mode = choice;
    app->attempt = 0;
    app->misses = 0;
    app->smart_step = 0;
    g_clear_pointer(&app->last_ok, g_free);
    app->restarted_for_health = FALSE;
    app->wanted = TRUE;
    app->want_fresh = choice == PICK_FETCH;
    app->retry_fallback = FALSE;
    app->verify_bridges = FALSE;
    g_clear_pointer(&app->active_bridges, g_free);
    if (choice >= PICK_DIRECT && choice <= PICK_MEEK) {
        if (!start_builtin(app, choice))
            failure(app, "Built-in bridge settings are missing. Reinstall Mostik or update the Tor Expert Bundle.");
        return;
    }
    g_autofree char *bridges = NULL;
    if (choice == PICK_MANUAL || choice == PICK_AUTO) {
        app->manual = choice == PICK_MANUAL;
        bridges = enabled_bridges(app, app->manual);
        if (!bridges) {
            failure(app, "This list has no enabled bridges.");
            return;
        }
    } else if (choice == PICK_DEFAULT) {
        bridges = load_bridges(app);
        if (bridges)
            app->current_mode = app->manual ? PICK_MANUAL : PICK_AUTO;
        else
            app->smart_step = 3;
    }
    app->initial_mode = app->current_mode;
    if (!app->network_available) {
        app->active_bridges = g_steal_pointer(&bridges);
        wait_for_network(app);
    } else if (bridges) {
        start_tor(app, bridges);
    } else {
        start_fetch(app);
    }
}

static void change_source(App *app, BridgeChoice choice)
{
    if (app->phase == STOPPING || app->phase == QR)
        return;
    if (app->tor || app->helper) {
        app->resume_after_stop = TRUE;
        app->next_choice = choice;
        stop(app, FALSE);
    } else {
        clear_timer(app);
        connect_selected(app, choice);
    }
}

static void toggle(GtkButton *button, gpointer data)
{
    (void)button;
    App *app = data;
    if (app->phase == IDLE)
        connect_selected(app, app->mode);
    else
        stop(app, FALSE);
}

static void fetch_clicked(GtkButton *button, gpointer data)
{
    App *app = data;
    if (app->catalog_fetch || app->helper || app->quitting)
        return;
    const char *transport = g_object_get_data(G_OBJECT(button), "transport");
    app->catalog_transport = transport ? transport : "\"webtunnel\"";
    app->catalog_via_tor = FALSE;
    app->catalog_fetch = fetch_process(app, app->catalog_transport, app->catalog_via_tor);
    catalog_notice(app, app->catalog_fetch ? "Fetching bridges from Tor Project…" : "Could not start the helper.");
    if (app->catalog_fetch)
        g_subprocess_communicate_utf8_async(app->catalog_fetch, NULL, NULL, catalog_done, app);
}

static void camera_finished(gpointer data, const char *raw, gboolean cancelled, int status)
{
    App *app = data;
    app->scan = NULL;
    if (app->quitting) {
        quit_if_done(app);
        return;
    }
    update_import_actions(app);
    if (cancelled) {
        import_notice(app, "Scan cancelled");
        return;
    }
    g_autofree char *bridges = bridges_parse(raw);
    if (!bridges) {
        import_notice(app, status == 2 ? "Camera unavailable. Check the device and permissions." :
            "No supported Tor bridge QR code was found in the camera feed.");
        return;
    }
    import_notice(app, import_bridges(app, bridges) ? "Bridges imported from QR code" :
        "Could not save bridges.");
    update_details(app);
    update_bridge_page(app);
}

static void camera_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    App *app = data;
    if (!can_import(app))
        return;
    g_autofree char *helper = find_asset(app, "lib", "mostik-qr" EXE);
    app->scan = camera_scan_start(app->window, helper, app->device, camera_finished, app);
    import_notice(app, app->scan ? "Scanning QR code from camera…" : "Could not start the camera.");
    update_import_actions(app);
}

static void image_selected(GObject *source, GAsyncResult *result, gpointer data)
{
    App *app = data;
    g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);
    g_clear_object(&app->image_dialog);
    if (app->quitting) {
        quit_if_done(app);
        return;
    }
    update_import_actions(app);
    if (!file)
        return;
    g_autofree char *path = g_file_get_path(file);
    if (path)
        start_qr(app, path);
    else
        import_notice(app, "Select a local image file.");
}

static void image_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    App *app = data;
    if (!can_import(app))
        return;
    g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dialog, tr("Image with a QR code"));
    app->image_dialog = g_cancellable_new();
    update_import_actions(app);
    gtk_file_dialog_open(dialog, app->window, app->image_dialog, image_selected, app);
}

static gboolean close_window(GtkWindow *window, gpointer data)
{
    (void)window;
    stop(data, TRUE);
    return TRUE;
}

#ifndef G_OS_WIN32
static gboolean signal_exit(gpointer data)
{
    stop(data, TRUE);
    return G_SOURCE_CONTINUE;
}

#endif

static GtkWidget *button(const char *label, const char *style, gpointer parent,
                         GCallback clicked, App *app)
{
    GtkWidget *result = gtk_button_new_with_label(tr(label));
    gtk_widget_add_css_class(result, style);
    if (GTK_IS_FLOW_BOX(parent))
        gtk_flow_box_append(GTK_FLOW_BOX(parent), result);
    else
        gtk_box_append(GTK_BOX(parent), result);
    if (clicked)
        g_signal_connect(result, "clicked", clicked, app);
    return result;
}

static GtkWidget *label(GtkBox *parent, const char *text, const char *style)
{
    GtkWidget *widget = gtk_label_new(tr(text));
    gtk_label_set_xalign(GTK_LABEL(widget), 0);
    gtk_label_set_wrap(GTK_LABEL(widget), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(widget), PANGO_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(widget, style);
    gtk_box_append(parent, widget);
    return widget;
}

static void save_pasted(GtkButton *button, gpointer data)
{
    App *app = data;
    GtkWindow *window = GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(button)));
    GtkTextBuffer *buffer = g_object_get_data(G_OBJECT(window), "bridges-buffer");
    GtkLabel *status = g_object_get_data(G_OBJECT(window), "validation-label");
    int edit = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(window), "edit-source"));
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(buffer, &start, &end);
    g_autofree char *text = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
    gboolean clear = !*g_strstrip(text) && edit;
    g_autofree char *bridges = clear ? g_strdup("") : bridges_parse(text);
    if (!bridges) {
        gtk_label_set_text(status, tr("Enter valid Tor bridge lines, one per line."));
        return;
    }
    if (edit) {
        g_autofree char *current = edit == 1 ? read_bridges(app->saved, "manual\n") : read_automatic(app);
        const char *original = g_object_get_data(G_OBJECT(window), "original-list");
        if (g_strcmp0(current, original)) {
            gtk_label_set_text(status, tr("The list changed. Reopen the editor to see the latest bridges."));
            return;
        }
    }
    if ((edit && !save_bridges(app, bridges, edit == 1)) || (!edit && !import_bridges(app, bridges))) {
        gtk_label_set_text(status, tr("Could not save bridges. Check storage or remove unused bridges."));
        return;
    }
    if (app->phase == IDLE) {
        g_autofree char *selected = load_bridges(app);
        display(app, IDLE, "Bridge list saved");
    }
    catalog_notice(app, "Bridge list saved. Reconnect to use the changes.");
    gtk_window_destroy(window);
}

static GtkBox *dialog_body(GtkWindow *window)
{
    gtk_widget_add_css_class(GTK_WIDGET(window), "mostik-gui");
    gtk_widget_add_css_class(GTK_WIDGET(window), "detail-window");
    GtkBox *body = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 12));
    gtk_widget_add_css_class(GTK_WIDGET(body), "body");
    gtk_window_set_child(window, GTK_WIDGET(body));
    return body;
}

static GtkTextView *text_panel(GtkBox *parent, gboolean editable)
{
    GtkWidget *scroll = gtk_scrolled_window_new();
    GtkTextView *view = GTK_TEXT_VIEW(gtk_text_view_new());
    gtk_text_view_set_editable(view, editable);
    gtk_text_view_set_cursor_visible(view, editable);
    gtk_text_view_set_wrap_mode(view, GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_monospace(view, TRUE);
    gtk_text_view_set_left_margin(view, 12);
    gtk_text_view_set_right_margin(view, 12);
    gtk_text_view_set_top_margin(view, 10);
    gtk_text_view_set_bottom_margin(view, 10);
    gtk_widget_add_css_class(scroll, "text-panel");
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), GTK_WIDGET(view));
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_box_append(parent, scroll);
    return view;
}

static void paste_clicked(GtkButton *trigger, gpointer data)
{
    App *app = data;
    int edit = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(trigger), "edit-source"));
    const char *title = tr(edit == 1 ? "Edit manual bridges" : edit == 2 ? "Edit fetched bridges" : "Add bridges");
    GtkWindow *window = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(window, title);
    gtk_window_set_default_size(window, 580, 360);
    gtk_window_set_transient_for(window, app->window);
    gtk_window_set_destroy_with_parent(window, TRUE);
    gtk_window_set_modal(window, TRUE);
    GtkBox *body = dialog_body(window);
    label(body, title, "state");
    label(body, edit ? "Edit or remove any line. An empty list clears this source." :
        "Paste bridge lines from Tor Project or another trusted source.", "muted");
    GtkTextView *view = text_panel(body, TRUE);
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(view);
    if (edit) {
        g_autofree char *saved = edit == 1 ? read_bridges(app->saved, "manual\n") : read_automatic(app);
        gtk_text_buffer_set_text(buffer, saved ? saved : "", -1);
        g_object_set_data_full(G_OBJECT(window), "original-list", g_steal_pointer(&saved), g_free);
        GtkTextIter start;
        gtk_text_buffer_get_start_iter(buffer, &start);
        gtk_text_buffer_place_cursor(buffer, &start);
    }
    GtkWidget *validation = label(body, "", "error");
    g_object_set_data(G_OBJECT(window), "bridges-buffer", buffer);
    g_object_set_data(G_OBJECT(window), "validation-label", validation);
    g_object_set_data(G_OBJECT(window), "edit-source", GINT_TO_POINTER(edit));
    GtkBox *actions = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    gtk_box_append(body, GTK_WIDGET(actions));
    GtkWidget *cancel = button("Cancel", "text-action", actions, NULL, app);
    g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(gtk_window_destroy), window);
    button(edit ? "Save bridges" : "Add to manual list", "filled", actions, G_CALLBACK(save_pasted), app);
    gtk_window_set_focus(window, GTK_WIDGET(view));
    gtk_window_present(window);
}

static gboolean pin_log_frame(GtkWidget *widget, GdkFrameClock *clock, gpointer data)
{
    (void)widget;
    (void)clock;
    App *app = data;
    if (++app->log_pin_frames < 2)
        return G_SOURCE_CONTINUE;
    app->log_pin = 0;
    GtkTextMark *tail = gtk_text_buffer_get_mark(app->log_buffer, "tail");
    gtk_text_view_scroll_to_mark(app->log_view, tail, 0, TRUE, 0, 1);
    gtk_adjustment_set_value(app->log_scroll, gtk_adjustment_get_upper(app->log_scroll) -
                             gtk_adjustment_get_page_size(app->log_scroll));
    return G_SOURCE_REMOVE;
}

static void pin_log(App *app)
{
    if (!app->log_pin) {
        app->log_pin_frames = 0;
        app->log_pin = gtk_widget_add_tick_callback(GTK_WIDGET(app->log_view), pin_log_frame, app, NULL);
    }
}

static GtkBox *scroll_page(GtkBox *page)
{
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_box_append(page, scroll);
    GtkBox *body = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 16));
    gtk_widget_add_css_class(GTK_WIDGET(body), "page-content");
    gtk_widget_set_valign(GTK_WIDGET(body), GTK_ALIGN_START);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), GTK_WIDGET(body));
    return body;
}

static void log_to_end(GtkButton *trigger, gpointer data)
{
    (void)trigger;
    pin_log(data);
}

static void log_copy(GtkButton *trigger, gpointer data)
{
    App *app = data;
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(app->log_buffer, &start, &end);
    g_autofree char *text = gtk_text_buffer_get_text(app->log_buffer, &start, &end, FALSE);
    gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(trigger)), text);
}

static void close_logs(GtkButton *trigger, gpointer data)
{
    (void)trigger;
    App *app = data;
    if (app->log_pin) {
        gtk_widget_remove_tick_callback(GTK_WIDGET(app->log_view), app->log_pin);
        app->log_pin = 0;
    }
    gtk_stack_set_visible_child_name(app->pages, "connection");
}

static void logs_clicked(GtkButton *trigger, gpointer data)
{
    App *app = data;
    if (!app->log_page) {
        GtkBox *body = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 12));
        app->log_page = GTK_WIDGET(body);
        gtk_widget_add_css_class(app->log_page, "body");
        GtkBox *header = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
        gtk_box_append(body, GTK_WIDGET(header));
        GtkWidget *back = button("Back", "text-action", header, G_CALLBACK(close_logs), app);
        gtk_widget_set_hexpand(back, FALSE);
        GtkWidget *title = label(header, "Connection log", "state");
        gtk_widget_set_hexpand(title, TRUE);
        app->log_view = text_panel(body, FALSE);
        app->log_buffer = gtk_text_view_get_buffer(app->log_view);
        app->log_scroll = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(app->log_view));
        for (GList *row = app->log.head; row; row = row->next) {
            GtkTextIter end;
            gtk_text_buffer_get_end_iter(app->log_buffer, &end);
            gtk_text_buffer_insert(app->log_buffer, &end, row->data, -1);
        }
        GtkTextIter tail;
        gtk_text_buffer_get_end_iter(app->log_buffer, &tail);
        gtk_text_buffer_create_mark(app->log_buffer, "tail", &tail, FALSE);
        GtkBox *actions = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
        gtk_box_append(body, GTK_WIDGET(actions));
        gtk_widget_set_halign(GTK_WIDGET(actions), GTK_ALIGN_END);
        button("Jump to latest", "text-action", actions, G_CALLBACK(log_to_end), app);
        button("Copy", "filled", actions, G_CALLBACK(log_copy), app);
        gtk_stack_add_named(app->pages, app->log_page, "log");
    }
    gtk_stack_set_visible_child_name(app->pages, "log");
    log_to_end(trigger, app);
}

typedef struct {
    char *line;
    GtkLabel *status;
    GtkCheckButton *check;
    gboolean manual;
    gulong handler;
} BridgeRow;

static void bridge_row_free(gpointer data)
{
    BridgeRow *row = data;
    g_free(row->line);
    g_free(row);
}

static void bridge_toggled(GtkCheckButton *check, gpointer data)
{
    App *app = data;
    BridgeRow *row = g_object_get_data(G_OBJECT(check), "bridge-row");
    g_autofree char *key = bridge_key(row->line);
    const char *group = row->manual ? "manual" : "fetched";
    gboolean enabled = gtk_check_button_get_active(check);
    if (enabled)
        g_key_file_remove_key(app->disabled, group, key, NULL);
    else
        g_key_file_set_boolean(app->disabled, group, key, TRUE);
    if (write_keyfile(app->disabled, app->disabled_path)) {
        catalog_notice(app, "Bridge list saved. Reconnect to use the changes.");
        return;
    }
    if (enabled)
        g_key_file_set_boolean(app->disabled, group, key, TRUE);
    else
        g_key_file_remove_key(app->disabled, group, key, NULL);
    g_signal_handler_block(check, row->handler);
    gtk_check_button_set_active(check, !enabled);
    g_signal_handler_unblock(check, row->handler);
    catalog_notice(app, "Could not save bridges.");
}

static void remove_bridge(GtkButton *button, gpointer data)
{
    App *app = data;
    BridgeRow *row = g_object_get_data(G_OBJECT(button), "bridge-row");
    g_autofree char *saved = row->manual ? read_bridges(app->saved, "manual\n") : read_automatic(app);
    if (!saved)
        return;
    g_auto(GStrv) lines = g_strsplit(saved, "\n", -1);
    g_autoptr(GString) remaining = g_string_new(NULL);
    for (guint i = 0; lines[i] && *lines[i]; i++)
        if (strcmp(lines[i], row->line))
            g_string_append_printf(remaining, "%s\n", lines[i]);
    if (save_bridges(app, remaining->str, row->manual))
        catalog_notice(app, "Bridge removed. Reconnect to use the changes.");
    else
        catalog_notice(app, "Could not save bridges.");
}

static void pick_source_clicked(GtkButton *button, gpointer data);

static void append_bridge_rows(App *app, GtkBox *list, const char *title, const char *bridges, gboolean manual)
{
    GtkBox *header = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 4));
    gtk_widget_add_css_class(GTK_WIDGET(header), "list-header");
    gtk_box_append(list, GTK_WIDGET(header));
    label(header, title, "section");
    GtkBox *actions = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4));
    gtk_box_append(header, GTK_WIDGET(actions));
    GtkWidget *use = button(manual ? "Use manual bridges" : "Use fetched bridges", "tonal",
        actions, G_CALLBACK(pick_source_clicked), app);
    g_object_set_data(G_OBJECT(use), "bridge-choice", GINT_TO_POINTER(manual ? PICK_MANUAL : PICK_AUTO));
    GtkWidget *edit = button(manual ? "Edit manual list" : "Edit fetched list", "text-action",
        actions, G_CALLBACK(paste_clicked), app);
    g_object_set_data(G_OBJECT(edit), "edit-source", GINT_TO_POINTER(manual ? 1 : 2));
    if (manual)
        app->pick_manual = use;
    else
        app->pick_auto = use;
    if (!bridges) {
        label(header, "No saved bridges", "muted");
        return;
    }
    g_auto(GStrv) lines = g_strsplit(bridges, "\n", -1);
    for (guint i = 0; lines[i] && *lines[i]; i++) {
        g_auto(GStrv) fields = g_strsplit(lines[i], " ", 4);
        const char *address = fields[1];
        const char *transport = fields[0];
        if (!fields[2]) {
            address = fields[0];
            transport = tr("Plain Tor bridge");
        } else if (g_str_has_prefix(fields[3] ? fields[3] : "", "url=")) {
            g_autofree char *url = g_strdup(fields[3] + 4);
            char *space = strchr(url, ' ');
            if (space)
                *space = '\0';
            g_autoptr(GUri) uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
            if (uri && g_uri_get_host(uri)) {
                g_free(fields[1]);
                fields[1] = g_strdup(g_uri_get_host(uri));
                address = fields[1];
            }
        }
        g_autofree char *name = g_strdup_printf("%s · %s", transport, address);
        GtkBox *item = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
        gtk_widget_add_css_class(GTK_WIDGET(item), "bridge-row");
        gtk_box_append(list, GTK_WIDGET(item));
        GtkWidget *check = gtk_check_button_new();
        gtk_widget_set_valign(check, GTK_ALIGN_CENTER);
        gtk_accessible_update_property(GTK_ACCESSIBLE(check), GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
        gtk_check_button_set_active(GTK_CHECK_BUTTON(check), bridge_enabled(app, lines[i], manual));
        gtk_box_append(item, check);
        GtkBox *text = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 2));
        gtk_widget_set_hexpand(GTK_WIDGET(text), TRUE);
        gtk_widget_set_valign(GTK_WIDGET(text), GTK_ALIGN_CENTER);
        gtk_box_append(item, GTK_WIDGET(text));
        GtkWidget *caption = label(text, name, "bridge-name");
        gtk_label_set_text(GTK_LABEL(caption), name);
        gtk_label_set_wrap_mode(GTK_LABEL(caption), PANGO_WRAP_WORD_CHAR);
        BridgeRow *row = g_new0(BridgeRow, 1);
        row->line = g_strdup(lines[i]);
        row->manual = manual;
        row->check = GTK_CHECK_BUTTON(check);
        row->status = GTK_LABEL(label(text, "", "bridge-status"));
        g_object_set_data_full(G_OBJECT(item), "bridge-row", row, bridge_row_free);
        g_object_set_data(G_OBJECT(check), "bridge-row", row);
        row->handler = g_signal_connect(check, "toggled", G_CALLBACK(bridge_toggled), app);
        GtkWidget *remove = gtk_button_new_from_icon_name("edit-delete-symbolic");
        g_autofree char *remove_label = g_strdup_printf(tr("Remove bridge: %s"), name);
        gtk_accessible_update_property(GTK_ACCESSIBLE(remove), GTK_ACCESSIBLE_PROPERTY_LABEL, remove_label, -1);
        gtk_widget_set_tooltip_text(remove, tr("Remove bridge"));
        gtk_widget_add_css_class(remove, "bridge-remove");
        gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
        gtk_box_append(item, remove);
        g_object_set_data(G_OBJECT(remove), "bridge-row", row);
        g_signal_connect(remove, "clicked", G_CALLBACK(remove_bridge), app);
    }
}

static void update_bridge_page(App *app)
{
    if (!app->bridge_text || !gtk_widget_get_mapped(app->bridge_page))
        return;
    g_autofree char *manual = enabled_bridges(app, TRUE);
    g_autofree char *automatic = enabled_bridges(app, FALSE);
    gboolean available = app->phase != STOPPING && app->phase != QR;
    if (app->catalog_dirty) {
        GtkWidget *row;
        while ((row = gtk_widget_get_first_child(app->bridge_rows)))
            gtk_box_remove(GTK_BOX(app->bridge_rows), row);
        g_autofree char *all_manual = read_bridges(app->saved, "manual\n");
        g_autofree char *all_auto = read_automatic(app);
        append_bridge_rows(app, GTK_BOX(app->bridge_rows), "Manual bridges", all_manual, TRUE);
        append_bridge_rows(app, GTK_BOX(app->bridge_rows), "Fetched bridges", all_auto, FALSE);
        app->catalog_dirty = FALSE;
    }
    gtk_widget_set_sensitive(app->pick_manual, available && manual);
    gtk_widget_set_sensitive(app->pick_auto, available && automatic);
    g_autofree char *state = app->tor ?
        g_strdup_printf(tr("Current: %s"), tr(mode_labels[app->current_mode])) :
        g_strdup_printf(tr("Next connection: %s"), tr(mode_labels[app->mode]));
    gtk_label_set_text(GTK_LABEL(app->bridge_text), state);
    g_auto(GStrv) active = g_strsplit(app->active_bridges ? app->active_bridges : "", "\n", -1);
    for (GtkWidget *child = gtk_widget_get_first_child(app->bridge_rows); child; child = gtk_widget_get_next_sibling(child)) {
        BridgeRow *row = g_object_get_data(G_OBJECT(child), "bridge-row");
        if (!row)
            continue;
        const char *description = "No observations yet";
        g_auto(GStrv) fields = g_strsplit(row->line, " ", 4);
        const char *id = fields[2] ? fields[2] : fields[1];
        g_autofree char *fingerprint = g_ascii_strup(id, -1);
        gboolean in_use = app->tor && g_strv_contains((const char *const *)active, row->line);
        BridgeStatus status = in_use && app->bridge_status ?
            GPOINTER_TO_INT(g_hash_table_lookup(app->bridge_status, fingerprint)) : BRIDGE_UNKNOWN;
        if (!gtk_check_button_get_active(row->check))
            description = in_use ? "Disabled for the next connection" : "Disabled";
        else if (status == BRIDGE_CIRCUIT)
            description = "Used by a built Tor circuit";
        else if (status == BRIDGE_REACHABLE)
            description = "Tor reached this bridge";
        else if (status == BRIDGE_DOWN)
            description = "Tor marked this bridge unavailable";
        else if (g_hash_table_contains(app->bridge_success, fingerprint))
            description = "Used earlier in this session";
        gtk_label_set_text(row->status, tr(description));
    }
}

static void pick_source_clicked(GtkButton *button, gpointer data)
{
    App *app = data;
    BridgeChoice choice = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "bridge-choice"));
    sync_mode_selection(app, choice);
    gtk_stack_set_visible_child_name(app->pages, "connection");
    change_source(app, choice);
}

static void update_catalog_actions(App *app)
{
    gboolean can_fetch = !app->catalog_fetch && !app->helper && app->phase != STOPPING && app->phase != QR;
    if (app->fetch)
        gtk_widget_set_sensitive(app->fetch, can_fetch);

    if (!app->catalog_status)
        return;
    gtk_label_set_text(GTK_LABEL(app->catalog_status), tr(app->catalog_message ? app->catalog_message : ""));
    gtk_widget_set_sensitive(app->pick_fetch, can_fetch);
}

static void fetch_from_list(GtkButton *trigger, gpointer data)
{
    App *app = data;
    GtkDropDown *transports = g_object_get_data(G_OBJECT(trigger), "fetch-transport");
    const char *const requests[] = { "\"webtunnel\"", "\"obfs4\"", "\"snowflake\"", "\"meek\"" };
    guint index = gtk_drop_down_get_selected(transports);
    if (index >= G_N_ELEMENTS(requests))
        return;
    g_object_set_data(G_OBJECT(trigger), "transport", (gpointer)requests[index]);
    fetch_clicked(trigger, app);
}

static void open_bridge_sources(GtkButton *trigger, gpointer data)
{
    App *app = data;
    const char *uri = g_object_get_data(G_OBJECT(trigger), "bridge-source-url");
    g_autoptr(GtkUriLauncher) launcher = gtk_uri_launcher_new(uri);
    gtk_uri_launcher_launch(launcher, app->window, NULL, NULL, NULL);
}

static void bridges_clicked(GtkButton *trigger, gpointer data)
{
    (void)trigger;
    App *app = data;
    if (!app->bridge_page) {
        GtkBox *page = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
        app->bridge_page = GTK_WIDGET(page);
        GtkBox *heading = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
        gtk_widget_add_css_class(GTK_WIDGET(heading), "top-bar");
        gtk_box_append(page, GTK_WIDGET(heading));
        button("Back", "text-action", heading, G_CALLBACK(close_logs), app);
        label(heading, "Bridge management", "state");

        GtkBox *body = scroll_page(page);
#ifdef G_OS_WIN32
        build_method_picker(app, body);
        gtk_box_append(body, build_import_menu(app));
        app->import_status = label(body, "", "muted");
        update_import_actions(app);
#endif
        app->bridge_text = label(body, "", "muted");
        GtkBox *tools = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 6));
        gtk_widget_add_css_class(GTK_WIDGET(tools), "connection");
        gtk_box_append(body, GTK_WIDGET(tools));
        GtkBox *fetch = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
        gtk_box_append(tools, GTK_WIDGET(fetch));
        const char *const options[] = { "WebTunnel", "obfs4", "Snowflake", "Meek", NULL };
        GtkWidget *transport = gtk_drop_down_new_from_strings(options);
        gtk_accessible_update_property(GTK_ACCESSIBLE(transport), GTK_ACCESSIBLE_PROPERTY_LABEL, tr("Bridge transport"), -1);
        gtk_widget_set_hexpand(transport, TRUE);
        gtk_box_append(fetch, transport);
        app->pick_fetch = button("Fetch more", "filled", fetch, G_CALLBACK(fetch_from_list), app);
        g_object_set_data(G_OBJECT(app->pick_fetch), "fetch-transport", transport);
        app->catalog_status = label(tools, "", "muted");
        GtkBox *sources = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4));
        gtk_box_append(tools, GTK_WIDGET(sources));
        GtkWidget *website = button("Tor Project", "text-action", sources, G_CALLBACK(open_bridge_sources), app);
        g_object_set_data(G_OBJECT(website), "bridge-source-url", "https://bridges.torproject.org/");
        GtkWidget *telegram = button("Telegram bot", "text-action", sources, G_CALLBACK(open_bridge_sources), app);
        g_object_set_data(G_OBJECT(telegram), "bridge-source-url", "https://t.me/GetBridgesBot");

        GtkBox *list = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
        gtk_widget_add_css_class(GTK_WIDGET(list), "bridge-list");
        gtk_box_append(body, GTK_WIDGET(list));
        app->bridge_rows = GTK_WIDGET(list);
        app->catalog_dirty = TRUE;
        g_signal_connect_swapped(app->bridge_page, "map", G_CALLBACK(update_bridge_page), app);
        gtk_stack_add_named(app->pages, app->bridge_page, "bridges");
    }
    gtk_stack_set_visible_child_name(app->pages, "bridges");
#ifdef G_OS_WIN32
    sync_connection_widgets(app);
#else
    update_catalog_actions(app);
    update_bridge_page(app);
#endif
    if (app->phase == ONLINE)
        control_refresh(app, FALSE);
}

static void sync_mode_selection(App *app, BridgeChoice choice)
{
    if (choice == app->mode)
        return;
    g_key_file_set_string(app->settings, "Settings", "method", mode_ids[choice]);
    if (write_keyfile(app->settings, app->settings_path)) {
        app->mode = choice;
        update_details(app);
    } else {
        g_key_file_set_string(app->settings, "Settings", "method", mode_ids[app->mode]);
        if (app->phase == IDLE)
            display(app, IDLE, "Could not save settings.");
        else
            add_log(app, "Application", "Could not save settings.");
    }
    if (app->mode_picker) {
        app->saving_mode = TRUE;
        gtk_drop_down_set_selected(GTK_DROP_DOWN(app->mode_picker), app->mode);
        app->saving_mode = FALSE;
    }
}

static void mode_changed(GObject *picker, GParamSpec *param, gpointer data)
{
    (void)param;
    App *app = data;
    guint choice = gtk_drop_down_get_selected(GTK_DROP_DOWN(picker));
    if (!app->saving_mode && choice < PICK_FETCH)
        sync_mode_selection(app, choice);
}

#ifndef G_OS_WIN32
static void main_fetch_clicked(GtkButton *button, gpointer data)
{
    bridges_clicked(button, data);
    fetch_clicked(button, data);
}
#endif

static void build_method_picker(App *app, GtkBox *parent)
{
    GtkBox *method = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 4));
    gtk_box_append(parent, GTK_WIDGET(method));
    GtkWidget *method_label = label(method, "Connection method", "section");
    const char *names[G_N_ELEMENTS(mode_labels)];
    for (guint i = 0; i < G_N_ELEMENTS(names); i++)
        names[i] = mode_labels[i] ? tr(mode_labels[i]) : NULL;
    app->mode_picker = gtk_drop_down_new_from_strings(names);
    gtk_widget_set_hexpand(app->mode_picker, TRUE);
    gtk_drop_down_set_selected(GTK_DROP_DOWN(app->mode_picker), app->mode);
    gtk_accessible_update_relation(GTK_ACCESSIBLE(app->mode_picker), GTK_ACCESSIBLE_RELATION_LABELLED_BY,
        method_label, NULL, -1);
    app->method_stack = gtk_stack_new();
    gtk_stack_add_named(GTK_STACK(app->method_stack), app->mode_picker, "choice");
    app->active_method = gtk_label_new(NULL);
    gtk_widget_add_css_class(app->active_method, "active-method");
    gtk_label_set_xalign(GTK_LABEL(app->active_method), 0);
    gtk_label_set_ellipsize(GTK_LABEL(app->active_method), PANGO_ELLIPSIZE_END);
    gtk_stack_add_named(GTK_STACK(app->method_stack), app->active_method, "active");
    gtk_box_append(method, app->method_stack);
    g_signal_connect(app->mode_picker, "notify::selected", G_CALLBACK(mode_changed), app);
}

static GtkWidget *build_import_menu(App *app)
{
    GtkWidget *imports = gtk_menu_button_new();
    gtk_widget_add_css_class(imports, "import-trigger");
    gtk_menu_button_set_label(GTK_MENU_BUTTON(imports), tr("Import"));
    gtk_menu_button_set_always_show_arrow(GTK_MENU_BUTTON(imports), TRUE);
    GtkWidget *popover = gtk_popover_new();
    GtkBox *sources = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 2));
    gtk_widget_add_css_class(GTK_WIDGET(sources), "import-menu");
    gtk_popover_set_child(GTK_POPOVER(popover), GTK_WIDGET(sources));
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(imports), popover);
    app->paste = button("Add bridge lines", "text-action", sources, G_CALLBACK(paste_clicked), app);
    app->image = button("QR from image", "text-action", sources, G_CALLBACK(image_clicked), app);
    app->camera = button("QR from camera", "text-action", sources, G_CALLBACK(camera_clicked), app);
    g_signal_connect_swapped(app->paste, "clicked", G_CALLBACK(gtk_popover_popdown), popover);
    g_signal_connect_swapped(app->image, "clicked", G_CALLBACK(gtk_popover_popdown), popover);
    g_signal_connect_swapped(app->camera, "clicked", G_CALLBACK(gtk_popover_popdown), popover);
    return imports;
}

#ifdef G_OS_WIN32
static void copy_proxy_address(GtkButton *trigger, gpointer data)
{
    App *app = data;
    g_autofree char *address = g_strdup_printf("127.0.0.1:%d", app->port);
    gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(trigger)), address);
}
#endif

static void build_window_content(App *app)
{
    app->log_page = app->bridge_page = app->bridge_text = app->catalog_status = NULL;
    app->log_buffer = NULL;
    app->log_view = NULL;
    app->log_scroll = NULL;
    app->log_pin = 0;
    app->method_stack = app->mode_picker = app->active_method = NULL;
    app->image = app->camera = app->paste = app->import_status = NULL;
    GtkBox *page = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
    app->pages = GTK_STACK(gtk_stack_new());
    gtk_stack_set_hhomogeneous(app->pages, FALSE);
    gtk_stack_set_vhomogeneous(app->pages, FALSE);
    gtk_stack_add_named(app->pages, GTK_WIDGET(page), "connection");
    gtk_window_set_child(app->window, GTK_WIDGET(app->pages));
#ifndef G_OS_WIN32
    GtkBox *heading = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    gtk_widget_add_css_class(GTK_WIDGET(heading), "top-bar");
    gtk_box_append(page, GTK_WIDGET(heading));
    GtkWidget *title = label(heading, "Mostik", "headline");
    gtk_widget_set_hexpand(title, TRUE);
    app->settings_button = button("Settings", "text-action", heading, G_CALLBACK(settings_clicked), app);
    gtk_widget_set_hexpand(app->settings_button, FALSE);
    GtkWidget *logs = button("Log", "text-action", heading, G_CALLBACK(logs_clicked), app);
    gtk_widget_set_hexpand(logs, FALSE);
#endif
    GtkBox *body = scroll_page(page);
    GtkBox *card = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 10));
    gtk_widget_add_css_class(GTK_WIDGET(card), "connection");
    gtk_box_append(body, GTK_WIDGET(card));
    app->status = label(card, "Disconnected", "state");
    g_autofree char *endpoint = g_strdup_printf("SOCKS5  ·  127.0.0.1:%d", app->port);
#ifdef G_OS_WIN32
    GtkBox *proxy = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    gtk_box_append(card, GTK_WIDGET(proxy));
    app->endpoint = label(proxy, endpoint, "endpoint");
    gtk_widget_set_hexpand(app->endpoint, TRUE);
    button("Copy address", "flat", proxy, G_CALLBACK(copy_proxy_address), app);
#else
    app->endpoint = label(card, endpoint, "endpoint");
    app->monitor = label(card, "", "muted");
    gtk_label_set_wrap(GTK_LABEL(app->monitor), FALSE);
    gtk_label_set_ellipsize(GTK_LABEL(app->monitor), PANGO_ELLIPSIZE_END);
    g_object_bind_property(app->monitor, "label", app->monitor, "tooltip-text", G_BINDING_SYNC_CREATE);
#endif
    gtk_label_set_selectable(GTK_LABEL(app->endpoint), TRUE);
#ifndef G_OS_WIN32
    gtk_label_set_wrap(GTK_LABEL(app->status), FALSE);
    gtk_label_set_ellipsize(GTK_LABEL(app->status), PANGO_ELLIPSIZE_END);
    g_object_bind_property(app->status, "label", app->status, "tooltip-text", G_BINDING_SYNC_CREATE);
#endif
    app->progress = gtk_progress_bar_new();
    gtk_box_append(card, app->progress);
#ifndef G_OS_WIN32
    build_method_picker(app, card);
#endif
#ifdef G_OS_WIN32
    app->toggle = button("Connect", "suggested-action", card, G_CALLBACK(toggle), app);
    button("Open through Mostik", "flat", card, G_CALLBACK(windows_client_clicked), app);
    GtkWidget *actions = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(actions), GTK_SELECTION_NONE);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(actions), 4);
    gtk_box_append(body, actions);
    button("Bridges", "flat", actions, G_CALLBACK(bridges_clicked), app);
    button("Settings", "flat", actions, G_CALLBACK(settings_clicked), app);
    button("Log", "flat", actions, G_CALLBACK(logs_clicked), app);
#else
    app->toggle = button("Connect", "filled", card, G_CALLBACK(toggle), app);
    gtk_widget_set_halign(app->toggle, GTK_ALIGN_END);
    gtk_widget_add_css_class(app->toggle, "connection-toggle");

    GtkBox *bridges = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 8));
    gtk_widget_add_css_class(GTK_WIDGET(bridges), "connection");
    gtk_box_append(body, GTK_WIDGET(bridges));
    label(bridges, "Bridges", "section");
    app->details = label(bridges, "", "muted");
    GtkWidget *actions = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(actions), GTK_SELECTION_NONE);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(actions), 4);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(actions), 4);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(actions), 3);
    gtk_box_append(bridges, actions);
    button("Manage bridges", "tonal", actions, G_CALLBACK(bridges_clicked), app);
    app->fetch = button("Fetch bridges", "outlined", actions, G_CALLBACK(main_fetch_clicked), app);
    if (app->phase == IDLE) {
        g_autofree char *saved = load_bridges(app);
    }

    gtk_flow_box_append(GTK_FLOW_BOX(actions), build_import_menu(app));
    app->import_status = label(bridges, "", "muted");
#endif
    sync_connection_widgets(app);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->progress), app->percent / 100.0);
    gtk_window_set_focus(app->window, app->toggle);
}



static void activate(GtkApplication *gui, gpointer data)
{
    App *app = data;
    if (app->window) {
        gtk_window_present(app->window);
        return;
    }
    app->window = GTK_WINDOW(gtk_application_window_new(gui));
    gtk_window_set_title(app->window, "Mostik");
#ifdef G_OS_WIN32
    gtk_window_set_default_size(app->window, 440, 280);
#else
    gtk_window_set_default_size(app->window, 580, 600);
#endif
    gtk_widget_add_css_class(GTK_WIDGET(app->window), "mostik-gui");
    g_signal_connect(app->window, "close-request", G_CALLBACK(close_window), app);
    g_autoptr(GtkCssProvider) css = gtk_css_provider_new();
#ifdef G_OS_WIN32
    gtk_css_provider_load_from_string(css,
        ".mostik-gui .body, .mostik-gui .page-content, .mostik-gui .top-bar { padding: 14px; }"
        ".mostik-gui .state { font-size: 1.2em; font-weight: bold; }"
        ".mostik-gui .endpoint { font-family: monospace; }"
        ".mostik-gui .bridge-row, .mostik-gui .list-header { padding: 4px 0; }"
        ".mostik-gui .error { color: @error_color; }");
#else
    g_autofree char *css_path = find_asset(app, "share", "style.css");
    gtk_css_provider_load_from_path(css, css_path);
#endif
    gtk_style_context_add_provider_for_display(gtk_widget_get_display(GTK_WIDGET(app->window)),
        GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_USER + 1);

    app->status_message = g_strdup("Disconnected");
    build_window_content(app);
    set_monitor(app, "SOCKS5 check paused");
    gtk_window_present(app->window);
    if (app->qr_file) {
#ifdef G_OS_WIN32
        bridges_clicked(NULL, app);
#endif
        start_qr(app, app->qr_file);
    } else if (app->autoconnect) {
        connect_selected(app, app->mode);
    }
}

static gboolean country_valid(const char *country)
{
    return country && strlen(country) == 2 && g_ascii_islower(country[0]) && g_ascii_islower(country[1]);
}

#ifdef G_OS_WIN32
static void launch_pending_client(App *app)
{
    if (!app->pending_client || !app->usable)
        return;
    g_autofree char *client = g_steal_pointer(&app->pending_client);
    g_autofree char *pattern = g_steal_pointer(&app->pending_proxy_template);
    g_autofree char *port = g_strdup_printf("%d", app->port);
    g_auto(GStrv) parts = g_strsplit(pattern, "{port}", -1);
    g_autofree char *proxy = g_strjoinv(port, parts);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
    g_autofree char *directory = g_path_get_dirname(client);
    g_subprocess_launcher_set_cwd(launcher, directory);
    g_autoptr(GSubprocess) child = g_subprocess_launcher_spawn(launcher, &error, client, proxy, NULL);
    if (!child)
        add_log(app, "Application", "Could not open the selected client.");
}

static const char default_client_proxy[] = "--proxy-server=socks5://127.0.0.1:{port}";

static void request_client(App *app, const char *path, const char *proxy_template)
{
    if (app->quitting || app->phase == STOPPING)
        return;
    g_free(app->pending_client);
    app->pending_client = g_strdup(path);
    g_free(app->pending_proxy_template);
    app->pending_proxy_template = g_strdup(proxy_template);
    if (app->phase == IDLE)
        connect_selected(app, app->mode);
    else if (app->phase == ONLINE) {
        if (app->usable)
            launch_pending_client(app);
        else
            check_health(app);
    }
}

static char *discord_windows_path(void)
{
    g_autofree char *root = g_build_filename(g_get_user_data_dir(), "Discord", NULL);
    g_autoptr(GDir) versions = g_dir_open(root, 0, NULL);
    if (!versions)
        return NULL;
    guint64 newest = 0;
    char *found = NULL;
    const char *entry;
    while ((entry = g_dir_read_name(versions))) {
        unsigned major, minor, patch;
        char tail;
        if (sscanf(entry, "app-%u.%u.%u%c", &major, &minor, &patch, &tail) != 3 ||
            major > 65535 || minor > 65535 || patch > 65535)
            continue;
        guint64 version = ((guint64)major << 32) | ((guint64)minor << 16) | patch;
        g_autofree char *path = g_build_filename(root, entry, "Discord.exe", NULL);
        if (version >= newest && g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
            newest = version;
            g_free(found);
            found = g_steal_pointer(&path);
        }
    }
    return found;
}

static void native_client_clicked(GtkButton *button, gpointer data)
{
    App *app = data;
    const char *path = g_object_get_data(G_OBJECT(button), "client-path");
    request_client(app, path, default_client_proxy);
    GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(button));
    gtk_window_destroy(GTK_WINDOW(root));
}

static void other_client_clicked(GtkButton *button, gpointer data)
{
    GtkWidget *entry = g_object_get_data(G_OBJECT(button), "client-entry");
    const char *path = gtk_editable_get_text(GTK_EDITABLE(entry));
    if (!g_path_is_absolute(path) || !g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
        gtk_widget_add_css_class(entry, "error");
        return;
    }
    GtkWidget *proxy_entry = g_object_get_data(G_OBJECT(button), "client-proxy");
    const char *proxy = gtk_editable_get_text(GTK_EDITABLE(proxy_entry));
    if (!strstr(proxy, "{port}")) {
        gtk_widget_add_css_class(proxy_entry, "error");
        return;
    }
    App *app = data;
    g_key_file_set_string(app->settings, "Windows", "client-path", path);
    g_key_file_set_string(app->settings, "Windows", "client-proxy", proxy);
    write_keyfile(app->settings, app->settings_path);
    request_client(app, path, proxy);
    GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(button));
    gtk_window_destroy(GTK_WINDOW(root));
}

static void detected_client_button(GtkBox *box, App *app, const char *name, char *path)
{
    if (!path)
        return;
    GtkWidget *item = button(name, "outlined", box, G_CALLBACK(native_client_clicked), app);
    g_object_set_data_full(G_OBJECT(item), "client-path", path, g_free);
}

static void windows_client_clicked(GtkButton *source, gpointer data)
{
    (void)source;
    App *app = data;
    GtkWindow *window = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(window, tr("Open through Mostik"));
    gtk_window_set_default_size(window, 440, -1);
    gtk_window_set_transient_for(window, app->window);
    gtk_window_set_destroy_with_parent(window, TRUE);
    gtk_window_set_modal(window, TRUE);
    gtk_widget_add_css_class(GTK_WIDGET(window), "mostik-gui");
    GtkBox *body = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 10));
    gtk_widget_add_css_class(GTK_WIDGET(body), "body");
    gtk_window_set_child(window, GTK_WIDGET(body));
    detected_client_button(body, app, "Discord Stable", discord_windows_path());
    char *vesktop = g_build_filename(g_get_user_data_dir(), "Programs", "Vesktop", "Vesktop.exe", NULL);
    if (g_file_test(vesktop, G_FILE_TEST_IS_REGULAR))
        detected_client_button(body, app, "Vesktop", vesktop);
    else
        g_free(vesktop);
    label(body, "Executable path for another client", "section");
    GtkWidget *entry = gtk_entry_new();
    gtk_box_append(body, entry);
    g_autofree char *saved = g_key_file_get_string(app->settings, "Windows", "client-path", NULL);
    if (saved)
        gtk_editable_set_text(GTK_EDITABLE(entry), saved);
    label(body, "Proxy argument with {port}", "section");
    GtkWidget *proxy = gtk_entry_new();
    gtk_box_append(body, proxy);
    g_autofree char *pattern = g_key_file_get_string(app->settings, "Windows", "client-proxy", NULL);
    gtk_editable_set_text(GTK_EDITABLE(proxy), pattern ? pattern : default_client_proxy);
    GtkWidget *open = button("Open", "filled", body, G_CALLBACK(other_client_clicked), app);
    g_object_set_data(G_OBJECT(open), "client-proxy", proxy);
    g_object_set_data(G_OBJECT(open), "client-entry", entry);
    gtk_window_present(window);
}
#endif

#ifndef G_OS_WIN32
static void connection_method(GDBusConnection *bus, const char *sender, const char *path,
                              const char *interface, const char *method, GVariant *parameters,
                              GDBusMethodInvocation *invocation, gpointer data)
{
    (void)bus;
    (void)sender;
    (void)path;
    (void)interface;
    (void)parameters;
    App *app = data;
    if (g_str_equal(method, "Connect") && !app->quitting && app->phase == IDLE)
        connect_selected(app, app->mode);
    int port = app->phase == ONLINE ? app->port : app->phase == IDLE ? -1 : 0;
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(i)", port));
}

static guint register_connection(App *app, GDBusConnection *bus, guint *object)
{
    if (!bus)
        return 0;
    static const GDBusInterfaceVTable methods = { .method_call = connection_method };
    g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(
        "<node><interface name='io.github.balsammist.Mostik.Connection'>"
        "<method name='Connect'><arg type='i' direction='out'/></method>"
        "<method name='GetPort'><arg type='i' direction='out'/></method>"
        "</interface></node>", NULL);
    *object = g_dbus_connection_register_object(bus, "/io/github/balsammist/Mostik/Connection",
                                                node->interfaces[0], &methods, app, NULL, NULL);
    if (!*object)
        return 0;
    g_autofree char *name = discord_bus_name(app->state);
    return g_bus_own_name_on_connection(bus, name, G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);
}

typedef struct {
    App *app;
    GtkBox *rows;
    GtkLabel *status;
} DiscordSettings;

static void discord_settings_refresh(DiscordSettings *settings);

static void discord_settings_action(GtkButton *button, gpointer data)
{
    DiscordSettings *settings = data;
    App *app = settings->app;
    DiscordClient *client = g_object_get_data(G_OBJECT(button), "discord-client");
    gboolean install = !client->installed;
    g_autoptr(GError) error = NULL;
    gtk_widget_set_visible(GTK_WIDGET(settings->status), TRUE);
    if (!discord_set_installed(client, app->state, app->self, install, &error)) {
        gtk_label_set_text(settings->status, error->message);
        return;
    }
    discord_settings_refresh(settings);
    gtk_label_set_text(settings->status, tr(install ?
        "Integration installed. Open Discord from its usual launcher." : "Discord integration removed."));
}

static void discord_settings_refresh(DiscordSettings *settings)
{
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(GTK_WIDGET(settings->rows))))
        gtk_box_remove(settings->rows, child);
    g_autoptr(GPtrArray) clients = discord_detect(settings->app->state);
    g_autofree char *library = find_asset(settings->app, "lib", "libdiscordbypass.so");
    gboolean available = g_file_test(library, G_FILE_TEST_IS_REGULAR);
    if (!available)
        label(settings->rows, "Discord integration component is missing.", "muted");
    if (!clients->len)
        label(settings->rows, "No supported native Discord client found.", "muted");
    for (guint i = 0; i < clients->len; i++) {
        DiscordClient *client = g_ptr_array_index(clients, i);
        if (!client->installed && !available)
            continue;
        GtkBox *row = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
        gtk_box_append(settings->rows, GTK_WIDGET(row));
        GtkWidget *name = label(row, client->name, "section");
        gtk_widget_set_hexpand(name, TRUE);
        GtkWidget *action = button(client->installed ? "Remove integration" : "Install integration",
                                   "outlined", row, NULL, settings->app);
        g_object_set_data(G_OBJECT(action), "discord-client", client);
        g_signal_connect(action, "clicked", G_CALLBACK(discord_settings_action), settings);
    }
    g_object_set_data_full(G_OBJECT(settings->rows), "discord-clients",
                           g_steal_pointer(&clients), (GDestroyNotify)g_ptr_array_unref);
}

#endif

typedef struct {
    GtkDropDown *language;
    GtkSpinButton *port;
    GtkEntry *country;
    GtkSwitch *autoconnect;
    GtkLabel *status;
} SettingsForm;

static void save_settings(GtkButton *button, gpointer data)
{
    App *app = data;
    GtkWindow *window = GTK_WINDOW(gtk_widget_get_root(GTK_WIDGET(button)));
    SettingsForm *form = g_object_get_data(G_OBJECT(window), "settings-form");
    int port = app->configured_port;
    if (!app->port_override) {
        const char *number = gtk_editable_get_text(GTK_EDITABLE(form->port));
        guint64 value = 0;
        if (!g_ascii_string_to_unsigned(number, 10, 1, 65535, &value, NULL)) {
            gtk_label_set_text(form->status, tr("Enter a port between 1 and 65535."));
            return;
        }
        port = value;
    }
    g_autofree char *country = g_ascii_strdown(gtk_editable_get_text(GTK_EDITABLE(form->country)), -1);
    if (!country_valid(country)) {
        gtk_label_set_text(form->status, tr("Enter a two-letter country code."));
        return;
    }
    gboolean russian = gtk_drop_down_get_selected(form->language) == 1;
    gboolean autoconnect = gtk_switch_get_active(form->autoconnect);
    gboolean language_changed = russian != is_russian();
    g_autoptr(GKeyFile) settings = g_key_file_new();
    gsize settings_size;
    g_autofree char *previous_settings = g_key_file_to_data(app->settings, &settings_size, NULL);
    g_key_file_load_from_data(settings, previous_settings, settings_size, G_KEY_FILE_KEEP_COMMENTS, NULL);
    g_key_file_set_string(settings, "Settings", "method", mode_ids[app->mode]);
    g_key_file_set_string(settings, "Settings", "language", russian ? "ru" : "en");
    g_key_file_set_integer(settings, "Settings", "port", app->port_override ?
        g_key_file_get_integer(app->settings, "Settings", "port", NULL) : port);
    if (app->country_override) {
        g_autofree char *previous = g_key_file_get_string(app->settings, "Settings", "country", NULL);
        g_key_file_set_string(settings, "Settings", "country", country_valid(previous) ? previous : "ru");
    } else {
        g_key_file_set_string(settings, "Settings", "country", country);
    }
    g_key_file_set_boolean(settings, "Settings", "autoconnect", autoconnect);
    if (!write_keyfile(settings, app->settings_path)) {
        gtk_label_set_text(form->status, tr("Could not save settings."));
        return;
    }
    g_key_file_unref(app->settings);
    app->settings = g_steal_pointer(&settings);
    app->configured_port = port;
    if (app->phase == IDLE)
        app->port = port;
    app->autoconnect = autoconnect;
    g_free(app->country);
    app->country = g_steal_pointer(&country);
    g_autofree char *monitor = app->monitor ? g_strdup(gtk_label_get_text(GTK_LABEL(app->monitor))) : NULL;
#ifdef G_OS_WIN32
    gboolean bridges_open = app->bridge_page && gtk_stack_get_visible_child(app->pages) == app->bridge_page;
#endif
    set_russian(russian);
    gtk_window_destroy(window);
    if (language_changed) {
        build_window_content(app);
        set_monitor(app, app->phase == IDLE ? "SOCKS5 check paused" : monitor);
#ifdef G_OS_WIN32
        if (bridges_open)
            bridges_clicked(NULL, app);
#endif
    }
    update_endpoint(app);
}

static void settings_clicked(GtkButton *trigger, gpointer data)
{
    (void)trigger;
    App *app = data;
    GtkWindow *window = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(window, tr("Settings"));
    gtk_window_set_default_size(window, 460, -1);
    gtk_window_set_transient_for(window, app->window);
    gtk_window_set_destroy_with_parent(window, TRUE);
    gtk_window_set_modal(window, TRUE);
    GtkBox *body = dialog_body(window);
    label(body, "Settings", "state");
    SettingsForm *form = g_new0(SettingsForm, 1);
    g_object_set_data_full(G_OBJECT(window), "settings-form", form, g_free);
    const char *const languages[] = { "English", "Русский", NULL };
    GtkWidget *language = gtk_drop_down_new_from_strings(languages);
    form->language = GTK_DROP_DOWN(language);
    gtk_drop_down_set_selected(form->language, is_russian() ? 1 : 0);
    GtkWidget *language_label = label(body, "Language", "section");
    gtk_accessible_update_relation(GTK_ACCESSIBLE(language), GTK_ACCESSIBLE_RELATION_LABELLED_BY, language_label, NULL, -1);
    gtk_box_append(body, language);
    GtkWidget *port_label = label(body, "Local SOCKS5 port", "section");
    GtkWidget *port = gtk_spin_button_new_with_range(1, 65535, 1);
    form->port = GTK_SPIN_BUTTON(port);
    gtk_spin_button_set_value(form->port, app->configured_port);
    gtk_widget_set_sensitive(port, !app->port_override);
    gtk_accessible_update_relation(GTK_ACCESSIBLE(port), GTK_ACCESSIBLE_RELATION_LABELLED_BY, port_label, NULL, -1);
    gtk_box_append(body, port);
    if (app->wanted && !app->port_override)
        label(body, "The new port applies after reconnecting.", "muted");
    GtkWidget *country_label = label(body, "Bridge request country", "section");
    GtkWidget *country = gtk_entry_new();
    form->country = GTK_ENTRY(country);
    gtk_entry_set_max_length(form->country, 2);
    gtk_editable_set_text(GTK_EDITABLE(country), app->country);
    gtk_widget_set_sensitive(country, !app->country_override);
    gtk_accessible_update_relation(GTK_ACCESSIBLE(country), GTK_ACCESSIBLE_RELATION_LABELLED_BY, country_label, NULL, -1);
    gtk_box_append(body, country);
    if (app->port_override || app->country_override)
        label(body, "Locked fields are set by launch arguments.", "muted");
    GtkBox *startup = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    gtk_box_append(body, GTK_WIDGET(startup));
    GtkWidget *startup_label = label(startup, "Connect when Mostik opens", "section");
    gtk_widget_set_hexpand(startup_label, TRUE);
    form->autoconnect = GTK_SWITCH(gtk_switch_new());
    gtk_switch_set_active(form->autoconnect,
        g_key_file_get_boolean(app->settings, "Settings", "autoconnect", NULL));
    gtk_accessible_update_relation(GTK_ACCESSIBLE(form->autoconnect), GTK_ACCESSIBLE_RELATION_LABELLED_BY,
        startup_label, NULL, -1);
    gtk_box_append(startup, GTK_WIDGET(form->autoconnect));
#ifndef G_OS_WIN32
    label(body, "Discord integration", "section");
    label(body, "Chat through Tor · voice connects directly", "muted");
    DiscordSettings *discord = g_new0(DiscordSettings, 1);
    g_object_set_data_full(G_OBJECT(window), "discord-settings", discord, g_free);
    discord->app = app;
    discord->rows = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 6));
    gtk_box_append(body, GTK_WIDGET(discord->rows));
    discord->status = GTK_LABEL(label(body, "", "muted"));
    gtk_widget_set_visible(GTK_WIDGET(discord->status), FALSE);
    discord_settings_refresh(discord);
#endif
    form->status = GTK_LABEL(label(body, "", "error"));
    GtkBox *actions = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    gtk_box_append(body, GTK_WIDGET(actions));
    GtkWidget *cancel = button("Cancel", "outlined", actions, NULL, app);
    g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(gtk_window_destroy), window);
    button("Save settings", "filled", actions, G_CALLBACK(save_settings), app);
    gtk_window_present(window);
}

int main(int argc, char **argv)
{
    gboolean print_version = FALSE;
    g_autofree char *mode_override = NULL;
    g_autofree char *discord_client = NULL;
#ifdef G_OS_WIN32
    g_auto(GStrv) utf8_argv = g_win32_get_command_line();
#endif
    App app = { .port = 9050, .port_override = G_MININT, .check_interval = 15, .bootstrap_stall = 25 };
    GOptionEntry flags[] = {
        { "version", 0, 0, G_OPTION_ARG_NONE, &print_version, "Print the application version", NULL },
        { "port", 0, 0, G_OPTION_ARG_INT, &app.port_override, "Local SOCKS5 port", "PORT" },
        { "state", 0, 0, G_OPTION_ARG_FILENAME, &app.state, "Private state directory", "DIR" },
        { "bundle", 0, 0, G_OPTION_ARG_FILENAME, &app.bundle, "Tor Expert Bundle directory", "DIR" },
        { "check-interval", 0, G_OPTION_FLAG_HIDDEN, G_OPTION_ARG_INT, &app.check_interval, NULL, NULL },
        { "bootstrap-stall", 0, G_OPTION_FLAG_HIDDEN, G_OPTION_ARG_INT, &app.bootstrap_stall, NULL, NULL },
        { "mode", 0, 0, G_OPTION_ARG_STRING, &mode_override, "Connection method", "smart|manual|fetched|direct|snowflake|obfs4|meek" },
        { "country", 0, 0, G_OPTION_ARG_STRING, &app.country, "Moat country code (default ru)", "CC" },
#ifdef G_OS_WIN32
        { "camera", 0, 0, G_OPTION_ARG_STRING, &app.device, "Camera index", "INDEX" },
#else
        { "camera", 0, 0, G_OPTION_ARG_FILENAME, &app.device, "V4L2 camera", "DEVICE" },
#endif
        { "qr-file", 0, 0, G_OPTION_ARG_FILENAME, &app.qr_file, "Import a QR image at startup", "FILE" },
        { "connect", 0, 0, G_OPTION_ARG_NONE, &app.autoconnect, "Connect when the window opens", NULL },
#ifndef G_OS_WIN32
        { "discord-client", 0, G_OPTION_FLAG_HIDDEN, G_OPTION_ARG_STRING, &discord_client, NULL, NULL },
#endif
        { "headless", 0, 0, G_OPTION_ARG_NONE, &app.headless, "Connect without a window", NULL },
        { "verbose", 0, 0, G_OPTION_ARG_NONE, &app.verbose, "Print the journal to stderr", NULL },
        {0}
    };
    g_autoptr(GOptionContext) options = g_option_context_new(NULL);
    g_option_context_add_main_entries(options, flags, NULL);
    g_autoptr(GError) error = NULL;
#ifdef G_OS_WIN32
    gboolean parsed = g_option_context_parse_strv(options, &utf8_argv, &error);
    argv = utf8_argv;
    argc = g_strv_length(utf8_argv);
#else
    gboolean parsed = g_option_context_parse(options, &argc, &argv, &error);
#endif
    if (!parsed || (argc != 1 && !discord_client) ||
        (app.port_override != G_MININT && (app.port_override < 1 || app.port_override > 65535)) || app.check_interval < 1 || app.check_interval > 3600 || app.bootstrap_stall < 1 || app.bootstrap_stall > 90 ||
        (app.country && !country_valid(app.country)) ||
        (mode_override && !g_strv_contains(mode_ids, mode_override))) {
        g_printerr("%s\n", error ? error->message : "Invalid arguments");
        return 2;
    }
    if (print_version) {
        g_print("mostik-gui %s\n", MOSTIK_VERSION);
        return 0;
    }
    if (app.port_override == G_MININT)
        app.port_override = 0;
#ifdef G_OS_WIN32
    g_autofree char *binary = windows_executable();
#else
    g_autofree char *binary = g_file_read_link("/proc/self/exe", NULL);
#endif
    app.self = strchr(argv[0], '/') ? g_canonicalize_filename(argv[0], NULL) : g_find_program_in_path(argv[0]);
    if (!app.self)
        app.self = g_strdup(binary ? binary : argv[0]);
    app.home = g_path_get_dirname(binary ? binary : app.self);
    app.prefix = g_path_get_dirname(app.home);
    if (app.bundle) {
        char *absolute = g_canonicalize_filename(app.bundle, NULL);
        g_free(app.bundle);
        app.bundle = absolute;
    } else {
#ifdef G_OS_WIN32
        g_autofree char *bundle = g_strdup(app.home);
#else
        g_autofree char *bundle = g_build_filename(app.home, "bundle", NULL);
#endif
        g_autofree char *tor = g_build_filename(bundle, "tor", "tor" EXE, NULL);
        if (g_file_test(tor, G_FILE_TEST_IS_EXECUTABLE))
            app.bundle = g_steal_pointer(&bundle);
    }
    if (app.state) {
        char *absolute = g_canonicalize_filename(app.state, NULL);
        g_free(app.state);
        app.state = absolute;
    } else {
#ifdef G_OS_WIN32
        app.state = g_build_filename(g_get_user_data_dir(), "Mostik", NULL);
#else
        app.state = g_build_filename(g_get_user_state_dir(), "mostik-gui", NULL);
#endif
    }
#ifdef G_OS_WIN32
    if (!app.device)
        app.device = g_strdup("default");
    if (strpbrk(app.state, "\r\n") || (app.bundle && strpbrk(app.bundle, "\r\n")) ||
        g_mkdir_with_parents(app.state, 0700) || !(app.lock = windows_state_lock(app.state))) {
        if (!app.headless)
            windows_show_start_error();
        g_printerr("The Mostik state directory is already in use or inaccessible.\n");
        return 2;
    }
#else
    if (discord_client) {
        g_autofree char *settings_path = g_build_filename(app.state, "settings.ini", NULL);
        g_autoptr(GKeyFile) settings = g_key_file_new();
        g_key_file_load_from_file(settings, settings_path, G_KEY_FILE_NONE, NULL);
        g_autofree char *language = g_key_file_get_string(settings, "Settings", "language", NULL);
        set_russian(!g_strcmp0(language, "ru"));
        g_autofree char *library = find_asset(&app, "lib", "libdiscordbypass.so");
        int result = discord_launch(discord_client, app.state, app.self, library, argv + 1);
        g_free(app.state);
        g_free(app.bundle);
        g_free(app.self);
        g_free(app.home);
        g_free(app.prefix);
        return result;
    }
    if (!app.device)
        app.device = g_strdup("/dev/video0");
    umask(0077);
    struct stat status;
    if (strpbrk(app.state, "\r\n") || (app.bundle && strpbrk(app.bundle, "\r\n")) ||
        g_mkdir_with_parents(app.state, 0700) || lstat(app.state, &status) ||
        !S_ISDIR(status.st_mode) || status.st_uid != getuid() || (status.st_mode & 0077)) {
        g_printerr("State directory must be private and owned by the current user.\n");
        return 2;
    }
    g_autofree char *lock_path = g_build_filename(app.state, "instance.lock", NULL);
    app.lock = open(lock_path, O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_RDWR, 0600);
    if (app.lock < 0 || flock(app.lock, LOCK_EX | LOCK_NB)) {
        g_printerr("The Mostik state directory is already in use or inaccessible.\n");
        return 2;
    }
#endif
    app.settings_path = g_build_filename(app.state, "settings.ini", NULL);
    app.disabled_path = g_build_filename(app.state, "disabled-bridges.ini", NULL);
    app.settings = g_key_file_new();
    app.disabled = g_key_file_new();
    g_key_file_load_from_file(app.settings, app.settings_path, G_KEY_FILE_NONE, NULL);
    g_key_file_load_from_file(app.disabled, app.disabled_path, G_KEY_FILE_NONE, NULL);
    g_autofree char *language = g_key_file_get_string(app.settings, "Settings", "language", NULL);
    set_russian(!g_strcmp0(language, "ru"));
    int stored_port = g_key_file_get_integer(app.settings, "Settings", "port", NULL);
    app.port = app.port_override ? app.port_override : stored_port >= 1 && stored_port <= 65535 ? stored_port : 9050;
    app.configured_port = app.port;
    app.country_override = app.country != NULL;
    if (!app.country) {
        app.country = g_key_file_get_string(app.settings, "Settings", "country", NULL);
        if (!country_valid(app.country)) {
            g_free(app.country);
            app.country = g_strdup("ru");
        }
    }
    g_autofree char *method = g_key_file_get_string(app.settings, "Settings", "method", NULL);
    for (guint i = 0; mode_ids[i]; i++)
        if (!g_strcmp0(mode_override ? mode_override : method, mode_ids[i]))
            app.mode = i;
    app.autoconnect |= g_key_file_get_boolean(app.settings, "Settings", "autoconnect", NULL);
    app.saved = g_build_filename(app.state, "bridges", NULL);
    app.auto_saved = g_build_filename(app.state, "bridges-auto", NULL);
    app.choice_path = g_build_filename(app.state, "bridge-source", NULL);
    g_autofree char *choice = NULL;
    if (g_file_get_contents(app.choice_path, &choice, NULL, NULL))
        app.prefer_auto = !g_strcmp0(choice, "automatic\n");
    app.bridge_success = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
#ifdef G_OS_WIN32
    app.control_path = g_build_filename(app.state, "control-port", NULL);
#else
    app.control_path = g_build_filename(app.state, "control", NULL);
    if (strlen(app.control_path) >= 104)
        g_clear_pointer(&app.control_path, g_free);
#endif
    app.cookie_path = g_build_filename(app.state, "control-cookie", NULL);
    app.config = g_build_filename(app.state, "torrc", NULL);
    app.network = g_network_monitor_get_default();
    app.network_available = g_network_monitor_get_network_available(app.network);
    app.network_signal = g_signal_connect(app.network, "network-changed", G_CALLBACK(network_changed), &app);
#ifdef G_OS_WIN32
    app.route_watch = windows_network_watch();
    app.route_timer = g_timeout_add_seconds(1, poll_windows_routes, &app);
#else
    guint term = g_unix_signal_add(SIGTERM, signal_exit, &app);
    guint interrupt = g_unix_signal_add(SIGINT, signal_exit, &app);
    g_autoptr(GDBusConnection) session_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    guint connection_object = 0;
    guint connection_owner = register_connection(&app, session_bus, &connection_object);
#endif
    if (app.headless) {
        app.loop = g_main_loop_new(NULL, FALSE);
        if (app.qr_file) {
            if (port_available(&app)) {
                app.wanted = TRUE;
                start_qr(&app, app.qr_file);
            }
        } else {
            connect_selected(&app, app.mode);
        }
        if (!app.quitting)
            g_main_loop_run(app.loop);
        g_main_loop_unref(app.loop);
    } else {
#ifdef G_OS_WIN32
        g_autofree char *fonts = g_build_filename(app.home, "etc", "fonts", "fonts.conf", NULL);
        if (app.qr_file) {
            char *absolute = g_canonicalize_filename(app.qr_file, NULL);
            g_free(app.qr_file);
            app.qr_file = absolute;
        }
        /* The Windows Fontconfig build opens its config through narrow file APIs. */
        if (g_file_test(fonts, G_FILE_TEST_IS_REGULAR) && g_chdir(app.home) == 0) {
            g_setenv("FONTCONFIG_PATH", "etc/fonts", FALSE);
            g_setenv("FONTCONFIG_FILE", "fonts.conf", FALSE);
            g_setenv("PANGOCAIRO_BACKEND", "fc", FALSE);
        }
#endif
        g_setenv("GSK_RENDERER", "cairo", FALSE);
        app.gui = gtk_application_new("io.github.balsammist.Mostik", G_APPLICATION_NON_UNIQUE);
        g_signal_connect(app.gui, "activate", G_CALLBACK(activate), &app);
        g_application_run(G_APPLICATION(app.gui), 1, argv);
        g_object_unref(app.gui);
    }
#ifdef G_OS_WIN32
    g_source_remove(app.route_timer);
    windows_network_free(app.route_watch);
    windows_state_unlock(app.lock);
    g_free(app.pending_client);
    g_free(app.pending_proxy_template);
#else
    if (connection_owner)
        g_bus_unown_name(connection_owner);
    if (connection_object)
        g_dbus_connection_unregister_object(session_bus, connection_object);
    g_source_remove(term);
    g_source_remove(interrupt);
    close(app.lock);
#endif
    g_signal_handler_disconnect(app.network, app.network_signal);
    g_free(app.self);
    g_free(app.home);
    g_free(app.prefix);
    g_free(app.bundle);
    g_free(app.state);
    g_free(app.saved);
    g_free(app.control_path);
    g_free(app.cookie_path);
    g_free(app.choice_path);
    g_free(app.settings_path);
    g_free(app.disabled_path);
    g_free(app.catalog_message);
    g_key_file_unref(app.settings);
    g_key_file_unref(app.disabled);
    g_clear_pointer(&app.bridge_status, g_hash_table_unref);
    g_hash_table_unref(app.bridge_success);
    g_free(app.auto_saved);
    g_free(app.active_bridges);
    g_free(app.status_message);
    g_free(app.config);
    g_free(app.device);
    g_free(app.country);
    g_free(app.qr_file);
    g_free(app.last_ok);
    g_queue_clear_full(&app.log, g_free);
    return app.failed ? 1 : 0;
}
