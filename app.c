#include "bridges.h"
#include "tor-control.h"
#include "camera.h"
#include <gtk/gtk.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>
#include <json-glib/json-glib.h>
#include <signal.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

typedef enum { IDLE, FETCH, QR, STARTING, ONLINE, STOPPING, RETRY, WAIT_NET } Phase;
typedef enum { PICK_DEFAULT, PICK_MANUAL, PICK_AUTO, PICK_FETCH } BridgeChoice;
typedef struct {
    GtkApplication *gui;
    GtkWindow *window;
    GtkStack *pages;
    GtkWidget *log_page, *bridge_page, *bridge_text, *pick_manual, *pick_auto, *pick_fetch;
    GtkAdjustment *log_scroll;
    guint log_pin, log_pin_frames;
    BridgeChoice next_choice;
    GHashTable *bridge_status, *bridge_success;
    char *control_path, *cookie_path, *choice_path;
    gboolean control_busy, renewed, prefer_auto, resume_after_stop;
    GtkTextBuffer *log_buffer;
    GtkTextView *log_view;
    GtkWidget *status, *details, *monitor, *progress, *toggle, *fetch, *image, *camera, *paste;
    CameraScan *scan;
    GQueue log;
    GMainLoop *loop;
    GSubprocess *tor, *helper, *probe, *probe_owner;
    GDataInputStream *output;
    char *home, *prefix, *bundle, *state, *saved, *auto_saved, *config, *device, *country, *qr_file;
    char *active_bridges, *proxy_config;
    gboolean alternate_route, force_proxy, retry_same_bridges, verify_bridges;
    gint bootstrap_stall;
    gint64 bootstrap_started, bootstrap_progress;
    int port, lock, attempt, bridge_count, check_interval, misses;
    gboolean restarted_for_health;
    guint health_timer;
    GNetworkMonitor *network;
    gulong network_signal;
    gboolean network_available, fetch_interrupted, want_fresh, terminating;
    char *last_ok;
    gint64 probe_started;
    gboolean manual, refreshed, refresh_on_retry;
    gboolean wanted, quitting, headless, failed, autoconnect;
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

static void add_log(App *app, const char *scope, const char *message)
{
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree char *time = g_date_time_format(now, "%H:%M:%S");
    char *line = g_strdup_printf("%s  %s  %s\n", time, scope, message);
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
    const char *source = app->manual ? "imported manually" :
        app->verify_bridges ? "being checked" : "fetched automatically";
    g_autofree char *text = app->bridge_count
        ? g_strdup_printf("Bridges: %d · %s", app->bridge_count, source)
        : g_strdup("No bridges configured yet");
    gtk_label_set_text(GTK_LABEL(app->details), text);
}

static void set_monitor(App *app, const char *message)
{
    if (app->monitor)
        gtk_label_set_text(GTK_LABEL(app->monitor), message);
}

static void display(App *app, Phase phase, const char *message)
{
    app->phase = phase;
    add_log(app, "Application", message);
    if (app->headless) {
        g_print("%s\n", message);
        return;
    }
    gtk_label_set_text(GTK_LABEL(app->status), message);
    const gboolean idle = phase == IDLE;
    gtk_widget_set_sensitive(app->fetch, idle || phase == ONLINE);
    gtk_widget_set_sensitive(app->image, idle);
    gtk_widget_set_sensitive(app->camera, idle);
    gtk_widget_set_sensitive(app->paste, idle);
    update_details(app);
    update_bridge_page(app);
    if (phase == IDLE || phase == STOPPING)
        set_monitor(app, "SOCKS5 check paused");
    else if (phase == STARTING)
        set_monitor(app, "SOCKS5 checks start after connecting");
    else if (phase == RETRY)
        set_monitor(app, "Restoring SOCKS5");
    else if (phase == WAIT_NET)
        set_monitor(app, "SOCKS5 checks paused");
    gtk_widget_set_sensitive(app->toggle, phase != STOPPING);
    gtk_button_set_label(GTK_BUTTON(app->toggle), idle ? "Connect" :
                         phase == ONLINE ? "Disconnect" : "Cancel");
    gtk_widget_set_visible(app->progress, phase == STARTING);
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
    char *bridges = read_bridges(app->auto_saved, "automatic\n");
    return bridges ? bridges : read_bridges(app->saved, "automatic\n");
}

static char *load_bridges(App *app)
{
    char *bridges = app->prefer_auto ? read_automatic(app) : NULL;
    app->manual = FALSE;
    if (!bridges) {
        bridges = read_bridges(app->saved, "manual\n");
        app->manual = bridges != NULL;
    }
    if (!bridges && !app->prefer_auto)
        bridges = read_automatic(app);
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

static gboolean save_bridges(App *app, const char *bridges, gboolean manual)
{
    g_autofree char *data = g_strconcat(manual ? "manual\n" : "automatic\n", bridges, NULL);
    if (!g_file_set_contents_full(manual ? app->saved : app->auto_saved, data, -1,
        G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, NULL))
        return FALSE;
    app->manual = manual;
    app->bridge_count = bridges_count(bridges);
    remember_source(app);
    update_details(app);
    return TRUE;
}

static gboolean can_switch_route(App *app)
{
    return app->proxy_config && !app->force_proxy && !app->alternate_route;
}

static void switch_route(App *app)
{
    app->alternate_route = TRUE;
    app->retry_same_bridges = TRUE;
    add_log(app, "Route", "Direct connection stalled. Trying the same bridges through the local proxy");
}

static void quit_if_done(App *app)
{
    if (!app->quitting || app->tor || app->helper || app->scan || app->probe || app->control_busy)
        return;
    if (app->gui)
        g_application_quit(G_APPLICATION(app->gui));
    if (app->loop)
        g_main_loop_quit(app->loop);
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
    app->resume_after_stop &= !quit;
    app->quitting |= quit;
    clear_timer(app);
    stop_health(app);
    if (app->scan)
        camera_scan_cancel(app->scan);
    if (app->tor) {
        app->terminating = TRUE;
        g_subprocess_send_signal(app->tor, SIGTERM);
        app->timer = g_timeout_add_seconds(4, kill_tor, app);
    }
    if (app->helper)
        g_subprocess_force_exit(app->helper);
    if (app->tor || app->helper || app->scan)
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
    if (app->retry_same_bridges && app->active_bridges) {
        app->retry_same_bridges = FALSE;
        start_tor(app, app->active_bridges);
    } else if (app->want_fresh || (!app->manual && !app->refreshed && app->refresh_on_retry)) {
        start_fetch(app);
    } else if (app->active_bridges) {
        start_tor(app, app->active_bridges);
    } else {
        g_autofree char *bridges = load_bridges(app);
        if (bridges)
            start_tor(app, bridges);
        else
            start_fetch(app);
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
    g_autofree char *message = g_strdup_printf("Retrying in %u s", delay);
    display(app, RETRY, message);
    app->timer = g_timeout_add_seconds(delay, restart, app);
}

static void tor_exited(GObject *source, GAsyncResult *result, gpointer data)
{
    App *app = data;
    g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
    GSubprocess *process = G_SUBPROCESS(source);
    if (g_subprocess_get_if_exited(process)) {
        g_autofree char *message = g_strdup_printf("Process exited with code %d", g_subprocess_get_exit_status(process));
        add_log(app, "Tor", message);
    } else if (g_subprocess_get_if_signaled(process)) {
        g_autofree char *message = g_strdup_printf("Process stopped by signal %d", g_subprocess_get_term_sig(process));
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
            if (can_switch_route(app)) {
                switch_route(app);
            } else if (app->verify_bridges) {
                add_log(app, "Bridges", "New bridges did not connect. Trying saved bridges");
                app->verify_bridges = FALSE;
                app->alternate_route = FALSE;
                g_clear_pointer(&app->active_bridges, g_free);
            } else {
                app->alternate_route = FALSE;
                app->refresh_on_retry = TRUE;
            }
        }
        schedule_retry(app);
    }
}

static gboolean bootstrap_timeout(gpointer data)
{
    App *app = data;
    gint64 now = g_get_monotonic_time();
    gboolean stalled = can_switch_route(app) &&
        now - app->bootstrap_progress >= app->bootstrap_stall * G_TIME_SPAN_SECOND;
    if (!stalled && now - app->bootstrap_started < 90 * G_TIME_SPAN_SECOND)
        return G_SOURCE_CONTINUE;
    app->timer = 0;
    add_log(app, "Tor", stalled ? "Tor bootstrap stalled" : "Connection timed out after 90 seconds");
    app->terminating = TRUE;
    g_subprocess_send_signal(app->tor, SIGTERM);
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
        g_autofree char *message = g_strdup_printf("Connecting to Tor · %d%%", app->percent);
        display(app, STARTING, message);
        arm_bootstrap_timer(app);
    }
}

static void network_changed(GNetworkMonitor *monitor, gboolean available, gpointer data)
{
    (void)monitor;
    App *app = data;
    if (app->network_available == available)
        return;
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
                        g_autofree char *message = g_strdup_printf("Connecting to Tor · %d%%", app->percent);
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
    if (healthy) {
        if (app->prefer_auto == app->manual && !app->verify_bridges)
            remember_source(app);
        app->renewed = FALSE;
        control_refresh(app, FALSE);
        if (app->verify_bridges) {
            app->verify_bridges = FALSE;
            add_log(app, "Bridges", save_bridges(app, app->active_bridges, FALSE)
                    ? "Verified bridges saved" : "Could not cache working bridges");
        }
        app->refreshed = FALSE;
        app->refresh_on_retry = FALSE;
        app->attempt = 0;
        app->misses = 0;
        app->restarted_for_health = FALSE;
        g_autoptr(GDateTime) now = g_date_time_new_now_local();
        g_clear_pointer(&app->last_ok, g_free);
        app->last_ok = g_date_time_format(now, "%H:%M:%S");
        gint64 elapsed = (g_get_monotonic_time() - app->probe_started) / 1000;
        g_autofree char *detail = g_strdup_printf("SOCKS5 responding · %s · %" G_GINT64_FORMAT " ms%s",
                                                 app->last_ok, elapsed, fallback ? " · fallback check" : "");
        set_monitor(app, detail);
        add_log(app, "Health check", fallback ? "Fallback HTTPS check through SOCKS5 passed" : "Tor exit confirmed");
        return;
    }
    if (++app->misses < 2) {
        g_autofree char *detail = app->last_ok
            ? g_strdup_printf("SOCKS5 failed · last response at %s", app->last_ok)
            : g_strdup("SOCKS5 did not respond · 1 of 2");
        set_monitor(app, detail);
        add_log(app, "Health check", "Both HTTPS checks through SOCKS5 failed (1 of 2)");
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
    if (can_switch_route(app) && (app->verify_bridges || !app->last_ok || app->restarted_for_health))
        switch_route(app);
    else if (app->verify_bridges) {
        app->verify_bridges = FALSE;
        app->alternate_route = FALSE;
        g_clear_pointer(&app->active_bridges, g_free);
    }
    app->refresh_on_retry = app->restarted_for_health;
    if (app->refresh_on_retry)
        app->refreshed = FALSE;
    app->restarted_for_health = TRUE;
    app->misses = 0;
    stop_health(app);
    display(app, RETRY, "SOCKS5 is not responding. Reconnecting…");
    app->terminating = TRUE;
    g_subprocess_send_signal(app->tor, SIGTERM);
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
        add_log(app, "Health check", "Tor Check did not respond. Trying a fallback HTTPS check");
        run_probe(app, TRUE);
        return;
    }
    probe_result(app, healthy, fallback);
}

static void run_probe(App *app, gboolean fallback)
{
    g_autofree char *socks = g_strdup_printf("socks5h://127.0.0.1:%d", app->port);
    const char *args[] = { "curl", "-q", "--fail", "--silent", "--max-time", "10",
        "--connect-timeout", "5", "--max-filesize", "4096", "--proto", "=https",
        "--noproxy", "", "--proxy", socks,
        fallback ? "--output" : "--header", fallback ? "/dev/null" : "Accept: application/json",
        fallback ? "--write-out" : "https://check.torproject.org/api/ip",
        fallback ? "%{http_code}" : NULL, fallback ? "https://www.gstatic.com/generate_204" : NULL, NULL };
    app->probe = g_subprocess_newv(args, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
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

static char *tor_quote(const char *path)
{
    g_autoptr(GString) quoted = g_string_new("\"");
    for (const char *p = path; *p; p++) {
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

static void start_tor(App *app, const char *bridges)
{
    g_autofree char *tor = app->bundle ? g_build_filename(app->bundle, "tor", "tor", NULL) :
                                      g_find_program_in_path("tor");
    g_autofree char *transport = app->bundle ?
        g_build_filename(app->bundle, "tor", "pluggable_transports", "lyrebird", NULL) :
        find_asset(app, "lib", "lyrebird");
    if (!tor || !g_file_test(tor, G_FILE_TEST_IS_EXECUTABLE) || !g_file_test(transport, G_FILE_TEST_IS_EXECUTABLE)) {
        failure(app, "Tor or Lyrebird is missing. Install the Arch package or specify a Tor Expert Bundle.");
        return;
    }
    g_autofree char *data_dir = g_build_filename(app->state, "data", NULL);
    g_autofree char *dir = tor_quote(data_dir);
    if (strpbrk(transport, " \t#\\")) {
        failure(app, "The Lyrebird path may only contain plain path characters without spaces, # or backslashes.");
        return;
    }
    g_autoptr(GString) config = g_string_new(NULL);
    g_string_append_printf(config,
        "ClientOnly 1\nDataDirectory %s\nSocksPort 127.0.0.1:%d\n"
        "UseBridges 1\nClientTransportPlugin webtunnel exec %s\n"
        "GeoIPFile \"\"\nGeoIPv6File \"\"\nLog notice stdout\n"
        "SafeLogging 1\n__OwningControllerProcess %ld\n", dir, app->port, transport, (long)getpid());
    if (app->control_path) {
        g_autofree char *socket_path = tor_quote(app->control_path);
        g_autofree char *cookie_path = tor_quote(app->cookie_path);
        g_unlink(app->control_path);
        g_string_append_printf(config, "ControlSocket %s\nCookieAuthentication 1\nCookieAuthFile %s\n",
                               socket_path, cookie_path);
    }
    app->renewed = FALSE;
    if (app->proxy_config && (app->alternate_route || app->force_proxy))
        g_string_append(config, app->proxy_config);
    if (bridges != app->active_bridges) {
        g_free(app->active_bridges);
        app->active_bridges = g_strdup(bridges);
    }
    add_log(app, "Route", app->alternate_route || app->force_proxy
        ? "WebTunnel through a local proxy" : "Direct WebTunnel");
    g_auto(GStrv) lines = g_strsplit(bridges, "\n", -1);
    for (guint i = 0; lines[i] && *lines[i]; i++)
        g_string_append_printf(config, "Bridge %s\n", lines[i]);
    if (!g_file_set_contents_full(app->config, config->str, config->len,
        G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL)) {
        failure(app, "Could not write the Tor configuration.");
        return;
    }
    g_autoptr(GSubprocessLauncher) launch = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
    g_subprocess_launcher_setenv(launch, "LC_ALL", "C", TRUE);
    g_subprocess_launcher_setenv(launch, "GOMEMLIMIT", "12MiB", FALSE);
    g_subprocess_launcher_setenv(launch, "GOMAXPROCS", "2", FALSE);
    g_subprocess_launcher_setenv(launch, "GOGC", "60", FALSE);
    g_subprocess_launcher_setenv(launch, "MALLOC_ARENA_MAX", "2", FALSE);
    if (app->bundle) {
        g_autofree char *lib = g_path_get_dirname(tor);
        g_subprocess_launcher_setenv(launch, "LD_LIBRARY_PATH", lib, TRUE);
    }
    app->tor = g_subprocess_launcher_spawn(launch, NULL, tor, "-f", app->config, NULL);
    if (!app->tor) {
        g_unlink(app->config);
        failure(app, "Could not start Tor.");
        return;
    }
    app->percent = 0;
    if (app->progress)
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->progress), 0);
    display(app, STARTING, "Connecting to Tor…");
    app->output = g_data_input_stream_new(g_subprocess_get_stdout_pipe(app->tor));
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
        display(app, IDLE, "Disconnected");
        return;
    }
    if (interrupted) {
        resume_network(app);
        return;
    }
    g_autofree char *bridges = success ?
        (fetching ? bridges_from_moat(out) : bridges_parse(out)) : NULL;
    if (!bridges) {
        if (fetching) {
            g_autofree char *cached = load_bridges(app);
            if (cached) {
                add_log(app, "Bridges", "The bridge distributor did not respond. Trying saved bridges");
                app->verify_bridges = FALSE;
                start_tor(app, cached);
                return;
            }
        }
        if (fetching) {
            add_log(app, "Bridges", "The bridge distributor did not respond");
            schedule_retry(app);
            return;
        }
        failure(app, status == 2 ? "Could not open the image." :
                 "No WebTunnel bridge QR code was found in the image.");
        return;
    }
    if (fetching) {
        app->manual = FALSE;
        app->bridge_count = bridges_count(bridges);
        app->verify_bridges = TRUE;
        add_log(app, "Bridges", "New bridges received. Checking the connection");
    } else if (!save_bridges(app, bridges, TRUE)) {
        failure(app, "Could not save bridges.");
        return;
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

static void start_fetch(App *app)
{
    app->want_fresh = FALSE;
    app->refreshed = TRUE;
    app->alternate_route = FALSE;
    app->retry_same_bridges = FALSE;
    g_autofree char *body = g_strdup_printf("{\"country\":\"%s\",\"transports\":[\"webtunnel\"]}", app->country);
    const char *args[] = { "curl", "-q", "--fail", "--silent", "--max-time", "15",
        "--max-filesize", "32768", "--proto", "=https", "--header", "Content-Type: application/json",
        "--data-binary", body, "https://bridges.torproject.org/moat/circumvention/settings", NULL };
    run_helper(app, args, FETCH, "Fetching WebTunnel bridges…");
}

static void start_qr(App *app, const char *target)
{
    g_autofree char *helper = find_asset(app, "lib", "mostik-qr");
    const char *args[] = { helper, "image", target, NULL };
    run_helper(app, args, QR, "Reading QR code from image…");
}

static gboolean port_available(App *app)
{
    g_autoptr(GSocket) socket = g_socket_new(G_SOCKET_FAMILY_IPV4,
        G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL);
    g_autoptr(GInetAddress) loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    g_autoptr(GSocketAddress) address = g_inet_socket_address_new(loopback, app->port);
    if (socket && g_socket_bind(socket, address, TRUE, NULL))
        return TRUE;
    g_autofree char *message = g_strdup_printf("Port 127.0.0.1:%d is unavailable. Choose a different port.", app->port);
    failure(app, message);
    return FALSE;
}

static void connect_selected(App *app, BridgeChoice choice)
{
    if (!port_available(app))
        return;
    app->attempt = 0;
    app->misses = 0;
    g_clear_pointer(&app->last_ok, g_free);
    app->refresh_on_retry = FALSE;
    app->restarted_for_health = FALSE;
    app->wanted = TRUE;
    app->refreshed = FALSE;
    app->want_fresh = choice == PICK_FETCH;
    app->alternate_route = FALSE;
    app->retry_same_bridges = FALSE;
    app->verify_bridges = FALSE;
    g_clear_pointer(&app->active_bridges, g_free);

    g_autofree char *bridges = NULL;
    if (choice == PICK_MANUAL || choice == PICK_AUTO) {
        app->manual = choice == PICK_MANUAL;
        bridges = app->manual ? read_bridges(app->saved, "manual\n") : read_automatic(app);
        if (!bridges) {
            failure(app, "There are no saved bridges for this source.");
            return;
        }
        app->bridge_count = bridges_count(bridges);
    } else if (choice == PICK_DEFAULT) {
        bridges = load_bridges(app);
    }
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
    if (app->phase == ONLINE) {
        app->resume_after_stop = TRUE;
        app->next_choice = choice;
        stop(app, FALSE);
    } else if (app->phase == IDLE) {
        connect_selected(app, choice);
    }
}

static void toggle(GtkButton *button, gpointer data)
{
    (void)button;
    App *app = data;
    if (app->phase == IDLE)
        connect_selected(app, PICK_DEFAULT);
    else
        stop(app, FALSE);
}

static void fetch_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    change_source(data, PICK_FETCH);
}

static void camera_finished(gpointer data, const char *raw, gboolean cancelled, int status)
{
    App *app = data;
    app->scan = NULL;
    if (app->quitting) {
        quit_if_done(app);
        return;
    }
    if (cancelled) {
        display(app, IDLE, "Scan cancelled");
        return;
    }
    g_autofree char *bridges = bridges_parse(raw);
    if (!bridges) {
        failure(app, status == 2 ? "Camera unavailable. Check the device and permissions." :
                                   "No WebTunnel bridge QR code was found in the camera feed.");
        return;
    }
    if (!save_bridges(app, bridges, TRUE)) {
        failure(app, "Could not save bridges.");
        return;
    }
    display(app, IDLE, "Bridges imported from QR code");
}

static void camera_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    App *app = data;
    g_autofree char *helper = find_asset(app, "lib", "mostik-qr");
    app->scan = camera_scan_start(app->window, helper, app->device, camera_finished, app);
    if (app->scan)
        display(app, QR, "Scanning QR code from camera…");
    else
        failure(app, "Could not start the camera.");
}

static void image_selected(GObject *source, GAsyncResult *result, gpointer data)
{
    App *app = data;
    g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);
    if (!file || app->phase != IDLE || app->quitting)
        return;
    g_autofree char *path = g_file_get_path(file);
    if (path)
        start_qr(app, path);
    else
        failure(app, "Select a local image file.");
}

static void image_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    App *app = data;
    g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dialog, "Image with a QR code");
    gtk_file_dialog_open(dialog, app->window, NULL, image_selected, app);
}

