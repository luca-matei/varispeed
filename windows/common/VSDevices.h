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
    std::wstring id;        // WASAPI endpoint ID, or asio:{CLSID}
    std::wstring name;      // e.g. "Speakers (Focusrite USB Audio)", or "Focusrite USB ASIO"
    int channels = 2;       // ASIO: as the driver last reported them, or 2 if never opened
    bool asio = false;
};

// The active output devices, and Windows' current default output (read only, never changed).
// The calling thread must have initialized COM.
std::vector<OutputDeviceInfo> ListOutputDevices(std::wstring *defaultId);

// The installed (64-bit) ASIO drivers, Varispeed's own excepted.
std::vector<OutputDeviceInfo> ListAsioDrivers();

// An ASIO driver's CLSID from an output ID ("asio:{...}"); false if it isn't one.
bool AsioClsid(const std::wstring &id, CLSID *clsid);

std::wstring DeviceFriendlyName(IMMDevice *device);

// Seconds on the QueryPerformanceCounter clock: the driver's time base.
double Now();

// Narrow/wide conversion (UTF-8).
std::string ToUtf8(const std::wstring &s);
std::wstring FromUtf8(const std::string &s);

}  // namespace vs
