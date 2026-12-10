// Varispeed for Windows: the ASIO driver. See VarispeedASIO.h.
#include "VarispeedASIO.h"

#include <avrt.h>
#include <mmsystem.h>
#include <shellapi.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace vs {

std::atomic<long> gObjectCount{0};
HMODULE gModule = nullptr;

namespace {
constexpr long kMinBuffer = 32, kMaxBuffer = 2048, kPreferredBuffer = 256;
constexpr double kOutputRetrySeconds = 2.0;
const double kSampleRates[] = {44100, 48000, 88200, 96000, 176400, 192000};

ASIOSamples Split(unsigned long long v) {
    ASIOSamples s;
    s.hi = (unsigned long)(v >> 32);
    s.lo = (unsigned long)(v & 0xffffffffULL);
    return s;
}

std::wstring ProcessName() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring p = path;
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? p : p.substr(slash + 1);
}

std::wstring TakeFileName() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    wchar_t buf[64];
    std::wcsftime(buf, 64, L"Varispeed %Y-%m-%d %H.%M.%S.wav", &tm);
    return buf;
}
}  // namespace

VarispeedDriver::VarispeedDriver() {
    gObjectCount++;
    bridge_.setRecorder(&recorder_);
    bridge_.cpuClock = &Now;
    hostName_ = ProcessName();
    systemTimeOffsetMs_ = double(timeGetTime()) - Now() * 1000.0;
}

VarispeedDriver::~VarispeedDriver() {
    disposeBuffers();
    controlRun_ = false;
    shared_.wake();
    if (controlThread_.joinable()) controlThread_.join();
    if (recorder_.active()) recorder_.stop(sampleRate_);
    gObjectCount--;
}

// ---- IUnknown

