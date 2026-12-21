#pragma once
#include <functional>
#include <glib.h>

void camera_windows_capture(const char *device, bool prefer_hd,
                            const std::function<bool(const guint8 *)> &frame);