static gboolean close_window(GtkWindow *window, gpointer data)
{
    (void)window;
    stop(data, TRUE);
    return TRUE;
}

static gboolean signal_exit(gpointer data)
{
    stop(data, TRUE);
    return G_SOURCE_CONTINUE;
}

static GtkWidget *button(const char *label, const char *style, GtkBox *box,
                         GCallback clicked, App *app)
{
    GtkWidget *result = gtk_button_new_with_label(label);
    gtk_widget_add_css_class(result, style);
    gtk_widget_set_hexpand(result, TRUE);
    gtk_box_append(box, result);
    g_signal_connect(result, "clicked", clicked, app);
    return result;
}

static GtkWidget *label(GtkBox *parent, const char *text, const char *style)
{
    GtkWidget *widget = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(widget), 0);
    gtk_label_set_wrap(GTK_LABEL(widget), TRUE);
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
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(buffer, &start, &end);
    g_autofree char *text = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
    g_autofree char *bridges = bridges_parse(text);
    if (!bridges) {
        gtk_label_set_text(status, "Check the WebTunnel bridge lines. Paste one bridge per line.");
        return;
    }
    if (app->phase != IDLE || !save_bridges(app, bridges, TRUE)) {
        gtk_label_set_text(status, "Could not save bridges.");
        return;
    }
    display(app, IDLE, "Pasted bridges saved");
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
    (void)trigger;
    App *app = data;
    GtkWindow *window = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(window, "Paste bridges · Mostik");
    gtk_window_set_default_size(window, 540, 330);
    gtk_window_set_transient_for(window, app->window);
    gtk_window_set_destroy_with_parent(window, TRUE);
    gtk_window_set_modal(window, TRUE);
    GtkBox *body = dialog_body(window);
    label(body, "Paste bridges", "state");
    label(body, "One WebTunnel bridge per line.", "muted");
    GtkTextView *view = text_panel(body, TRUE);
    GtkWidget *validation = label(body, "", "error");
    g_object_set_data(G_OBJECT(window), "bridges-buffer", gtk_text_view_get_buffer(view));
    g_object_set_data(G_OBJECT(window), "validation-label", validation);
    GtkBox *actions = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    gtk_box_append(body, GTK_WIDGET(actions));
    GtkWidget *cancel = gtk_button_new_with_label("Cancel");
    gtk_widget_add_css_class(cancel, "text-action");
    gtk_box_append(actions, cancel);
    g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(gtk_window_destroy), window);
    button("Save bridges", "filled", actions, G_CALLBACK(save_pasted), app);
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
        GtkWidget *back = button("Back", "outlined", header, G_CALLBACK(close_logs), app);
        gtk_widget_set_hexpand(back, FALSE);
        GtkWidget *title = label(header, "Connection log", "state");
        gtk_widget_set_hexpand(title, TRUE);
        label(body, "Tor, WebTunnel and SOCKS5 checks · last 400 entries", "muted");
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
        button("Jump to latest", "outlined", actions, G_CALLBACK(log_to_end), app);
        button("Copy", "filled", actions, G_CALLBACK(log_copy), app);
        gtk_stack_add_named(app->pages, app->log_page, "log");
    }
    gtk_stack_set_visible_child_name(app->pages, "log");
    log_to_end(trigger, app);
}

