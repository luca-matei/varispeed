// Varispeed for Windows: the ASIO driver.
//
// Your DAW picks "Varispeed" as its ASIO driver. The driver asks the DAW for each buffer on a
// clock that runs slower or faster than real time (TickClock), so the whole DAW engine runs at
// that speed without knowing. Every buffer the DAW renders goes into the Bridge, which plays it
// on your real output device in real time (through your interface's own ASIO driver, or
// WASAPI), resampled so the pitch follows the speed, like tape. A control thread follows the tray app (speed, output device, recording)
// through shared memory, and publishes the driver's status back to it.
#pragma once

#include "../common/VSDevices.h"
#include "../common/VSShared.h"
#include "../core/VSCore.h"
#include "../core/VSRecorder.h"
#include "AudioOutput.h"
#include "asio.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace vs {

// {B80A791C-79F6-4932-8348-14F33BDDE786}
constexpr CLSID kVarispeedCLSID = {0xb80a791c, 0x79f6, 0x4932, {0x83, 0x48, 0x14, 0xf3, 0x3b, 0xdd, 0xe7, 0x86}};
constexpr const wchar_t *kVarispeedCLSIDString = L"{B80A791C-79F6-4932-8348-14F33BDDE786}";
constexpr const char *kDriverName = "Varispeed";

extern std::atomic<long> gObjectCount;
extern HMODULE gModule;

class VarispeedDriver : public IASIO {
public:
    VarispeedDriver();
    virtual ~VarispeedDriver();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IASIO
    ASIOBool init(void *sysHandle) override;
    void getDriverName(char *name) override;
    long getDriverVersion() override;
    void getErrorMessage(char *string) override;
    ASIOError start() override;
    ASIOError stop() override;
    ASIOError getChannels(long *numInputChannels, long *numOutputChannels) override;
    ASIOError getLatencies(long *inputLatency, long *outputLatency) override;
    ASIOError getBufferSize(long *minSize, long *maxSize, long *preferredSize, long *granularity) override;
    ASIOError canSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError getSampleRate(ASIOSampleRate *sampleRate) override;
    ASIOError setSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError getClockSources(ASIOClockSource *clocks, long *numSources) override;
    ASIOError setClockSource(long reference) override;
    ASIOError getSamplePosition(ASIOSamples *sPos, ASIOTimeStamp *tStamp) override;
    ASIOError getChannelInfo(ASIOChannelInfo *info) override;
    ASIOError createBuffers(ASIOBufferInfo *bufferInfos, long numChannels, long bufferSize, ASIOCallbacks *callbacks) override;
    ASIOError disposeBuffers() override;
    ASIOError controlPanel() override;
    ASIOError future(long selector, void *opt) override;
    ASIOError outputReady() override;

private:
    static constexpr int kChannels = 2;

    void setError(const char *message);
    void startClock();
    void stopClock();
    void clockLoop();
    void publishPending(bool fromOutputReady);
    void callHost(int index, uint64_t samplePos, double systemTime);
    unsigned long long SystemTimeNs(double t) const;

    void controlLoop();
    void startOutputLocked();
    void stopOutputLocked();
    bool outputRunning() const { return output_ && output_->running(); }
    void startRecording();
    void stopRecording();
    void publishStatus();

    std::atomic<ULONG> refs_{1};
    char error_[124] = {};

    SharedBlock shared_;
    Ramp ramp_;
    Bridge bridge_;
    Recorder recorder_;
    std::unique_ptr<AudioOutput> output_;   // replaced by the control thread only, under outputMutex_
    std::atomic<double> outputLatency_{0};  // the output device's latency, for getLatencies()
    Settings settings_;
    std::mutex outputMutex_;           // output_ is stopped by the host thread, started by the control thread
    std::mutex statusMutex_;           // one status writer at a time

    // buffers
    double sampleRate_ = 48000;
    long bufferFrames_ = 0;
    ASIOCallbacks *callbacks_ = nullptr;
    float *outBuffers_[kChannels][2] = {};
    float *inBuffers_[kChannels][2] = {};
    bool timeInfoMode_ = false;

    // clock thread
    std::thread clockThread_;
    HANDLE clockStop_ = nullptr;
    std::atomic<bool> clockRunning_{false};
    std::atomic<int64_t> pendingTick_{-1};     // DAW buffer waiting to go into the Bridge
    std::atomic<double> pendingStamp_{0};
    std::atomic<uint64_t> samplePos_{0};
    std::atomic<double> tickTime_{0};
    double systemTimeOffsetMs_ = 0;            // timeGetTime() - Now() in ms

    // control thread
    std::thread controlThread_;
    std::atomic<bool> controlRun_{false};
    double lastTarget_ = 1.0;
    int32_t lastConfigSeq_ = -1;
    double lastOutputAttempt_ = -1e9;
    std::wstring outputProblem_, recordingProblem_, lastTake_, hostName_;
    uint32_t takeSeq_ = 0;
    bool saving_ = false;
    std::filesystem::path recordingPath_;
};

}  // namespace vs
