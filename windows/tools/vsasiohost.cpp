// vsasiohost: loads the Varispeed ASIO driver the way a DAW does, plays a 440 Hz test tone
// through it, changes the speed, and reports how fast the driver's clock really runs.
//
//   vsasiohost [--dll path\to\VarispeedASIO.dll] [--seconds 6] [--buffer 256] [--rate 48000]
//              [--speeds 1,0.5,2,1] [--silent]
//
// Without --dll it uses the registered driver (HKLM\SOFTWARE\ASIO\Varispeed). With --silent
// the tone is not played (the passthrough still runs). Exits non-zero if the clock is off.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../common/VSDevices.h"
#include "../common/VSShared.h"
#include "../driver/asio.h"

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

IASIO *gDriver = nullptr;
ASIOBufferInfo gBuffers[2];
long gFrames = 256;
double gRate = 48000, gPhase = 0;
bool gSilent = false;
std::atomic<uint64_t> gCallbacks{0};
std::atomic<double> gLastCallback{0};

void Render(long index) {
    for (long i = 0; i < gFrames; i++) {
        float v = gSilent ? 0.0f : 0.2f * float(std::sin(gPhase));
        gPhase += 2 * 3.14159265358979 * 440.0 / gRate;
        if (gPhase > 2 * 3.14159265358979) gPhase -= 2 * 3.14159265358979;
        static_cast<float *>(gBuffers[0].buffers[index])[i] = v;
        static_cast<float *>(gBuffers[1].buffers[index])[i] = v;
    }
    gLastCallback.store(Now());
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
}  // namespace

int main(int argc, char **argv) {
    std::string dll;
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
        else { std::printf("unknown option %s\n", a.c_str()); return 2; }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    if (!dll.empty()) {
        HMODULE m = LoadLibraryW(FromUtf8(dll).c_str());
        if (!m) { std::printf("can't load %s (error %lu)\n", dll.c_str(), GetLastError()); return 1; }
        using GetClassObject = HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, void **);
        auto get = reinterpret_cast<GetClassObject>(reinterpret_cast<void *>(GetProcAddress(m, "DllGetClassObject")));
        IClassFactory *factory = nullptr;
        if (!get || FAILED(get(kCLSID, IID_IClassFactory, reinterpret_cast<void **>(&factory)))) { std::printf("not a Varispeed driver\n"); return 1; }
        factory->CreateInstance(nullptr, kCLSID, reinterpret_cast<void **>(&gDriver));
        factory->Release();
    } else {
        CoCreateInstance(kCLSID, nullptr, CLSCTX_INPROC_SERVER, kCLSID, reinterpret_cast<void **>(&gDriver));
    }
    if (!gDriver) { std::printf("Varispeed ASIO driver not found. Install it, or pass --dll.\n"); return 1; }

    char name[64] = {};
    if (!gDriver->init(GetConsoleWindow())) {
        char err[128] = {};
        gDriver->getErrorMessage(err);
        std::printf("init failed: %s\n", err);
        return 1;
    }
    gDriver->getDriverName(name);
    long ins = 0, outs = 0, minB, maxB, prefB, gran;
    gDriver->getChannels(&ins, &outs);
    gDriver->getBufferSize(&minB, &maxB, &prefB, &gran);
    std::printf("%s: %ld in / %ld out, buffers %ld-%ld (preferred %ld)\n", name, ins, outs, minB, maxB, prefB);
    if (gDriver->setSampleRate(gRate) != ASE_OK) { std::printf("rate %.0f not supported\n", gRate); return 1; }

    for (int c = 0; c < 2; c++) { gBuffers[c].isInput = ASIOFalse; gBuffers[c].channelNum = c; }
    static ASIOCallbacks callbacks = {BufferSwitch, SampleRateChanged, Message, BufferSwitchTimeInfo};
    if (gDriver->createBuffers(gBuffers, 2, gFrames, &callbacks) != ASE_OK) { std::printf("createBuffers failed\n"); return 1; }

    SharedBlock shared;
    VSShared *sh = shared.get();
    int failures = 0;
    gDriver->start();
    Sleep(500);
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
        double measured = t1 > t0 ? double(c1 - c0) * gFrames / (t1 - t0) / gRate : 0.0;
        VSStatus st{};
        shared.readStatus(&st);
        bool ok = std::fabs(measured / speed - 1) < 0.005;
        if (!ok) failures++;
        std::printf("%s speed %.3f: clock runs at %.4f x | output %s: %s, latency %.0f ms, dropouts %llu\n", ok ? "ok  " : "FAIL",
                    speed, measured, ToUtf8(st.outputName).c_str(), st.outputRunning ? "playing" : ToUtf8(st.problem).c_str(),
                    st.latencyMs, (unsigned long long)st.dropouts);
    }
    sh->targetSpeed.store(1.0);
    shared.wake();
    gDriver->stop();
    gDriver->disposeBuffers();
    gDriver->Release();
    CoUninitialize();
    std::printf(failures ? "%d FAILED\n" : "all ok\n", failures);
    return failures ? 1 : 0;
}