static void append_bridge_list(App *app, GString *text, const char *title, const char *bridges)
{
    g_string_append_printf(text, "%s\n", title);
    if (!bridges) {
        g_string_append(text, "No saved bridges\n\n");
        return;
    }
    g_auto(GStrv) lines = g_strsplit(bridges, "\n", -1);
    for (guint i = 0; lines[i] && *lines[i]; i++) {
        g_auto(GStrv) fields = g_strsplit(lines[i], " ", 5);
        if (!fields[0] || !fields[1] || !fields[2] || !fields[3])
            continue;
        g_autofree char *fingerprint = g_ascii_strup(fields[2], -1);
        g_autoptr(GUri) uri = g_str_has_prefix(fields[3], "url=") ?
            g_uri_parse(fields[3] + 4, G_URI_FLAGS_ENCODED, NULL) : NULL;
        BridgeStatus status = app->bridge_status ?
            GPOINTER_TO_INT(g_hash_table_lookup(app->bridge_status, fingerprint)) : BRIDGE_UNKNOWN;
        const char *description = "No observations yet";
        if (status == BRIDGE_CIRCUIT)
            description = "Used by a built Tor circuit";
        else if (status == BRIDGE_REACHABLE)
            description = "Tor reached this bridge";
        else if (status == BRIDGE_DOWN)
            description = "Tor marked this bridge unavailable";
        else if (g_hash_table_contains(app->bridge_success, fingerprint))
            description = "Used earlier in this session";
        g_string_append_printf(text, "%u. %s\n    %s\n", i + 1,
            uri && g_uri_get_host(uri) ? g_uri_get_host(uri) : "WebTunnel", description);
    }
    g_string_append_c(text, '\n');
}