HRESULT STDMETHODCALLTYPE VarispeedDriver::QueryInterface(REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    // Hosts ask for the driver's CLSID as the interface (an ASIO convention).
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kVarispeedCLSID)) {
        *ppv = static_cast<IASIO *>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE VarispeedDriver::AddRef() { return ++refs_; }

ULONG STDMETHODCALLTYPE VarispeedDriver::Release() {
    ULONG n = --refs_;
    if (n == 0) delete this;
    return n;
}

// ---- IASIO: identity

ASIOBool VarispeedDriver::init(void *) {
    if (!shared_.get()) { setError("Varispeed couldn't set up its control channel"); return ASIOFalse; }
    settings_ = LoadSettings();
    lastConfigSeq_ = shared_.get()->configSeq.load();
    lastTarget_ = ClampSpeed(shared_.get()->targetSpeed.load());
    ramp_.jumpTo(lastTarget_);
    if (!controlRun_) {
        controlRun_ = true;
        controlThread_ = std::thread([this] { controlLoop(); });
    }
    return ASIOTrue;
}

void VarispeedDriver::getDriverName(char *name) { std::snprintf(name, 32, "%s", kDriverName); }
long VarispeedDriver::getDriverVersion() { return 1; }
void VarispeedDriver::getErrorMessage(char *string) { std::snprintf(string, 124, "%s", error_); }
void VarispeedDriver::setError(const char *message) { std::snprintf(error_, sizeof error_, "%s", message); }

// ---- IASIO: format

ASIOError VarispeedDriver::getChannels(long *numInputChannels, long *numOutputChannels) {
    // Two silent inputs keep hosts happy that insist on a duplex device; use no input in the DAW.
    if (numInputChannels) *numInputChannels = kChannels;
    if (numOutputChannels) *numOutputChannels = kChannels;
    return ASE_OK;
}

ASIOError VarispeedDriver::getLatencies(long *inputLatency, long *outputLatency) {
    long n = bufferFrames_ ? bufferFrames_ : kPreferredBuffer;
    if (inputLatency) *inputLatency = n;
    // One buffer (a DAW buffer joins the Varispeed timeline when the next one is asked for),
    // then the passthrough and the output device. Hosts use this for displays and to line up
    // recordings.
    double passthrough = bridge_.stats().latencyMs / 1000.0 + outputLatency_.load();
    if (passthrough <= 0) passthrough = 0.01;
    if (outputLatency) *outputLatency = n + long(passthrough * sampleRate_);
    return ASE_OK;
}

ASIOError VarispeedDriver::getBufferSize(long *minSize, long *maxSize, long *preferredSize, long *granularity) {
    if (minSize) *minSize = kMinBuffer;
    if (maxSize) *maxSize = kMaxBuffer;
    if (preferredSize) *preferredSize = kPreferredBuffer;
    if (granularity) *granularity = -1;    // powers of two
    return ASE_OK;
}

ASIOError VarispeedDriver::canSampleRate(ASIOSampleRate rate) {
    for (double r : kSampleRates)
        if (std::fabs(r - rate) < 0.5) return ASE_OK;
    return ASE_NoClock;
}

ASIOError VarispeedDriver::getSampleRate(ASIOSampleRate *rate) {
    if (!rate) return ASE_InvalidParameter;
    *rate = sampleRate_;
    return ASE_OK;
}

ASIOError VarispeedDriver::setSampleRate(ASIOSampleRate rate) {
    if (rate == 0) return ASE_OK;          // "external clock" request: we're always internal
    if (canSampleRate(rate) != ASE_OK) return ASE_NoClock;
    if (std::fabs(rate - sampleRate_) < 0.5) return ASE_OK;
    bool running = clockRunning_.load();
    if (running) stop();
    sampleRate_ = rate;
    if (running) start();
    return ASE_OK;
}

ASIOError VarispeedDriver::getClockSources(ASIOClockSource *clocks, long *numSources) {
    if (!clocks || !numSources) return ASE_InvalidParameter;
    if (*numSources >= 1) {
        std::memset(clocks, 0, sizeof *clocks);
        clocks->index = 0;
        clocks->associatedChannel = -1;
        clocks->associatedGroup = -1;
        clocks->isCurrentSource = ASIOTrue;
        std::snprintf(clocks->name, sizeof clocks->name, "Varispeed clock");
    }
    *numSources = 1;
    return ASE_OK;
}

ASIOError VarispeedDriver::setClockSource(long reference) { return reference == 0 ? ASE_OK : ASE_InvalidParameter; }

ASIOError VarispeedDriver::getChannelInfo(ASIOChannelInfo *info) {
    if (!info || info->channel < 0 || info->channel >= kChannels) return ASE_InvalidParameter;
    bool input = info->isInput != ASIOFalse;
    info->isActive = (input ? inBuffers_[info->channel][0] : outBuffers_[info->channel][0]) ? ASIOTrue : ASIOFalse;
    info->channelGroup = 0;
    info->type = ASIOSTFloat32LSB;
    if (input) std::snprintf(info->name, sizeof info->name, "Silent %s", info->channel == 0 ? "L" : "R");
    else std::snprintf(info->name, sizeof info->name, "Varispeed %s", info->channel == 0 ? "L" : "R");
    return ASE_OK;
}

// ---- IASIO: buffers and clock

ASIOError VarispeedDriver::createBuffers(ASIOBufferInfo *infos, long numChannels, long bufferSize, ASIOCallbacks *callbacks) {
    if (!infos || !callbacks || numChannels <= 0) return ASE_InvalidParameter;
    if (bufferSize < kMinBuffer || bufferSize > kMaxBuffer) return ASE_InvalidMode;
    disposeBuffers();
    for (long i = 0; i < numChannels; i++) {
        ASIOBufferInfo &b = infos[i];
        if (b.channelNum < 0 || b.channelNum >= kChannels) { disposeBuffers(); return ASE_InvalidParameter; }
        float *(&slot)[2] = b.isInput ? inBuffers_[b.channelNum] : outBuffers_[b.channelNum];
        for (int h = 0; h < 2; h++) {
            if (!slot[h]) slot[h] = static_cast<float *>(_aligned_malloc(size_t(bufferSize) * sizeof(float), 64));
            if (!slot[h]) { disposeBuffers(); return ASE_NoMemory; }
            std::memset(slot[h], 0, size_t(bufferSize) * sizeof(float));
            b.buffers[h] = slot[h];
        }
    }
    bufferFrames_ = bufferSize;
    callbacks_ = callbacks;
    timeInfoMode_ = callbacks->asioMessage && callbacks->bufferSwitchTimeInfo
                    && callbacks->asioMessage(kAsioSelectorSupported, kAsioSupportsTimeInfo, nullptr, nullptr) == 1
                    && callbacks->asioMessage(kAsioSupportsTimeInfo, 0, nullptr, nullptr) == 1;
    return ASE_OK;
}

ASIOError VarispeedDriver::disposeBuffers() {
    stop();
    for (auto *bufs : {&outBuffers_, &inBuffers_})
        for (auto &ch : *bufs)
            for (auto &b : ch) { if (b) _aligned_free(b); b = nullptr; }
    callbacks_ = nullptr;
    bufferFrames_ = 0;
    return ASE_OK;
}

ASIOError VarispeedDriver::start() {
    if (!callbacks_ || !bufferFrames_) return ASE_NotPresent;
    if (clockRunning_) return ASE_OK;
    bridge_.configure(sampleRate_, uint32_t(bufferFrames_));
    startClock();                      // first: the control thread stops the output while the clock is off
    {
        // The control thread opens the output device: some ASIO drivers take a second, and the
        // DAW shouldn't wait for that.
        std::lock_guard<std::mutex> lock(outputMutex_);
        settings_ = LoadSettings();
        lastOutputAttempt_ = -1e9;
    }
    shared_.get()->driverPid.store(int32_t(GetCurrentProcessId()));
    shared_.wake();
    return ASE_OK;
}

ASIOError VarispeedDriver::stop() {
    if (!clockRunning_) return ASE_OK;
    stopClock();
    {
        std::lock_guard<std::mutex> lock(outputMutex_);
        stopOutputLocked();
    }
    shared_.wake();
    return ASE_OK;
}

ASIOError VarispeedDriver::getSamplePosition(ASIOSamples *sPos, ASIOTimeStamp *tStamp) {
    if (!clockRunning_) return ASE_SPNotAdvancing;
    if (sPos) *sPos = Split(samplePos_.load());
    if (tStamp) *tStamp = Split(SystemTimeNs(tickTime_.load()));
    return ASE_OK;
}

ASIOError VarispeedDriver::outputReady() {
    // The host finished the current buffer: hand it to the Bridge now instead of at the next tick.
    publishPending(true);
    return ASE_OK;
}

ASIOError VarispeedDriver::controlPanel() {
    // Opens the Varispeed app, installed next to the driver.
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(gModule, path, MAX_PATH);
    std::wstring p = path;
    size_t slash = p.find_last_of(L"\\/");
    p = (slash == std::wstring::npos ? L"" : p.substr(0, slash + 1)) + L"Varispeed.exe";
    ShellExecuteW(nullptr, L"open", p.c_str(), L"--show", nullptr, SW_SHOWNORMAL);
    return ASE_OK;
}

ASIOError VarispeedDriver::future(long selector, void *) {
    if (selector == kAsioCanTimeInfo) return ASE_SUCCESS;
    return ASE_InvalidParameter;
}

unsigned long long VarispeedDriver::SystemTimeNs(double t) const {
    // ASIO time stamps are on the timeGetTime() clock, in nanoseconds.
    double ms = t * 1000.0 + systemTimeOffsetMs_;
    return ms > 0 ? (unsigned long long)(ms * 1e6) : 0;
}

void VarispeedDriver::startClock() {
    clockStop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    pendingTick_ = -1;
    clockRunning_ = true;
    clockThread_ = std::thread([this] { clockLoop(); });
}

void VarispeedDriver::stopClock() {
    if (clockStop_) SetEvent(clockStop_);
    if (clockThread_.joinable()) clockThread_.join();
    if (clockStop_) { CloseHandle(clockStop_); clockStop_ = nullptr; }
    clockRunning_ = false;
}

void VarispeedDriver::publishPending(bool fromOutputReady) {
    int64_t k = pendingTick_.exchange(-1, std::memory_order_acq_rel);
    if (k < 0) return;
    int h = int(k & 1);
    bridge_.push(outBuffers_[0][h], outBuffers_[1][h], uint32_t(bufferFrames_), pendingStamp_.load(std::memory_order_acquire));
    (void)fromOutputReady;
}

void VarispeedDriver::callHost(int index, uint64_t samplePos, double systemTime) {
    if (timeInfoMode_) {
        ASIOTime t;
        std::memset(&t, 0, sizeof t);
        t.timeInfo.speed = 1.0;      // the DAW plays normally; it's the clock that changes speed
        t.timeInfo.samplePosition = Split(samplePos);
        t.timeInfo.systemTime = Split(SystemTimeNs(systemTime));
        t.timeInfo.sampleRate = sampleRate_;
        t.timeInfo.flags = kSystemTimeValid | kSamplePositionValid | kSampleRateValid;
        callbacks_->bufferSwitchTimeInfo(&t, index, ASIOTrue);
    } else {
        callbacks_->bufferSwitch(index, ASIOTrue);
    }
}

void VarispeedDriver::clockLoop() {
    timeBeginPeriod(1);
    DWORD taskIndex = 0;
    HANDLE avrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (avrt) AvSetMmThreadPriority(avrt, AVRT_PRIORITY_CRITICAL);
    else SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);   // before Windows 10 1803

    const uint32_t frames = uint32_t(bufferFrames_);
    const double rate = sampleRate_;
    TickClock clock;
    clock.start(Now());
    uint64_t k = 0;                    // the DAW buffer about to be requested
    HANDLE waits[2] = {clockStop_, timer};

    while (true) {
        double wait = clock.due() - Now();
        if (wait > 0.0002) {
            LARGE_INTEGER due;
            due.QuadPart = -LONGLONG(wait * 1e7);        // relative, in 100 ns units
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) break;
            continue;                                     // re-check: timers may fire a little early
        }
        if (WaitForSingleObject(clockStop_, 0) == WAIT_OBJECT_0) break;

        bool reanchored = false;
        double now = Now();
        double stamp = clock.tick(now, frames, rate, ramp_, &reanchored);
        if (reanchored) bridge_.requestReset();
        // The buffer the DAW filled last time joins the Varispeed timeline now.
        publishPending(false);

        int index = int(k & 1);
        samplePos_.store(k * frames);
        tickTime_.store(stamp);
        pendingStamp_.store(clock.due(), std::memory_order_release);
        pendingTick_.store(int64_t(k), std::memory_order_release);
        callHost(index, k * frames, stamp);
        k++;
    }

    if (timer) CloseHandle(timer);
    if (avrt) AvRevertMmThreadCharacteristics(avrt);
    timeEndPeriod(1);
}

