// vsasiohost: loads the Varispeed ASIO driver the way a DAW does, plays a 440 Hz test tone
// through it, changes the speed, and reports how fast the driver's clock really runs.
//
//   vsasiohost [--dll path\to\VarispeedASIO.dll] [--seconds 6] [--buffer 256] [--rate 48000]
//              [--speeds 1,0.5,2,1] [--silent] [--fake-interface path\to\FakeAsioInterface.dll]
//
// Without --dll it uses the registered driver (HKLM\SOFTWARE\ASIO\Varispeed). With --silent
// the tone is not played (the passthrough still runs).
//
// --fake-interface plays through a pretend audio interface (tools/fakeasio.cpp) with Varispeed's
// ASIO output, end to end: it is registered for the current user for the run, Varispeed's output
// is pointed at it (your settings are put back afterwards), and what it "played" is checked: the
// pitch at every speed, dropouts, and the latency from the DAW being asked for a buffer to the
// interface playing it. Exits non-zero if anything is off.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../common/VSDevices.h"
#include "../common/VSShared.h"
#include "../driver/asio.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace vs;

namespace {
// {B80A791C-79F6-4932-8348-14F33BDDE786}
const CLSID kCLSID = {0xb80a791c, 0x79f6, 0x4932, {0x83, 0x48, 0x14, 0xf3, 0x3b, 0xdd, 0xe7, 0x86}};
const wchar_t *kFakeClsid = L"{3C1C8E64-5B0E-4E57-9E7A-2B6F0C7D4A19}";
constexpr double kPi = 3.14159265358979323846;

struct FakeAsioData {
    const float *samples;
    long long frames;
    const double *bufferTimes;
    long long buffers;
    long bufferFrames;
    double sampleRate;
    long long outputReadyCalls;
    long long lateBuffers;
};

enum Signal { kSine, kSilence, kStep };

IASIO *gDriver = nullptr;
ASIOBufferInfo gBuffers[2];
long gFrames = 256;
double gRate = 48000, gPhase = 0;
bool gSilent = false;
std::atomic<int> gSignal{kSine};
std::atomic<double> gStepTime{0};
std::atomic<uint64_t> gCallbacks{0};
std::atomic<double> gLastCallback{0};

void Render(long index) {
    double now = Now();
    int signal = gSignal.load();
    if (signal == kStep && gStepTime.load() == 0) gStepTime.store(now);   // this buffer starts the step
    for (long i = 0; i < gFrames; i++) {
        float v = 0;
        if (signal == kStep) v = 0.5f;
        else if (signal == kSine && !gSilent) v = 0.2f * float(std::sin(gPhase));
        gPhase += 2 * kPi * 440.0 / gRate;
        if (gPhase > 2 * kPi) gPhase -= 2 * kPi;
        static_cast<float *>(gBuffers[0].buffers[index])[i] = v;
        static_cast<float *>(gBuffers[1].buffers[index])[i] = v;
    }
    gLastCallback.store(now);
    gCallbacks++;
    gDriver->outputReady();
}

void BufferSwitch(long index, ASIOBool) { Render(index); }
ASIOTime *BufferSwitchTimeInfo(ASIOTime *t, long index, ASIOBool) { Render(index); return t; }
void SampleRateChanged(ASIOSampleRate) {}
long Message(long selector, long value, void *, double *) {
    if (selector == kAsioSelectorSupported) return value == kAsioSupportsTimeInfo || value == kAsioEngineVersion;
    if (selector == kAsioEngineVersion) return 2;
    if (selector == kAsioSupportsTimeInfo) return 1;
    return 0;
}

std::vector<double> ParseList(const char *s) {
    std::vector<double> v;
    while (*s) {
        char *end = nullptr;
        v.push_back(std::strtod(s, &end));
        if (end == s) break;
        s = *end == ',' ? end + 1 : end;
    }
    return v;
}

// ---- the fake interface

std::wstring FakeKey() { return std::wstring(L"Software\\Classes\\CLSID\\") + kFakeClsid; }

bool RegisterFake(const std::string &dll) {
    wchar_t full[MAX_PATH];
    if (!GetFullPathNameW(FromUtf8(dll).c_str(), MAX_PATH, full, nullptr)) return false;
    std::wstring key = FakeKey() + L"\\InprocServer32";
    const wchar_t *model = L"Apartment";
    return RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), nullptr, REG_SZ, full, DWORD((wcslen(full) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS
           && RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"ThreadingModel", REG_SZ, model, DWORD((wcslen(model) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

void UnregisterFake() { RegDeleteTreeW(HKEY_CURRENT_USER, FakeKey().c_str()); }

bool GetFakeData(FakeAsioData *d) {
    HMODULE m = GetModuleHandleW(L"FakeAsioInterface.dll");
    if (!m) return false;
    using Get = void (*)(FakeAsioData *);
    auto get = reinterpret_cast<Get>(reinterpret_cast<void *>(GetProcAddress(m, "FakeAsioGetData")));
    if (!get) return false;
    get(d);
    return d->frames > 0 && d->buffers > 0;
}

// Index of the recorded sample that played at time t (QPC seconds), or -1.
long long SampleAt(const FakeAsioData &d, double t) {
    const double *end = d.bufferTimes + d.buffers;
    const double *b = std::upper_bound(d.bufferTimes, end, t);
    if (b == d.bufferTimes) return -1;
    long long buffer = (b - d.bufferTimes) - 1;
    long long i = buffer * d.bufferFrames + std::llround((t - d.bufferTimes[buffer]) * d.sampleRate);
    return i < d.frames ? i : -1;
}

double PlayTime(const FakeAsioData &d, double index) {
    long long buffer = std::min<long long>(d.buffers - 1, (long long)(index / d.bufferFrames));
    return d.bufferTimes[buffer] + (index - double(buffer) * d.bufferFrames) / d.sampleRate;
}

// Frequency between two play times, by interpolated rising zero crossings.
double FrequencyBetween(const FakeAsioData &d, double from, double to) {
    long long a = SampleAt(d, from), b = SampleAt(d, to);
    if (a < 1 || b <= a) return 0;
    double first = -1, last = -1;
    int count = 0;
    for (long long i = a + 1; i < b; i++) {
        float x0 = d.samples[i - 1], x1 = d.samples[i];
        if (x0 < 0 && x1 >= 0) {
            double x = double(i - 1) + x0 / (x0 - x1);
            if (first < 0) first = x; else count++;
            last = x;
        }
    }
    return count > 0 ? count / (PlayTime(d, last) - PlayTime(d, first)) : 0;
}

// Clicks in a pure tone: a sine's second difference never exceeds A*w^2.
int Clicks(const FakeAsioData &d, double from, double to) {
    long long a = SampleAt(d, from), b = SampleAt(d, to);
    if (a < 2 || b <= a) return 0;
    double w = 2 * kPi * 900.0 / d.sampleRate, limit = 4.0 * 0.2 * w * w + 1e-3;
    int clicks = 0;
    for (long long i = a; i < b; i++) {
        double d2 = d.samples[i] - 2.0 * d.samples[i - 1] + d.samples[i - 2];
        if (std::fabs(d2) > limit) { clicks++; i += 64; }
    }
    return clicks;
}
}  // namespace

int main(int argc, char **argv) {
    std::string dll, fake;
    double seconds = 6;
    std::vector<double> speeds = {1.0, 0.5, 2.0, 1.0};
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--dll") dll = next();
        else if (a == "--seconds") seconds = std::atof(next());
        else if (a == "--buffer") gFrames = std::atol(next());
        else if (a == "--rate") gRate = std::atof(next());
        else if (a == "--speeds") speeds = ParseList(next());
        else if (a == "--silent") gSilent = true;
        else if (a == "--fake-interface") fake = next();
        else { std::printf("unknown option %s\n", a.c_str()); return 2; }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    Settings saved = LoadSettings();
    if (!fake.empty()) {
        if (!RegisterFake(fake)) { std::printf("can't register %s\n", fake.c_str()); return 1; }
        Settings s = saved;
        s.outputEnabled = true;
        s.outputDeviceId = std::wstring(kAsioPrefix) + kFakeClsid;
        s.outputLeftChannel = 2;           // outputs 3+4: checks the channel choice too
        s.outputExclusive = false;
        SaveSettings(s);
        gSilent = false;
    }
    auto cleanup = [&] {
        if (fake.empty()) return;
        SaveSettings(saved);
        UnregisterFake();
    };

    if (!dll.empty()) {
        HMODULE m = LoadLibraryW(FromUtf8(dll).c_str());
        if (!m) { std::printf("can't load %s (error %lu)\n", dll.c_str(), GetLastError()); cleanup(); return 1; }
        using GetClassObject = HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, void **);
        auto get = reinterpret_cast<GetClassObject>(reinterpret_cast<void *>(GetProcAddress(m, "DllGetClassObject")));
        IClassFactory *factory = nullptr;
        if (!get || FAILED(get(kCLSID, IID_IClassFactory, reinterpret_cast<void **>(&factory)))) { std::printf("not a Varispeed driver\n"); cleanup(); return 1; }
        factory->CreateInstance(nullptr, kCLSID, reinterpret_cast<void **>(&gDriver));
        factory->Release();
    } else {
        CoCreateInstance(kCLSID, nullptr, CLSCTX_INPROC_SERVER, kCLSID, reinterpret_cast<void **>(&gDriver));
    }
    if (!gDriver) { std::printf("Varispeed ASIO driver not found. Install it, or pass --dll.\n"); cleanup(); return 1; }

    char name[64] = {};
    if (!gDriver->init(GetConsoleWindow())) {
        char err[128] = {};
        gDriver->getErrorMessage(err);
        std::printf("init failed: %s\n", err);
        cleanup();
        return 1;
    }
    gDriver->getDriverName(name);
    long ins = 0, outs = 0, minB, maxB, prefB, gran;
    gDriver->getChannels(&ins, &outs);
    gDriver->getBufferSize(&minB, &maxB, &prefB, &gran);
    std::printf("%s: %ld in / %ld out, buffers %ld-%ld (preferred %ld)\n", name, ins, outs, minB, maxB, prefB);
    if (gDriver->setSampleRate(gRate) != ASE_OK) { std::printf("rate %.0f not supported\n", gRate); cleanup(); return 1; }

    for (int c = 0; c < 2; c++) { gBuffers[c].isInput = ASIOFalse; gBuffers[c].channelNum = c; }
    static ASIOCallbacks callbacks = {BufferSwitch, SampleRateChanged, Message, BufferSwitchTimeInfo};
    if (gDriver->createBuffers(gBuffers, 2, gFrames, &callbacks) != ASE_OK) { std::printf("createBuffers failed\n"); cleanup(); return 1; }

    SharedBlock shared;
    VSShared *sh = shared.get();
    int failures = 0;
    struct Window { double speed, from, to; };
    std::vector<Window> windows;
    gDriver->start();
    Sleep(fake.empty() ? 500 : 1500);              // the output device opens in the background
    for (double speed : speeds) {
        sh->targetSpeed.store(speed);
        shared.wake();
        Sleep(1600);                                   // let the glide finish (two octaves up: 1.2 s)
        // Callback rate between two callbacks' own time stamps: DAW frames per real second.
        auto sample = [](uint64_t *count, double *t) {
            do { *count = gCallbacks.load(); *t = gLastCallback.load(); } while (*count != gCallbacks.load());
        };
        uint64_t c0, c1;
        double t0, t1;
        sample(&c0, &t0);
        Sleep(DWORD(seconds / speeds.size() * 1000));
        sample(&c1, &t1);
        windows.push_back({speed, t0, t1});
        double measured = t1 > t0 ? double(c1 - c0) * gFrames / (t1 - t0) / gRate : 0.0;
        VSStatus st{};
        shared.readStatus(&st);
        bool ok = std::fabs(measured / speed - 1) < 0.005;
        if (!ok) failures++;
        std::printf("%s speed %.3f: clock runs at %.4f x | output %s: %s, latency %.1f ms, dropouts %llu\n", ok ? "ok  " : "FAIL",
                    speed, measured, ToUtf8(st.outputName).c_str(), st.outputRunning ? "playing" : ToUtf8(st.problem).c_str(),
                    st.latencyMs, (unsigned long long)st.dropouts);
    }
    sh->targetSpeed.store(1.0);
    shared.wake();

    if (!fake.empty()) {
        // Latency: silence, then a step; the time from the DAW being asked for the step's first
        // buffer to the interface playing it.
        Sleep(1500);
        gSignal = kSilence;
        Sleep(500);
        gSignal = kStep;
        Sleep(600);
        VSStatus st{};
        shared.readStatus(&st);
        FakeAsioData d{};
        if (!GetFakeData(&d)) {
            std::printf("FAIL the fake interface played nothing (output: %s)\n", ToUtf8(st.problem).c_str());
            failures++;
        } else {
            bool asio = st.outputRunning && st.outputKind == kOutputAsio && st.outputChannels == 4 && d.bufferFrames <= 128;
            if (!asio) failures++;
            std::printf("%s output: %s, %d channels, buffer %ld frames at %.0f Hz, outputReady calls %lld, late buffers %lld\n",
                        asio ? "ok  " : "FAIL", st.outputKind == kOutputAsio ? "ASIO" : "not ASIO", st.outputChannels, d.bufferFrames,
                        d.sampleRate, d.outputReadyCalls, d.lateBuffers);
            for (const Window &w : windows) {
                double f = FrequencyBetween(d, w.from + 0.05, w.to);
                bool ok = std::fabs(f / (440.0 * w.speed) - 1) < 0.003;
                if (!ok) failures++;
                std::printf("%s played at speed %.3f: %.2f Hz (expected %.2f), clicks %d\n", ok ? "ok  " : "FAIL", w.speed, f,
                            440.0 * w.speed, Clicks(d, w.from + 0.05, w.to));
            }
            double step = gStepTime.load(), heard = -1;
            long long from = SampleAt(d, step);
            for (long long i = std::max(1LL, from); from >= 0 && i < d.frames; i++) {
                if (d.samples[i] >= 0.25f) {
                    double x = double(i - 1) + (0.25 - d.samples[i - 1]) / (d.samples[i] - d.samples[i - 1]);
                    heard = PlayTime(d, x);
                    break;
                }
            }
            double measured = heard > 0 ? (heard - step) * 1000 : -1;
            double deviceMs = 32 * 1000.0 / d.sampleRate;      // the fake reports 32 frames beyond its buffer
            bool ok = measured > 0 && measured < 40 && std::fabs(measured + deviceMs - st.latencyMs) < 4;
            if (!ok) failures++;
            std::printf("%s latency: measured %.1f ms to the interface (+%.1f ms it reports for itself), Varispeed reports %.1f ms; dropouts %llu\n",
                        ok ? "ok  " : "FAIL", measured, deviceMs, st.latencyMs, (unsigned long long)st.dropouts);
        }
    }

    gDriver->stop();
    gDriver->disposeBuffers();
    gDriver->Release();
    cleanup();
    CoUninitialize();
    std::printf(failures ? "%d FAILED\n" : "all ok\n", failures);
    return failures ? 1 : 0;
}