static void update_bridge_page(App *app)
{
    if (!app->bridge_text || !gtk_widget_get_mapped(app->bridge_page))
        return;
    g_autofree char *manual = read_bridges(app->saved, "manual\n");
    g_autofree char *automatic = read_automatic(app);
    gboolean available = app->phase == IDLE || app->phase == ONLINE;
    gtk_widget_set_sensitive(app->pick_manual, available && manual && !(app->phase == ONLINE && app->manual));
    gtk_widget_set_sensitive(app->pick_auto, available && automatic && !(app->phase == ONLINE && !app->manual && !app->verify_bridges));
    gtk_widget_set_sensitive(app->pick_fetch, available);
    g_autoptr(GString) text = g_string_new(NULL);
    if (app->tor && app->active_bridges) {
        g_string_append_printf(text, "Current: %s · %s\n\n",
            app->manual ? "manual bridges" : app->verify_bridges ? "new bridges under verification" : "automatic bridges",
            app->force_proxy || app->alternate_route ? "through a local proxy" : "direct");
    } else if (app->phase == FETCH) {
        g_string_append(text, "Current: fetching new bridges\n\n");
    } else {
        g_string_append_printf(text, "Next connection: %s\n\n",
            app->prefer_auto && automatic ? "automatic bridges" : manual ? "manual bridges" :
            automatic ? "automatic bridges" : "fetch bridges");
    }
    if (app->tor && app->verify_bridges)
        append_bridge_list(app, text, "New bridges", app->active_bridges);
    append_bridge_list(app, text, "Manual bridges", manual);
    append_bridge_list(app, text, "Last verified automatic bridges", automatic);
    if (g_strcmp0(gtk_label_get_text(GTK_LABEL(app->bridge_text)), text->str))
        gtk_label_set_text(GTK_LABEL(app->bridge_text), text->str);
}

