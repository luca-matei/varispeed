// Varispeed for Windows: plays the Bridge through your audio interface's own ASIO driver.
//
// The driver is loaded inside the DAW, next to Varispeed's, and run like a DAW runs it: on a
// thread of its own (a COM single-threaded apartment with a hidden window and a message loop,
// which some drivers need), with its preferred buffer size capped at about 2.7 ms. Every buffer
// switch renders straight from the Bridge into the interface's buffers.
//
// ASIO callbacks carry no context, so one AsioOutput at a time can play in a process.
#pragma once

#include "../common/VSDevices.h"
#include "AudioOutput.h"
#include "asio.h"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vs {

class AsioOutput : public AudioOutput {
public:
    AsioOutput() = default;
    ~AsioOutput() override { stop(); }

    bool start(const OutputRequest &request, Bridge *bridge, const Ramp *ramp) override;
    void stop() override;

    bool running() const override { return running_.load(); }
    bool failed() const override { return failed_.load(); }
    std::wstring error() const override;
    std::wstring deviceName() const override { return name_; }
    double sampleRate() const override { return rate_; }
    uint32_t bufferFrames() const override { return uint32_t(frames_); }
    double latencySeconds() const override { return latency_.load(); }
    int32_t kind() const override;
    std::vector<std::wstring> channelNames() const override;
    bool wantsRestart() const override { return failed_.load() && resetRequested_.load(); }

    // Picks the buffer size: the driver's preferred one, but no more than `cap` frames if the
    // driver allows a smaller size (output is cheap; latency is what matters here).
    static long ChooseBufferSize(long minSize, long maxSize, long preferred, long granularity, long cap);

private:
    void run(HANDLE ready);
    bool open(HWND window);
    void close();
    void readLatencies();
    void fail(const std::wstring &message);
    void process(long index);

    static void OnBufferSwitch(long index, ASIOBool directProcess);
    static ASIOTime *OnBufferSwitchTimeInfo(ASIOTime *params, long index, ASIOBool directProcess);
    static void OnSampleRateChanged(ASIOSampleRate rate);
    static long OnMessage(long selector, long value, void *message, double *opt);
    static std::atomic<AsioOutput *> active_;

    OutputRequest request_;
    CLSID clsid_{};
    std::wstring name_;
    Bridge *bridge_ = nullptr;
    const Ramp *ramp_ = nullptr;

    // host thread (set before the driver starts calling back)
    IASIO *driver_ = nullptr;
    ASIOCallbacks callbacks_{};
    ASIOBufferInfo buffers_[2]{};
    ASIOSampleType types_[2]{};
    int used_ = 0;                         // output channels used: 2, or 1 on a mono device
    long frames_ = 0;
    double rate_ = 0;
    bool outputReady_ = false;             // the driver wants outputReady() after each buffer
    bool buffersCreated_ = false, started_ = false;
    std::vector<float> scratch_;

    std::thread thread_;
    HANDLE stopEvent_ = nullptr, readyEvent_ = nullptr;
    std::atomic<bool> running_{false}, failed_{false}, resetRequested_{false}, latenciesChanged_{false};
    std::atomic<bool> live_{false};        // buffers ready: buffer switches may render
    std::atomic<double> latency_{0}, lastCallback_{0};
    mutable std::mutex mutex_;             // error_, channelNames_
    std::wstring error_;
    std::vector<std::wstring> channelNames_;
};

}  // namespace vs
