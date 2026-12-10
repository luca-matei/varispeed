// Varispeed for Windows: plays the Bridge on a real output device through WASAPI (shared mode,
// event driven, low-latency periods where Windows offers them).
#pragma once

#include "../common/VSDevices.h"
#include "../core/VSCore.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <string>
#include <thread>

namespace vs {

class WasapiOutput {
public:
    WasapiOutput() = default;
    ~WasapiOutput() { stop(); }

    // deviceId: a WASAPI endpoint ID, or empty for Windows' default output. leftChannel is
    // 0-based; the right channel is the next one. Returns false and sets error() on failure.
    bool start(const std::wstring &deviceId, int leftChannel, Bridge *bridge, const Ramp *ramp);
    void stop();

    bool running() const { return running_.load(); }
    bool failed() const { return failed_.load(); }      // stopped by itself (device unplugged...)
    std::wstring error() const;
    std::wstring deviceName() const { return name_; }
    double sampleRate() const { return rate_; }
    double latencySeconds() const { return latency_; }  // the device's own buffering

private:
    void run(HANDLE ready);
    void fail(const wchar_t *message);

    std::wstring deviceId_, name_;
    int leftChannel_ = 0;
    Bridge *bridge_ = nullptr;
    const Ramp *ramp_ = nullptr;
    std::thread thread_;
    HANDLE stopEvent_ = nullptr, readyEvent_ = nullptr;
    std::atomic<bool> running_{false}, failed_{false};
    const wchar_t *error_ = nullptr;         // static strings only
    double rate_ = 0, latency_ = 0;
};

}  // namespace vs