static void pick_manual_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    change_source(data, PICK_MANUAL);
}

static void pick_auto_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    change_source(data, PICK_AUTO);
}

static void bridges_clicked(GtkButton *trigger, gpointer data)
{
    (void)trigger;
    App *app = data;
    if (!app->bridge_page) {
        GtkBox *body = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 12));
        app->bridge_page = GTK_WIDGET(body);
        gtk_widget_add_css_class(app->bridge_page, "body");
        GtkBox *heading = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
        gtk_box_append(body, GTK_WIDGET(heading));
        GtkWidget *back = button("Back", "outlined", heading, G_CALLBACK(close_logs), app);
        gtk_widget_set_hexpand(back, FALSE);
        label(heading, "WebTunnel bridges", "state");

        GtkWidget *scroll = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_widget_set_vexpand(scroll, TRUE);
        gtk_box_append(body, scroll);
        GtkBox *list = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 10));
        gtk_widget_add_css_class(GTK_WIDGET(list), "bridge-list");
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), GTK_WIDGET(list));
        app->bridge_text = label(list, "", "bridge-rows");
        gtk_label_set_wrap_mode(GTK_LABEL(app->bridge_text), PANGO_WRAP_WORD_CHAR);
        app->pick_manual = button("Use manual bridges", "outlined", body, G_CALLBACK(pick_manual_clicked), app);
        app->pick_auto = button("Use fetched bridges", "outlined", body, G_CALLBACK(pick_auto_clicked), app);
        app->pick_fetch = button("Fetch new bridges", "filled", body, G_CALLBACK(fetch_clicked), app);
        g_signal_connect_swapped(app->bridge_page, "map", G_CALLBACK(update_bridge_page), app);
        gtk_stack_add_named(app->pages, app->bridge_page, "bridges");
    }
    gtk_stack_set_visible_child_name(app->pages, "bridges");
    update_bridge_page(app);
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
    gtk_window_set_default_size(app->window, 500, 540);
    gtk_widget_add_css_class(GTK_WIDGET(app->window), "mostik-gui");
    g_signal_connect(app->window, "close-request", G_CALLBACK(close_window), app);
    g_autofree char *css_path = find_asset(app, "share", "style.css");
    g_autoptr(GtkCssProvider) css = gtk_css_provider_new();
    gtk_css_provider_load_from_path(css, css_path);
    gtk_style_context_add_provider_for_display(gtk_widget_get_display(GTK_WIDGET(app->window)),
        GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    GtkBox *body = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 18));
    gtk_widget_add_css_class(GTK_WIDGET(body), "body");
    app->pages = GTK_STACK(gtk_stack_new());
    gtk_stack_set_hhomogeneous(app->pages, FALSE);
    gtk_stack_set_vhomogeneous(app->pages, FALSE);
    gtk_stack_add_named(app->pages, GTK_WIDGET(body), "connection");
    gtk_window_set_child(app->window, GTK_WIDGET(app->pages));
    GtkBox *heading = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12));
    gtk_box_append(body, GTK_WIDGET(heading));
    GtkWidget *title = label(heading, "Mostik", "headline");
    gtk_widget_set_hexpand(title, TRUE);
    GtkWidget *logs = button("Log", "outlined", heading, G_CALLBACK(logs_clicked), app);
    gtk_widget_set_hexpand(logs, FALSE);
    GtkBox *card = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 12));
    gtk_widget_add_css_class(GTK_WIDGET(card), "connection");
    gtk_box_append(body, GTK_WIDGET(card));
    app->status = label(card, "Disconnected", "state");
    g_autofree char *endpoint = g_strdup_printf("SOCKS5  ·  127.0.0.1:%d", app->port);
    GtkWidget *address = label(card, endpoint, "endpoint");
    gtk_label_set_selectable(GTK_LABEL(address), TRUE);
    app->monitor = label(card, "", "muted");
    app->progress = gtk_progress_bar_new();
    gtk_box_append(card, app->progress);
    app->toggle = button("Connect", "filled", card, G_CALLBACK(toggle), app);

    GtkBox *bridges = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 8));
    gtk_box_append(body, GTK_WIDGET(bridges));
    label(bridges, "WebTunnel bridges", "section");
    app->details = label(bridges, "", "muted");
    button("Bridge list", "outlined", bridges, G_CALLBACK(bridges_clicked), app);
    g_autofree char *saved = load_bridges(app);
    app->fetch = button("Fetch bridges and connect", "text-action", bridges, G_CALLBACK(fetch_clicked), app);
    GtkBox *sources = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    gtk_box_append(bridges, GTK_WIDGET(sources));
    app->image = button("QR from image", "outlined", sources, G_CALLBACK(image_clicked), app);
    app->camera = button("QR from camera", "outlined", sources, G_CALLBACK(camera_clicked), app);
    app->paste = button("Paste bridge lines", "outlined", bridges, G_CALLBACK(paste_clicked), app);
    display(app, IDLE, "Disconnected");
    gtk_window_set_focus(app->window, app->toggle);
    gtk_window_present(app->window);
    if (app->qr_file)
        start_qr(app, app->qr_file);
    else if (app->autoconnect)
        connect_selected(app, PICK_DEFAULT);
}