// ---- Output, recording and status (control thread)

void VarispeedDriver::startOutputLocked() {
    stopOutputLocked();
    lastOutputAttempt_ = Now();
    bridge_.resetCounters();
    bridge_.requestReset();
    OutputRequest request;
    request.deviceId = settings_.outputDeviceId;
    request.leftChannel = settings_.outputLeftChannel;
    request.exclusive = settings_.outputExclusive;
    request.preferredRate = sampleRate_;
    output_ = MakeOutput(request.deviceId);
    if (output_->start(request, &bridge_, &ramp_)) {
        outputProblem_.clear();
        // ASIO drivers can only be asked for their channels while open: keep them for the app.
        if (IsAsioId(request.deviceId)) SaveChannelNames(request.deviceId, output_->channelNames());
    } else {
        outputProblem_ = output_->error();
    }
}

void VarispeedDriver::stopOutputLocked() {
    if (recorder_.active()) stopRecording();
    if (output_) output_->stop();
}

void VarispeedDriver::startRecording() {
    if (!outputRunning()) return;
    std::filesystem::path folder = RecordingsFolder(settings_);
    std::error_code ec;
    if (folder.empty() || (!std::filesystem::create_directories(folder, ec) && !std::filesystem::is_directory(folder, ec))) {
        recordingProblem_ = L"Can't use the recording folder (is the drive connected?). Choose another one.";
        shared_.get()->recordWant.store(0);
        return;
    }
    recordingPath_ = folder / TakeFileName();
    if (recorder_.start(recordingPath_, output_->sampleRate())) {
        recordingProblem_.clear();
    } else {
        recordingProblem_ = L"Can't write to the recording folder. Choose another one.";
        shared_.get()->recordWant.store(0);
    }
}

