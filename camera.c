#include "camera.h"

struct CameraScan {
    GtkWindow *window;
    GtkPicture *picture;
    GtkLabel *status;
    GSubprocess *child;
    GInputStream *stream;
    CameraDone done;
    gpointer data;
    gboolean cancelled;
    char *result;
    unsigned char header[5];
    guchar *payload;
    guint32 size;
};

static void read_header(CameraScan *scan);

void camera_scan_cancel(CameraScan *scan)
{
    scan->cancelled = TRUE;
    gtk_widget_set_visible(GTK_WIDGET(scan->window), FALSE);
    g_subprocess_force_exit(scan->child);
}

static gboolean close_camera(GtkWindow *window, gpointer data)
{
    (void)window;
    camera_scan_cancel(data);
    return TRUE;
}

static void camera_exit(GObject *source, GAsyncResult *result, gpointer data)
{
    CameraScan *scan = data;
    g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
    int status = g_subprocess_get_if_exited(scan->child) ? g_subprocess_get_exit_status(scan->child) : 2;
    gtk_window_destroy(scan->window);
    scan->done(scan->data, scan->result, scan->cancelled, status);
    g_object_unref(scan->child);
    g_free(scan->result);
    g_free(scan->payload);
    g_free(scan);
}

static void read_packet(GObject *source, GAsyncResult *result, gpointer data)
{
    CameraScan *scan = data;
    gsize length = 0;
    if (!g_input_stream_read_all_finish(G_INPUT_STREAM(source), result, &length, NULL) ||
        length != scan->size || scan->cancelled) {
        g_subprocess_force_exit(scan->child);
        g_subprocess_wait_async(scan->child, NULL, camera_exit, scan);
        return;
    }
    if (scan->header[0] == 'F') {
        g_autoptr(GBytes) pixels = g_bytes_new_take(g_steal_pointer(&scan->payload), scan->size);
        g_autoptr(GdkTexture) frame = gdk_memory_texture_new(640, 480, GDK_MEMORY_R8G8B8, pixels, 640 * 3);
        gtk_picture_set_paintable(scan->picture, GDK_PAINTABLE(frame));
        gtk_label_set_text(scan->status, "Fit the entire QR code in the frame.");
    } else {
        g_free(scan->result);
        scan->result = g_strndup((const char *)scan->payload, scan->size);
        g_clear_pointer(&scan->payload, g_free);
    }
    read_header(scan);
}

static void header_received(GObject *source, GAsyncResult *result, gpointer data)
{
    CameraScan *scan = data;
    gsize length = 0;
    if (!g_input_stream_read_all_finish(G_INPUT_STREAM(source), result, &length, NULL) || !length) {
        g_subprocess_wait_async(scan->child, NULL, camera_exit, scan);
        return;
    }
    guint32 network_size;
    memcpy(&network_size, scan->header + 1, 4);
    scan->size = GUINT32_FROM_BE(network_size);
    gboolean frame = scan->header[0] == 'F' && scan->size == 640 * 480 * 3;
    gboolean bridge = scan->header[0] == 'B' && scan->size > 0 && scan->size <= 32768;
    if (length != sizeof scan->header || (!frame && !bridge) || scan->cancelled) {
        g_subprocess_force_exit(scan->child);
        g_subprocess_wait_async(scan->child, NULL, camera_exit, scan);
        return;
    }
    scan->payload = g_malloc(scan->size);
    g_input_stream_read_all_async(scan->stream, scan->payload, scan->size,
                                  G_PRIORITY_DEFAULT, NULL, read_packet, scan);
}

static void read_header(CameraScan *scan)
{
    g_input_stream_read_all_async(scan->stream, scan->header, sizeof scan->header,
                                  G_PRIORITY_DEFAULT, NULL, header_received, scan);
}

CameraScan *camera_scan_start(GtkWindow *parent, const char *helper, const char *device,
                              CameraDone done, gpointer data)
{
    gboolean test = !strcmp(device, "test-pattern");
    GSubprocess *child = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                        NULL, helper, test ? "camera-test" : "camera", device, NULL);
    if (!child)
        return NULL;
    CameraScan *scan = g_new0(CameraScan, 1);
    scan->child = child;
    scan->stream = g_subprocess_get_stdout_pipe(child);
    scan->data = data;
    scan->done = done;
    scan->window = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(scan->window, "Camera · Mostik");
    gtk_window_set_default_size(scan->window, 520, 460);
    gtk_window_set_transient_for(scan->window, parent);
    gtk_window_set_modal(scan->window, TRUE);
    gtk_widget_add_css_class(GTK_WIDGET(scan->window), "mostik-gui");
    g_signal_connect(scan->window, "close-request", G_CALLBACK(close_camera), scan);
    GtkBox *body = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 12));
    gtk_widget_add_css_class(GTK_WIDGET(body), "body");
    gtk_window_set_child(scan->window, GTK_WIDGET(body));
    scan->status = GTK_LABEL(gtk_label_new("Starting camera…"));
    gtk_label_set_wrap(scan->status, TRUE);
    gtk_box_append(body, GTK_WIDGET(scan->status));
    scan->picture = GTK_PICTURE(gtk_picture_new());
    gtk_picture_set_content_fit(scan->picture, GTK_CONTENT_FIT_CONTAIN);
    gtk_widget_set_size_request(GTK_WIDGET(scan->picture), 320, 240);
    gtk_widget_set_vexpand(GTK_WIDGET(scan->picture), TRUE);
    gtk_box_append(body, GTK_WIDGET(scan->picture));
    GtkWidget *cancel = gtk_button_new_with_label("Cancel");
    gtk_widget_add_css_class(cancel, "outlined");
    gtk_box_append(body, cancel);
    g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(camera_scan_cancel), scan);
    gtk_window_present(scan->window);
    read_header(scan);
    return scan;
}