static gboolean configure_upstream(App *app)
{
    const char *explicit = g_getenv("MOSTIK_UPSTREAM_SOCKS");
    app->force_proxy = explicit && *explicit;
    const char *socks = app->force_proxy ? explicit : g_getenv("MOSTIK_FALLBACK_SOCKS");
    if (socks && *socks) {
        const char *prefix = "127.0.0.1:";
        guint64 number = 0;
        if (!g_str_has_prefix(socks, prefix) ||
            !g_ascii_string_to_unsigned(socks + strlen(prefix), 10, 1, 65535, &number, NULL) ||
            number == (guint)app->port)
            return FALSE;
        app->proxy_config = g_strdup_printf("Socks5Proxy 127.0.0.1:%" G_GUINT64_FORMAT "\n", number);
        return TRUE;
    }
    const char *keys[] = { "https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY" };
    for (guint i = 0; i < G_N_ELEMENTS(keys); i++) {
        const char *value = g_getenv(keys[i]);
        g_autoptr(GUri) uri = value ? g_uri_parse(value, G_URI_FLAGS_NONE, NULL) : NULL;
        if (!uri || g_uri_get_userinfo(uri) || g_uri_get_port(uri) <= 0 ||
            g_uri_get_port(uri) == app->port ||
            (g_strcmp0(g_uri_get_host(uri), "127.0.0.1") && g_strcmp0(g_uri_get_host(uri), "localhost")))
            continue;
        const char *scheme = g_uri_get_scheme(uri);
        if (!g_strcmp0(scheme, "http"))
            app->proxy_config = g_strdup_printf("HTTPSProxy 127.0.0.1:%d\n", g_uri_get_port(uri));
        else if (!g_strcmp0(scheme, "socks5") || !g_strcmp0(scheme, "socks5h"))
            app->proxy_config = g_strdup_printf("Socks5Proxy 127.0.0.1:%d\n", g_uri_get_port(uri));
        if (app->proxy_config)
            break;
    }
    return TRUE;
}

