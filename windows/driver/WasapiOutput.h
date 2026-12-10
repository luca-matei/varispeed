// Varispeed for Windows: plays the Bridge on a Windows output device through WASAPI, event
// driven. Shared mode goes through Windows' mixer (low-latency periods where Windows offers
// them); exclusive mode takes the device for itself, with its smallest period.
#pragma once

#include "../common/VSDevices.h"
#include "AudioOutput.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace vs {

class WasapiOutput : public AudioOutput {
public:
    WasapiOutput() = default;
    ~WasapiOutput() override { stop(); }

    bool start(const OutputRequest &request, Bridge *bridge, const Ramp *ramp) override;
    void stop() override;

    bool running() const override { return running_.load(); }
    bool failed() const override { return failed_.load(); }
    std::wstring error() const override;
    std::wstring deviceName() const override { return name_; }
    double sampleRate() const override { return rate_; }
    uint32_t bufferFrames() const override { return period_; }
    double latencySeconds() const override { return latency_; }
    int32_t kind() const override;
    std::vector<std::wstring> channelNames() const override;

private:
    void run(HANDLE ready);
    void fail(const std::wstring &message);

    OutputRequest request_;
    std::wstring name_;
    Bridge *bridge_ = nullptr;
    const Ramp *ramp_ = nullptr;
    std::thread thread_;
    HANDLE stopEvent_ = nullptr, readyEvent_ = nullptr;
    std::atomic<bool> running_{false}, failed_{false};
    mutable std::mutex errorMutex_;
    std::wstring error_;
    double rate_ = 0, latency_ = 0;
    uint32_t period_ = 0;
    int channels_ = 0;
};

}  // namespace vs
