// FakeAsioInterface.dll: a pretend audio interface with an ASIO driver, for testing Varispeed's
// ASIO output without hardware (CI machines have no sound card).
//
// It runs like a real interface: a clock thread calls bufferSwitch every buffer, in real time,
// and "plays" what the host wrote by recording it, with the time each buffer started playing.
// 4 outputs, Int32LSB samples, 44.1 kHz (so Varispeed must convert from the DAW's rate),
// preferred buffer 256 frames (Varispeed should pick a smaller one).
//
// vsasiohost registers it for the current user, points Varispeed's output at it, and reads the
// recording back through FakeAsioGetData() (the DLL is loaded in vsasiohost's process).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../driver/asio.h"

#include <mmsystem.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

// {3C1C8E64-5B0E-4E57-9E7A-2B6F0C7D4A19}
static const CLSID kFakeCLSID = {0x3c1c8e64, 0x5b0e, 0x4e57, {0x9e, 0x7a, 0x2b, 0x6f, 0x0c, 0x7d, 0x4a, 0x19}};

extern "C" {
struct FakeAsioData {
    const float *samples;        // the recorded channel (the left one of the pair used)
    long long frames;
    const double *bufferTimes;   // when each recorded buffer started playing (QPC seconds)
    long long buffers;
    long bufferFrames;
    double sampleRate;
    long long outputReadyCalls;
    long long lateBuffers;       // the host hadn't called outputReady by the next buffer switch
};
}

namespace {
constexpr int kOutputs = 4;
constexpr double kRates[] = {44100, 48000, 96000};
constexpr double kRecordSeconds = 120;

double Now() {
    static const double f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return double(v.QuadPart); }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return double(c.QuadPart) / f;
}

std::vector<float> gSamples;
std::vector<double> gBufferTimes;
std::atomic<long long> gFrames{0}, gBuffers{0}, gOutputReady{0}, gLate{0};
long gBufferFrames = 0;
double gRate = 44100;
std::atomic<long> gObjects{0};

class FakeDriver : public IASIO {
public:
    FakeDriver() { gObjects++; }
    virtual ~FakeDriver() { disposeBuffers(); gObjects--; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kFakeCLSID)) { *ppv = this; AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG n = --refs_; if (!n) delete this; return n; }

    ASIOBool init(void *) override { return ASIOTrue; }
    void getDriverName(char *name) override { std::snprintf(name, 32, "Varispeed Test Interface"); }
    long getDriverVersion() override { return 1; }
    void getErrorMessage(char *s) override { s[0] = 0; }
    ASIOError getChannels(long *in, long *out) override { *in = 0; *out = kOutputs; return ASE_OK; }
    ASIOError getLatencies(long *in, long *out) override { *in = 0; *out = frames_ + 32; return ASE_OK; }
    ASIOError getBufferSize(long *minS, long *maxS, long *pref, long *gran) override {
        *minS = 32; *maxS = 2048; *pref = 256; *gran = -1;
        return ASE_OK;
    }
    ASIOError canSampleRate(ASIOSampleRate r) override {
        for (double v : kRates) if (v == r) return ASE_OK;
        return ASE_NoClock;
    }
    ASIOError getSampleRate(ASIOSampleRate *r) override { *r = gRate; return ASE_OK; }
    ASIOError setSampleRate(ASIOSampleRate r) override {
        if (canSampleRate(r) != ASE_OK) return ASE_NoClock;
        gRate = r;
        return ASE_OK;
    }
    ASIOError getClockSources(ASIOClockSource *c, long *n) override {
        std::memset(c, 0, sizeof *c);
        c->associatedChannel = c->associatedGroup = -1;
        c->isCurrentSource = ASIOTrue;
        std::snprintf(c->name, 32, "Internal");
        *n = 1;
        return ASE_OK;
    }
    ASIOError setClockSource(long) override { return ASE_OK; }
    ASIOError getSamplePosition(ASIOSamples *pos, ASIOTimeStamp *ts) override {
        unsigned long long p = (unsigned long long)gBuffers.load() * (unsigned long long)frames_;
        pos->hi = (unsigned long)(p >> 32); pos->lo = (unsigned long)p;
        ts->hi = 0; ts->lo = timeGetTime();
        return ASE_OK;
    }
    ASIOError getChannelInfo(ASIOChannelInfo *info) override {
        if (info->isInput || info->channel < 0 || info->channel >= kOutputs) return ASE_InvalidParameter;
        info->isActive = channel_[info->channel] >= 0 ? ASIOTrue : ASIOFalse;
        info->channelGroup = 0;
        info->type = ASIOSTInt32LSB;
        std::snprintf(info->name, 32, "Test %ld", info->channel + 1);
        return ASE_OK;
    }
    ASIOError createBuffers(ASIOBufferInfo *infos, long n, long frames, ASIOCallbacks *cb) override {
        disposeBuffers();
        if (frames < 32 || frames > 2048 || (frames & (frames - 1))) return ASE_InvalidMode;
        for (long i = 0; i < n; i++) {
            if (infos[i].isInput || infos[i].channelNum < 0 || infos[i].channelNum >= kOutputs) return ASE_InvalidParameter;
            int c = int(infos[i].channelNum);
            for (int h = 0; h < 2; h++) {
                buf_[c][h].assign(size_t(frames), 0);
                infos[i].buffers[h] = buf_[c][h].data();
            }
            channel_[c] = c;
            if (firstUsed_ < 0) firstUsed_ = c;
        }
        frames_ = frames;
        gBufferFrames = frames;
        callbacks_ = cb;
        return ASE_OK;
    }
    ASIOError disposeBuffers() override {
        stop();
        for (int c = 0; c < kOutputs; c++) { channel_[c] = -1; buf_[c][0].clear(); buf_[c][1].clear(); }
        firstUsed_ = -1;
        callbacks_ = nullptr;
        return ASE_OK;
    }
    ASIOError controlPanel() override { return ASE_OK; }
    ASIOError future(long, void *) override { return ASE_InvalidParameter; }
    ASIOError outputReady() override { gOutputReady++; ready_ = true; return ASE_OK; }

    ASIOError start() override {
        if (!callbacks_ || running_) return callbacks_ ? ASE_OK : ASE_NotPresent;
        gSamples.assign(size_t(gRate * kRecordSeconds), 0.0f);
        gBufferTimes.assign(size_t(gRate * kRecordSeconds / frames_) + 1, 0.0);
        gFrames = 0;
        gBuffers = 0;
        running_ = true;
        thread_ = std::thread([this] { run(); });
        return ASE_OK;
    }
    ASIOError stop() override {
        running_ = false;
        if (thread_.joinable()) thread_.join();
        return ASE_OK;
    }