void VarispeedDriver::stopRecording() {
    saving_ = true;
    publishStatus();
    // Saved at the DAW's (project's) sample rate, so it drops straight back into the project.
    if (recorder_.stop(sampleRate_)) {
        lastTake_ = recordingPath_.wstring();
        takeSeq_++;
    }
    saving_ = false;
    shared_.get()->recordWant.store(0);
}

void VarispeedDriver::publishStatus() {
    std::lock_guard<std::mutex> lock(statusMutex_);
    VSShared *sh = shared_.get();
    // Several processes can load the driver (a DAW plus a plug-in scanner...): only one that is
    // running publishes, or any if none is.
    int32_t owner = sh->driverPid.load();
    int32_t me = int32_t(GetCurrentProcessId());
    if (owner != me) {
        if (clockRunning_ || !shared_.driverAlive()) sh->driverPid.store(me);
        else return;
    }
    VSStatus s;
    std::memset(&s, 0, sizeof s);
    BridgeStats b = bridge_.stats();
    RecorderStatus r = recorder_.status();
    s.clockRunning = clockRunning_ ? 1 : 0;
    s.bufferFrames = int32_t(bufferFrames_);
    s.sampleRate = sampleRate_;
    s.currentSpeed = ramp_.speedAt(Now());
    s.recording = r.recording ? 1 : 0;
    s.saving = saving_ ? 1 : 0;
    if (output_) {
        bool running = output_->running();
        s.outputRunning = running ? 1 : 0;
        s.outputSampleRate = output_->sampleRate();
        s.outputKind = running ? output_->kind() : kOutputNone;
        s.outputBufferFrames = int32_t(output_->bufferFrames());
        s.outputChannels = int32_t(output_->channelNames().size());
        CopyTo(s.outputName, output_->deviceName());
        // From the DAW being asked for a buffer to hearing it: that buffer (at the current
        // speed), D, and the output device's own latency.
        outputLatency_ = running ? output_->latencySeconds() : 0.0;
        if (running && bufferFrames_)
            s.latencyMs = bufferFrames_ * 1000.0 / (sampleRate_ * std::max(s.currentSpeed, kMinSpeed)) + b.latencyMs
                          + output_->latencySeconds() * 1000.0;
    }
    s.dropouts = b.underruns + b.resyncs;
    s.recordSeconds = r.seconds;
    s.takeSeq = takeSeq_;
    CopyTo(s.problem, outputProblem_);
    CopyTo(s.recordingProblem, recordingProblem_);
    CopyTo(s.lastTake, lastTake_);
    CopyTo(s.hostName, hostName_);
    shared_.publishStatus(s);
}

