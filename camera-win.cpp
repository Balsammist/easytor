#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <algorithm>
#include <vector>
#include "camera-win.h"
#include "camera-frame.h"

using Microsoft::WRL::ComPtr;

static ComPtr<IMFMediaSource> open_camera(unsigned index)
{
    ComPtr<IMFAttributes> attributes;
    IMFActivate **devices = nullptr;
    UINT32 count = 0;
    ComPtr<IMFMediaSource> source;
    if (FAILED(MFCreateAttributes(&attributes, 1)) ||
        FAILED(attributes->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                                   MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) ||
        FAILED(MFEnumDeviceSources(attributes.Get(), &devices, &count)))
        return source;
    if (index < count)
        devices[index]->ActivateObject(IID_PPV_ARGS(&source));
    for (UINT32 i = 0; i < count; i++)
        devices[i]->Release();
    CoTaskMemFree(devices);
    return source;
}

static void prefer_hd_input(IMFSourceReader *reader)
{
    for (DWORD i = 0;; i++) {
        ComPtr<IMFMediaType> candidate;
        if (FAILED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &candidate)))
            return;
        UINT32 width, height;
        if (SUCCEEDED(MFGetAttributeSize(candidate.Get(), MF_MT_FRAME_SIZE, &width, &height)) &&
            width == CAMERA_WIDTH && height == CAMERA_HEIGHT &&
            SUCCEEDED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, candidate.Get())))
            return;
    }
}

static void read_frames(IMFMediaSource *source, bool prefer_hd,
                        const std::function<bool(const guint8 *)> &frame)
{
    ComPtr<IMFAttributes> options;
    ComPtr<IMFSourceReader> reader;
    ComPtr<IMFMediaType> rgb, format;
    constexpr DWORD stream = MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    if (FAILED(MFCreateAttributes(&options, 1)) ||
        FAILED(options->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE)) ||
        FAILED(MFCreateSourceReaderFromMediaSource(source, options.Get(), &reader)) ||
        FAILED(MFCreateMediaType(&rgb)) ||
        FAILED(rgb->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
        FAILED(rgb->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32)))
        return;
    if (prefer_hd)
        prefer_hd_input(reader.Get());
    UINT32 width, height;
    if (FAILED(reader->SetCurrentMediaType(stream, nullptr, rgb.Get())) ||
        FAILED(reader->GetCurrentMediaType(stream, &format)) ||
        FAILED(MFGetAttributeSize(format.Get(), MF_MT_FRAME_SIZE, &width, &height)) ||
        !width || !height || width > 16384 || height > 16384)
        return;
    UINT32 encoded_stride;
    LONG default_stride;
    if (SUCCEEDED(format->GetUINT32(MF_MT_DEFAULT_STRIDE, &encoded_stride)))
        default_stride = static_cast<LONG>(encoded_stride);
    else if (FAILED(MFGetStrideForBitmapInfoHeader(MFVideoFormat_RGB32.Data1, width, &default_stride)))
        return;
    const double ratio = std::min(double(CAMERA_WIDTH) / width, double(CAMERA_HEIGHT) / height);
    const unsigned out_w = std::max(1u, unsigned(width * ratio));
    const unsigned out_h = std::max(1u, unsigned(height * ratio));
    const unsigned left = (CAMERA_WIDTH - out_w) / 2;
    const unsigned top = (CAMERA_HEIGHT - out_h) / 2;
    std::vector<guint8> pixels(CAMERA_FRAME_SIZE);
    const gint64 end = g_get_monotonic_time() + 60 * G_TIME_SPAN_SECOND;
    gint64 next_frame = 0;
    while (g_get_monotonic_time() < end) {
        DWORD flags;
        ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(stream, 0, nullptr, &flags, nullptr, &sample)) ||
            flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM |
                     MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))
            break;
        const gint64 now = g_get_monotonic_time();
        if (!sample || now < next_frame)
            continue;
        next_frame = now + G_TIME_SPAN_SECOND / 8;
        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMF2DBuffer> buffer2d;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer)))
            break;
        BYTE *data;
        LONG pitch = default_stride;
        DWORD length = 0;
        const bool two_dimensional = SUCCEEDED(buffer.As(&buffer2d));
        if (two_dimensional ? FAILED(buffer2d->Lock2D(&data, &pitch)) :
            FAILED(buffer->Lock(&data, nullptr, &length)))
            break;
        const size_t row_bytes = pitch < 0 ? -int64_t(pitch) : pitch;
        const bool readable = row_bytes >= width * 4 &&
            (two_dimensional || row_bytes * (height - 1) + width * 4 <= length);
        if (readable) {
            if (!two_dimensional && pitch < 0)
                data += row_bytes * (height - 1);
            for (unsigned y = 0; y < out_h; y++) {
                const auto *src = data + int64_t(y * height / out_h) * pitch;
                auto *dst = pixels.data() + ((y + top) * CAMERA_WIDTH + left) * 3;
                for (unsigned x = 0; x < out_w; x++, dst += 3) {
                    const auto *bgr = src + (x * width / out_w) * 4;
                    dst[0] = bgr[2];
                    dst[1] = bgr[1];
                    dst[2] = bgr[0];
                }
            }
        }
        if (two_dimensional)
            buffer2d->Unlock2D();
        else
            buffer->Unlock();
        if (!readable || !frame(pixels.data()))
            break;
    }
}

void camera_windows_capture(const char *device, bool prefer_hd,
                            const std::function<bool(const guint8 *)> &frame)
{
    guint64 index = 0;
    if (g_strcmp0(device, "default") && !g_ascii_string_to_unsigned(device, 10, 0, 255, &index, nullptr))
        return;
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
        return;
    if (SUCCEEDED(MFStartup(MF_VERSION))) {
        auto source = open_camera(index);
        if (source) {
            read_frames(source.Get(), prefer_hd, frame);
            source->Shutdown();
            source.Reset();
        }
        MFShutdown();
    }
    CoUninitialize();
}