private:
    // The interface's clock: at each buffer boundary the half the host filled last time starts
    // playing (we record it), and the host is asked to fill the other half.
    void run() {
        timeBeginPeriod(1);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* high resolution */, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        const double period = frames_ / gRate;
        double next = Now() + period;
        long long k = 0;
        bool filled = false;
        while (running_) {
            double wait = next - Now();
            if (wait > 0.0002) {
                LARGE_INTEGER due;
                due.QuadPart = -LONGLONG(wait * 1e7);
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, 100);
                continue;
            }
            double now = Now();
            if (filled) {
                if (!ready_) gLate++;
                int h = int((k - 1) & 1);
                long long f = gFrames.load(), b = gBuffers.load();
                if (firstUsed_ >= 0 && f + frames_ <= (long long)gSamples.size() && b < (long long)gBufferTimes.size()) {
                    const int32_t *src = buf_[firstUsed_][h].data();
                    for (long i = 0; i < frames_; i++) gSamples[size_t(f + i)] = float(src[i] / 2147483648.0);
                    gBufferTimes[size_t(b)] = next;      // the boundary this buffer started playing at
                    gFrames.store(f + frames_);
                    gBuffers.store(b + 1);
                }
            }
            ready_ = false;
            callbacks_->bufferSwitch(long(k & 1), ASIOTrue);
            filled = true;
            k++;
            next += period;
            if (now - next > 0.1) next = now + period;  // fell far behind: re-anchor
        }
        if (timer) CloseHandle(timer);
        timeEndPeriod(1);
    }

    std::atomic<ULONG> refs_{1};
    std::vector<int32_t> buf_[kOutputs][2];
    int channel_[kOutputs] = {-1, -1, -1, -1};
    int firstUsed_ = -1;
    long frames_ = 256;
    ASIOCallbacks *callbacks_ = nullptr;
    std::thread thread_;
    std::atomic<bool> running_{false}, ready_{false};
};

class Factory : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) { *ppv = this; return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown *outer, REFIID riid, void **ppv) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        FakeDriver *d = new FakeDriver();
        HRESULT hr = d->QueryInterface(riid, ppv);
        d->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL) override { return S_OK; }
};
Factory gFactory;
}  // namespace

// Exported through fakeasio.def.
STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void **ppv) {
    if (!IsEqualCLSID(clsid, kFakeCLSID)) return CLASS_E_CLASSNOTAVAILABLE;
    return gFactory.QueryInterface(riid, ppv);
}

// Stays loaded: vsasiohost reads the recording after the driver has been released.
STDAPI DllCanUnloadNow() { return S_FALSE; }

extern "C" void FakeAsioGetData(FakeAsioData *d) {
    d->frames = gFrames.load();
    d->buffers = gBuffers.load();
    d->samples = gSamples.data();
    d->bufferTimes = gBufferTimes.data();
    d->bufferFrames = gBufferFrames;
    d->sampleRate = gRate;
    d->outputReadyCalls = gOutputReady.load();
    d->lateBuffers = gLate.load();
}