int main(int argc, char **argv)
{
    gboolean print_version = FALSE;
    App app = { .port = 9050, .lock = -1, .check_interval = 15, .bootstrap_stall = 25 };
    GOptionEntry flags[] = {
        { "version", 0, 0, G_OPTION_ARG_NONE, &print_version, "Print the application version", NULL },
        { "port", 0, 0, G_OPTION_ARG_INT, &app.port, "Local SOCKS5 port", "PORT" },
        { "state", 0, 0, G_OPTION_ARG_FILENAME, &app.state, "Private state directory", "DIR" },
        { "bundle", 0, 0, G_OPTION_ARG_FILENAME, &app.bundle, "Tor Expert Bundle directory", "DIR" },
        { "check-interval", 0, G_OPTION_FLAG_HIDDEN, G_OPTION_ARG_INT, &app.check_interval, NULL, NULL },
        { "bootstrap-stall", 0, G_OPTION_FLAG_HIDDEN, G_OPTION_ARG_INT, &app.bootstrap_stall, NULL, NULL },
        { "country", 0, 0, G_OPTION_ARG_STRING, &app.country, "Moat country code (default ru)", "CC" },
        { "camera", 0, 0, G_OPTION_ARG_FILENAME, &app.device, "V4L2 camera", "DEVICE" },
        { "qr-file", 0, 0, G_OPTION_ARG_FILENAME, &app.qr_file, "Import a QR image at startup", "FILE" },
        { "connect", 0, 0, G_OPTION_ARG_NONE, &app.autoconnect, "Connect when the window opens", NULL },
        { "headless", 0, 0, G_OPTION_ARG_NONE, &app.headless, "Connect without a window", NULL },
        {0}
    };
    g_autoptr(GOptionContext) options = g_option_context_new(NULL);
    g_option_context_add_main_entries(options, flags, NULL);
    g_autoptr(GError) error = NULL;
    if (!g_option_context_parse(options, &argc, &argv, &error) || argc != 1 ||
        app.port < 1 || app.port > 65535 || app.check_interval < 1 || app.check_interval > 3600 || app.bootstrap_stall < 1 || app.bootstrap_stall > 90 ||
        (app.country && (strlen(app.country) != 2 || !g_ascii_islower(app.country[0]) ||
                         !g_ascii_islower(app.country[1])))) {
        g_printerr("%s\n", error ? error->message : "Invalid arguments");
        return 2;
    }
    if (print_version) {
        g_print("mostik-gui %s\n", MOSTIK_VERSION);
        return 0;
    }
    if (!configure_upstream(&app)) {
        g_printerr("A SOCKS upstream or fallback must use a different local 127.0.0.1 port.\n");
        return 2;
    }
    g_autofree char *binary = g_file_read_link("/proc/self/exe", NULL);
    app.home = g_path_get_dirname(binary ? binary : argv[0]);
    app.prefix = g_path_get_dirname(app.home);
    if (app.bundle) {
        char *absolute = g_canonicalize_filename(app.bundle, NULL);
        g_free(app.bundle);
        app.bundle = absolute;
    } else {
        g_autofree char *bundle = g_build_filename(app.home, "bundle", NULL);
        g_autofree char *tor = g_build_filename(bundle, "tor", "tor", NULL);
        if (g_file_test(tor, G_FILE_TEST_IS_EXECUTABLE))
            app.bundle = g_steal_pointer(&bundle);
    }
    if (app.state) {
        char *absolute = g_canonicalize_filename(app.state, NULL);
        g_free(app.state);
        app.state = absolute;
    } else {
        app.state = g_build_filename(g_get_user_state_dir(), "mostik-gui", NULL);
    }
    if (!app.device)
        app.device = g_strdup("/dev/video0");
    if (!app.country)
        app.country = g_strdup("ru");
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
    app.saved = g_build_filename(app.state, "bridges", NULL);
    app.auto_saved = g_build_filename(app.state, "bridges-auto", NULL);
    app.choice_path = g_build_filename(app.state, "bridge-source", NULL);
    g_autofree char *choice = NULL;
    if (g_file_get_contents(app.choice_path, &choice, NULL, NULL))
        app.prefer_auto = !g_strcmp0(choice, "automatic\n");
    app.bridge_success = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    app.control_path = g_build_filename(app.state, "control", NULL);
    if (strlen(app.control_path) >= 104)
        g_clear_pointer(&app.control_path, g_free);
    app.cookie_path = g_build_filename(app.state, "control-cookie", NULL);
    app.config = g_build_filename(app.state, "torrc", NULL);
    app.network = g_network_monitor_get_default();
    app.network_available = g_network_monitor_get_network_available(app.network);
    app.network_signal = g_signal_connect(app.network, "network-changed", G_CALLBACK(network_changed), &app);
    guint term = g_unix_signal_add(SIGTERM, signal_exit, &app);
    guint interrupt = g_unix_signal_add(SIGINT, signal_exit, &app);
    if (app.headless) {
        app.loop = g_main_loop_new(NULL, FALSE);
        if (app.qr_file) {
            if (port_available(&app)) {
                app.wanted = TRUE;
                start_qr(&app, app.qr_file);
            }
        } else {
            connect_selected(&app, PICK_DEFAULT);
        }
        if (!app.quitting)
            g_main_loop_run(app.loop);
        g_main_loop_unref(app.loop);
    } else {
        g_setenv("GSK_RENDERER", "cairo", FALSE);
        app.gui = gtk_application_new("io.github.balsammist.Mostik", G_APPLICATION_NON_UNIQUE);
        g_signal_connect(app.gui, "activate", G_CALLBACK(activate), &app);
        g_application_run(G_APPLICATION(app.gui), 1, argv);
        g_object_unref(app.gui);
    }
    g_source_remove(term);
    g_source_remove(interrupt);
    g_signal_handler_disconnect(app.network, app.network_signal);
    close(app.lock);
    g_free(app.home);
    g_free(app.prefix);
    g_free(app.bundle);
    g_free(app.state);
    g_free(app.saved);
    g_free(app.control_path);
    g_free(app.cookie_path);
    g_free(app.choice_path);
    g_clear_pointer(&app.bridge_status, g_hash_table_unref);
    g_hash_table_unref(app.bridge_success);
    g_free(app.auto_saved);
    g_free(app.active_bridges);
    g_free(app.proxy_config);
    g_free(app.config);
    g_free(app.device);
    g_free(app.country);
    g_free(app.qr_file);
    g_free(app.last_ok);
    g_queue_clear_full(&app.log, g_free);
    return app.failed ? 1 : 0;
}
