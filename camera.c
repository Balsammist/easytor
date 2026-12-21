#include "camera.h"
#include "camera-frame.h"
#include "language.h"
#include "bridges.h"
#ifndef G_OS_WIN32
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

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
#ifndef G_OS_WIN32
    int device_fd;
    int sharpness, exposure_mode, exposure_time;
    gboolean changed_sharpness, changed_exposure;
    guint frames;
#endif
};

#ifndef G_OS_WIN32
static gboolean read_control(int fd, guint32 id, int *value)
{
    struct v4l2_control control = { .id = id };
    if (ioctl(fd, VIDIOC_G_CTRL, &control) < 0)
        return FALSE;
    *value = control.value;
    return TRUE;
}

static gboolean set_control(int fd, guint32 id, int value)
{
    struct v4l2_control control = { .id = id, .value = value };
    return ioctl(fd, VIDIOC_S_CTRL, &control) == 0;
}

static void restore_exposure(CameraScan *scan)
{
    if (!scan->changed_exposure)
        return;
    set_control(scan->device_fd, V4L2_CID_EXPOSURE_ABSOLUTE, scan->exposure_time);
    set_control(scan->device_fd, V4L2_CID_EXPOSURE_AUTO, scan->exposure_mode);
    scan->changed_exposure = FALSE;
}

static void try_short_exposure(CameraScan *scan)
{
    struct v4l2_queryctrl bounds = { .id = V4L2_CID_EXPOSURE_ABSOLUTE };
    int fd = scan->device_fd;
    if (!read_control(fd, V4L2_CID_EXPOSURE_AUTO, &scan->exposure_mode) ||
        !read_control(fd, V4L2_CID_EXPOSURE_ABSOLUTE, &scan->exposure_time) ||
        ioctl(fd, VIDIOC_QUERYCTRL, &bounds) < 0 ||
        !set_control(fd, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL))
        return;
    scan->changed_exposure = TRUE;
    int exposure = CLAMP(100, bounds.minimum, bounds.maximum);
    if (!set_control(fd, V4L2_CID_EXPOSURE_ABSOLUTE, exposure))
        restore_exposure(scan);
}

#endif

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
#ifndef G_OS_WIN32
    if (scan->device_fd >= 0) {
        restore_exposure(scan);
        if (scan->changed_sharpness)
            set_control(scan->device_fd, V4L2_CID_SHARPNESS, scan->sharpness);
        close(scan->device_fd);
    }
#endif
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
#ifndef G_OS_WIN32
        if (scan->device_fd >= 0) {
            scan->frames++;
            if (scan->frames % 48 == 12)
                try_short_exposure(scan);
            else if (scan->frames % 48 == 36)
                restore_exposure(scan);
        }
#endif
        g_autoptr(GBytes) pixels = g_bytes_new_take(g_steal_pointer(&scan->payload), scan->size);
        g_autoptr(GdkTexture) frame = gdk_memory_texture_new(CAMERA_WIDTH, CAMERA_HEIGHT, GDK_MEMORY_R8G8B8, pixels, CAMERA_WIDTH * 3);
        gtk_picture_set_paintable(scan->picture, GDK_PAINTABLE(frame));
        gtk_label_set_text(scan->status, tr("Fit the entire QR code in the frame."));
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
    gboolean frame = scan->header[0] == 'F' && scan->size == CAMERA_FRAME_SIZE;
    gboolean bridge = scan->header[0] == 'B' && scan->size > 0 && scan->size <= BRIDGE_INPUT_LIMIT;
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
#ifndef G_OS_WIN32
    scan->device_fd = test ? -1 : open(device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (scan->device_fd >= 0) {
        struct v4l2_queryctrl bounds = { .id = V4L2_CID_SHARPNESS };
        if (ioctl(scan->device_fd, VIDIOC_QUERYCTRL, &bounds) == 0 &&
            read_control(scan->device_fd, V4L2_CID_SHARPNESS, &scan->sharpness) &&
            scan->sharpness > bounds.default_value) {
            scan->changed_sharpness = set_control(scan->device_fd, V4L2_CID_SHARPNESS, bounds.default_value);
        }
    }
#endif
    scan->child = child;
    scan->stream = g_subprocess_get_stdout_pipe(child);
    scan->data = data;
    scan->done = done;
    scan->window = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(scan->window, tr("Camera · Mostik"));
    gtk_window_set_default_size(scan->window, 520, 460);
    gtk_window_set_transient_for(scan->window, parent);
    gtk_window_set_modal(scan->window, TRUE);
    gtk_widget_add_css_class(GTK_WIDGET(scan->window), "mostik-gui");
    g_signal_connect(scan->window, "close-request", G_CALLBACK(close_camera), scan);
    GtkBox *body = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 12));
    gtk_widget_add_css_class(GTK_WIDGET(body), "body");
    gtk_window_set_child(scan->window, GTK_WIDGET(body));
    scan->status = GTK_LABEL(gtk_label_new(tr("Starting camera…")));
    gtk_label_set_wrap(scan->status, TRUE);
    gtk_box_append(body, GTK_WIDGET(scan->status));
    scan->picture = GTK_PICTURE(gtk_picture_new());
    gtk_picture_set_content_fit(scan->picture, GTK_CONTENT_FIT_CONTAIN);
    gtk_widget_set_size_request(GTK_WIDGET(scan->picture), 320, 240);
    gtk_widget_set_vexpand(GTK_WIDGET(scan->picture), TRUE);
    gtk_box_append(body, GTK_WIDGET(scan->picture));
    GtkWidget *cancel = gtk_button_new_with_label(tr("Cancel"));
    gtk_widget_add_css_class(cancel, "outlined");
    gtk_box_append(body, cancel);
    g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(camera_scan_cancel), scan);
    gtk_window_present(scan->window);
    read_header(scan);
    return scan;
}
