// Varispeed for Windows: output devices and the clock, shared by the driver and the app.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>
#include <vector>

struct IMMDevice;

namespace vs {

struct OutputDeviceInfo {
    std::wstring id;        // WASAPI endpoint ID
    std::wstring name;      // e.g. "Speakers (Focusrite USB Audio)"
    int channels = 2;
};

// The active output devices, and Windows' current default output (read only, never changed).
// The calling thread must have initialized COM.
std::vector<OutputDeviceInfo> ListOutputDevices(std::wstring *defaultId);

std::wstring DeviceFriendlyName(IMMDevice *device);

// Seconds on the QueryPerformanceCounter clock: the driver's time base.
double Now();

// Narrow/wide conversion (UTF-8).
std::string ToUtf8(const std::wstring &s);
std::wstring FromUtf8(const std::string &s);

}  // namespace vs
