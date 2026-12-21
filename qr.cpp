#include "bridges.h"
#include "camera-frame.h"
#include <ZXing/ReadBarcode.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <csignal>
#ifdef G_OS_WIN32
#include <glib/gwin32.h>
#include <fcntl.h>
#include <io.h>
#include "camera-win.h"
#else
#include <sys/prctl.h>
#include <unistd.h>
#endif
#include <cstdio>
#include <memory>
#include <glib/gstdio.h>
#include <sys/stat.h>

static char *decode(const ZXing::ImageView &image, bool exhaustive)
{
    auto options = ZXing::ReaderOptions()
        .formats(ZXing::BarcodeFormat::QRCode)
        .tryRotate(true).tryInvert(true).tryDownscale(true).tryHarder(true)
        .textMode(ZXing::TextMode::Plain);
    g_autoptr(GString) lines = g_string_new(nullptr);
    auto collect = [&](const ZXing::ImageView &area, const ZXing::ReaderOptions &reader) {
        for (const auto &result : ZXing::ReadBarcodes(area, reader)) {
            if (!result.isValid())
                continue;
            auto text = result.text();
            if (text.find('\0') != std::string::npos)
                continue;
            g_autofree char *bridges = bridges_from_qr(text.c_str());
            if (bridges)
                g_string_append(lines, bridges);
        }
    };
    collect(image, options);
    if (exhaustive && !lines->len)
        collect(image, ZXing::ReaderOptions(options).binarizer(ZXing::Binarizer::GlobalHistogram));
    if (!lines->len)
        collect(image, ZXing::ReaderOptions(options).tryDownscale(false));
    if (exhaustive && !lines->len && std::max(image.width(), image.height()) > 1200) {
        int width = image.width() * 2 / 3, height = image.height() * 2 / 3;
        for (int x : {0, image.width() - width})
            for (int y : {0, image.height() - height})
                collect(image.cropped(x, y, width, height), options);
    }
    return bridges_parse(lines->str);
}

static bool packet(char type, const void *payload, guint32 size);

static int scan_image(const char *path, bool framed = false)
{
    GStatBuf info;
    int width, height;
    if (g_stat(path, &info) || !S_ISREG(info.st_mode) || info.st_size > 40 * 1024 * 1024 ||
        !gdk_pixbuf_get_file_info(path, &width, &height) || width < 1 || height < 1 ||
        (guint64)width * height > 50000000)
        return 2;
    g_autoptr(GdkPixbuf) loaded = gdk_pixbuf_new_from_file(path, nullptr);
    if (!loaded)
        return 2;
    g_autoptr(GdkPixbuf) pixels = gdk_pixbuf_apply_embedded_orientation(loaded);
    const auto format = gdk_pixbuf_get_has_alpha(pixels) ? ZXing::ImageFormat::RGBA : ZXing::ImageFormat::RGB;
    ZXing::ImageView image(gdk_pixbuf_read_pixels(pixels), gdk_pixbuf_get_width(pixels),
                         gdk_pixbuf_get_height(pixels), format, gdk_pixbuf_get_rowstride(pixels));
    g_autofree char *result = decode(image, true);
    if (!result)
        return 1;
    return (framed ? packet('B', result, strlen(result)) : fputs(result, stdout) != EOF) ? 0 : 2;
}

static bool packet(char type, const void *payload, guint32 size)
{
    guint32 network_size = GUINT32_TO_BE(size);
    return putchar(type) != EOF && fwrite(&network_size, 1, 4, stdout) == 4 &&
           fwrite(payload, 1, size, stdout) == size && fflush(stdout) == 0;
}

#ifndef G_OS_WIN32
static void stop_with_parent(gpointer data)
{
    pid_t parent = GPOINTER_TO_INT(data);
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
        _exit(1);
}

