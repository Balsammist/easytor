#include "bridges.h"
#include <ZXing/ReadBarcode.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <csignal>
#include <sys/prctl.h>
#include <unistd.h>
#include <cstdio>
#include <memory>
#include <sys/stat.h>

static char *decode(const ZXing::ImageView &image, bool exhaustive)
{
    auto options = ZXing::ReaderOptions()
        .formats(ZXing::BarcodeFormat::QRCode)
        .tryRotate(true).tryInvert(true).tryDownscale(true).tryHarder(exhaustive)
        .textMode(ZXing::TextMode::Plain);
    g_autoptr(GString) lines = g_string_new(nullptr);
    auto collect = [&](const ZXing::ImageView &area) {
        for (const auto &result : ZXing::ReadBarcodes(area, options)) {
            if (!result.isValid())
                continue;
            auto text = result.text();
            if (text.find('\0') != std::string::npos)
                continue;
            g_autofree char *bridges = bridges_parse(text.c_str());
            if (bridges)
                g_string_append(lines, bridges);
        }
    };
    collect(image);
    if (exhaustive && !lines->len && std::max(image.width(), image.height()) > 1200) {
        int width = image.width() * 2 / 3, height = image.height() * 2 / 3;
        for (int x : {0, image.width() - width})
            for (int y : {0, image.height() - height})
                collect(image.cropped(x, y, width, height));
    }
    return bridges_parse(lines->str);
}

static int scan_image(const char *path)
{
    struct stat info;
    int width, height;
    if (stat(path, &info) || !S_ISREG(info.st_mode) || info.st_size > 40 * 1024 * 1024 ||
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
    return fputs(result, stdout) == EOF ? 2 : 0;
}

static bool packet(char type, const void *payload, guint32 size)
{
    guint32 network_size = GUINT32_TO_BE(size);
    return putchar(type) != EOF && fwrite(&network_size, 1, 4, stdout) == 4 &&
           fwrite(payload, 1, size, stdout) == size && fflush(stdout) == 0;
}

static void stop_with_parent(gpointer data)
{
    pid_t parent = GPOINTER_TO_INT(data);
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
        _exit(1);
}

static int scan_camera(const char *device, bool test_video)
{
    constexpr gsize frame_size = 640 * 480 * 3;
    const bool synthetic_qr = test_video && strcmp(device, "test-pattern");
    const char *args[] = {
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin",
        test_video ? (synthetic_qr ? "-loop" : "-f") : "-f",
        test_video ? (synthetic_qr ? "1" : "lavfi") : "v4l2",
        "-i", test_video && !synthetic_qr ? "testsrc=size=640x480:rate=12" : device,
        "-an", "-t", test_video ? "2" : "60",
        "-vf", "fps=12,scale=640:480:force_original_aspect_ratio=decrease,pad=640:480:(ow-iw)/2:(oh-ih)/2",
        "-c:v", "rawvideo", "-threads", "1", "-pix_fmt", "rgb24", "-f", "rawvideo", "pipe:1", nullptr
    };
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE));
    g_subprocess_launcher_set_child_setup(launcher, stop_with_parent, GINT_TO_POINTER(getpid()), nullptr);
    g_autoptr(GSubprocess) camera = g_subprocess_launcher_spawnv(launcher, args, nullptr);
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
        if (++frame % 3 == 0) {
            ZXing::ImageView image(rgb, 640, 480, ZXing::ImageFormat::RGB);
            g_autofree char *result = decode(image, false);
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

int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    if (!strcmp(argv[1], "image"))
        return scan_image(argv[2]);
    if (!strcmp(argv[1], "camera"))
        return scan_camera(argv[2], false);
    if (!strcmp(argv[1], "camera-test"))
        return scan_camera(argv[2], true);
    return 2;
}
