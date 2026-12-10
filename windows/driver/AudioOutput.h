// Varispeed for Windows: where the driver plays the Bridge.
//
//   WasapiOutput   any Windows output device, through Windows' mixer (shared mode) or, for less
//                  latency, on its own (exclusive mode: other apps can't use the device then).
//   AsioOutput     your audio interface's own ASIO driver, loaded inside the DAW next to
//                  Varispeed's: the lowest latency there is.
#pragma once

#include "../core/VSCore.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vs {

struct OutputRequest {
    std::wstring deviceId;            // WASAPI endpoint ID, asio:{CLSID}, or empty: Windows' default
    int leftChannel = 0;              // 0-based; the right channel is the next one
    bool exclusive = false;           // WASAPI only
    double preferredRate = 48000;     // the DAW's rate, if the device has a choice
};

class AudioOutput {
public:
    virtual ~AudioOutput() = default;

    // Starts playing the Bridge. Returns false and sets error() on failure.
    virtual bool start(const OutputRequest &request, Bridge *bridge, const Ramp *ramp) = 0;
    virtual void stop() = 0;

    virtual bool running() const = 0;
    virtual bool failed() const = 0;               // stopped by itself (unplugged, reset...)
    virtual std::wstring error() const = 0;
    virtual std::wstring deviceName() const = 0;
    virtual double sampleRate() const = 0;
    virtual uint32_t bufferFrames() const = 0;     // the device's own buffer (period)
    virtual double latencySeconds() const = 0;     // from leaving our buffer to the speaker
    virtual int32_t kind() const = 0;              // OutputKind
    virtual std::vector<std::wstring> channelNames() const = 0;
    // Failed, but asked to be restarted right away (the device's driver reset itself).
    virtual bool wantsRestart() const { return false; }
};

// The right kind of output for a device ID (not started).
std::unique_ptr<AudioOutput> MakeOutput(const std::wstring &deviceId);

}  // namespace vs