void VarispeedDriver::controlLoop() {
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    VSShared *sh = shared_.get();
    while (controlRun_) {
        WaitForSingleObject(shared_.wakeEvent(), 50);
        if (!controlRun_) break;
        double now = Now();

        double target = ClampSpeed(sh->targetSpeed.load());
        if (target != lastTarget_) {
            ramp_.glideTo(target, now);
            lastTarget_ = target;
        }

        {
            std::lock_guard<std::mutex> lock(outputMutex_);
            int32_t seq = sh->configSeq.load();
            bool configChanged = seq != lastConfigSeq_;
            if (configChanged) {
                lastConfigSeq_ = seq;
                Settings old = settings_;
                settings_ = LoadSettings();
                if (old.outputDeviceId != settings_.outputDeviceId || old.outputLeftChannel != settings_.outputLeftChannel
                    || old.outputEnabled != settings_.outputEnabled || old.outputExclusive != settings_.outputExclusive) {
                    if (outputRunning()) stopOutputLocked();
                    lastOutputAttempt_ = -1e9;                  // try the new device at once
                    outputProblem_.clear();
                }
            }
            if (!clockRunning_ || !settings_.outputEnabled) {
                if (outputRunning()) stopOutputLocked();
                if (!settings_.outputEnabled) outputProblem_.clear();
            } else if (!outputRunning() && (now - lastOutputAttempt_ > kOutputRetrySeconds || (output_ && output_->wantsRestart()))) {
                // Not started yet, failed, or the device went away: (re)try every couple of seconds
                // (at once if its driver reset itself).
                if (output_ && output_->failed() && outputProblem_.empty()) outputProblem_ = output_->error();
                startOutputLocked();
            }

            bool want = sh->recordWant.load() != 0;
            if (want && !recorder_.active() && !saving_) {
                if (outputRunning()) startRecording();
                else sh->recordWant.store(0);
            } else if (!want && recorder_.active()) {
                stopRecording();
            }
        }
        publishStatus();
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

}  // namespace vs