static int scan_camera(const char *device, bool test_video, bool high_resolution)
{
    constexpr gsize frame_size = CAMERA_FRAME_SIZE;
    const bool synthetic_qr = test_video && strcmp(device, "test-pattern");
    g_autoptr(GPtrArray) args = g_ptr_array_new();
    auto add = [&](std::initializer_list<const char *> values) {
        for (const auto *value : values)
            g_ptr_array_add(args, const_cast<char *>(value));
    };
    add({"ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin"});
    if (synthetic_qr)
        add({"-loop", "1"});
    else if (test_video)
        add({"-f", "lavfi"});
    else {
        add({"-f", "v4l2"});
        if (high_resolution)
            add({"-input_format", "mjpeg", "-video_size", "1920x1080"});
    }
    add({"-i", test_video && !synthetic_qr ? "testsrc=size=1920x1080:rate=8" : device,
         "-an", "-t", test_video ? "2" : "60",
         "-vf", "fps=8,scale=1920:1080:force_original_aspect_ratio=decrease,pad=1920:1080:(ow-iw)/2:(oh-ih)/2",
         "-c:v", "rawvideo", "-threads", "1", "-pix_fmt", "rgb24", "-f", "rawvideo", "pipe:1", nullptr});
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE));
    g_subprocess_launcher_set_child_setup(launcher, stop_with_parent, GINT_TO_POINTER(getpid()), nullptr);
    g_autoptr(GSubprocess) camera = g_subprocess_launcher_spawnv(launcher, reinterpret_cast<const char *const *>(args->pdata), nullptr);
    if (!camera)
        return 2;
    alarm(test_video ? 8 : 65);
    GInputStream *stream = g_subprocess_get_stdout_pipe(camera);
    g_autofree guchar *rgb = static_cast<guchar *>(g_malloc(frame_size));
    int status = 2;
    unsigned frame = 0;
    for (;;) {
        gsize length = 0;
        if (!g_input_stream_read_all(stream, rgb, frame_size, &length, nullptr, nullptr) || length != frame_size)
            break;
        status = 1;
        if (!packet('F', rgb, frame_size))
            break;
        if (++frame % 2 == 0) {
            ZXing::ImageView image(rgb, CAMERA_WIDTH, CAMERA_HEIGHT, ZXing::ImageFormat::RGB);
            g_autofree char *result = decode(image, frame % 8 == 0);
            if (result) {
                status = packet('B', result, strlen(result)) ? 0 : 2;
                break;
            }
        }
    }
    g_subprocess_force_exit(camera);
    g_subprocess_wait(camera, nullptr, nullptr);
    alarm(0);
    return status;
}

#else
static int scan_camera(const char *device, bool test_video, bool high_resolution)
{
    if (test_video) {
        if (!strcmp(device, "test-pattern"))
            return 1;
        return scan_image(device, true);
    }
    unsigned frame = 0;
    int status = 2;
    camera_windows_capture(device, high_resolution, [&](const guint8 *rgb) {
        status = 1;
        if (!packet('F', rgb, CAMERA_FRAME_SIZE))
            return false;
        if (++frame % 2)
            return true;
        ZXing::ImageView image(rgb, CAMERA_WIDTH, CAMERA_HEIGHT, ZXing::ImageFormat::RGB);
        g_autofree char *result = decode(image, frame % 8 == 0);
        if (!result)
            return true;
        status = packet('B', result, strlen(result)) ? 0 : 2;
        return false;
    });
    return status;
}
#endif

int main(int argc, char **argv)
{
#ifdef G_OS_WIN32
    _setmode(_fileno(stdout), _O_BINARY);
    g_auto(GStrv) utf8_argv = g_win32_get_command_line();
    argc = g_strv_length(utf8_argv);
    argv = utf8_argv;
#endif
    if (argc != 3)
        return 2;
    if (!strcmp(argv[1], "image"))
        return scan_image(argv[2]);
    if (!strcmp(argv[1], "camera"))
        {
        int status = scan_camera(argv[2], false, true);
        return status == 2 ? scan_camera(argv[2], false, false) : status;
    }
    if (!strcmp(argv[1], "camera-test"))
        return scan_camera(argv[2], true, false);
    return 2;
}
