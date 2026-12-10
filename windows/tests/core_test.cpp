// Simulation test for the portable engine (runs anywhere, no audio hardware, no real time).
//
// A simulated DAW renders a 440 Hz sine in 256-frame buffers whenever the TickClock asks for
// one (with wake-up jitter, like the driver's clock thread). A simulated output device pulls
// audio from the Bridge at its own rate and clock drift. The speed glides around. Checks:
// no glitches, no underruns or resyncs after start-up, the pitch follows the speed exactly,
// and the recorder writes a WAV at the DAW's rate.
#include "../core/VSCore.h"
#include "../core/VSRecorder.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <vector>

using namespace vs;

namespace {
int failures = 0;
void Check(bool ok, const char *what) {
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

struct Result {
    BridgeStats stats;
    std::vector<float> out;          // left channel, at the output's nominal rate
    double outRate;
};

struct Scenario {
    double dawRate = 48000, outRate = 44100;
    uint32_t dawBuffer = 256, outPeriod = 441;
    double outDriftPPM = 80;          // output device runs fast vs the system clock
    double clockJitter = 0.0008;      // clock thread wakes up to this late
    double outJitter = 0.0005;
    double seconds = 10;
    Recorder *recorder = nullptr;
    // speed changes: (time, target)
    std::vector<std::pair<double, double>> changes;
};

Result Run(const Scenario &sc) {
    Ramp ramp;
    Bridge bridge(Quality::Best);
    bridge.configure(sc.dawRate, sc.dawBuffer);
    if (sc.recorder) bridge.setRecorder(sc.recorder);
    TickClock clock;
    std::mt19937 rng(1234);
    std::uniform_real_distribution<double> u(0.0, 1.0);

    std::vector<float> dawL(sc.dawBuffer), dawR(sc.dawBuffer);
    double phase = 0;
    auto renderDaw = [&] {
        for (uint32_t i = 0; i < sc.dawBuffer; i++) {
            dawL[i] = dawR[i] = 0.5f * float(std::sin(phase));
            phase += 2 * 3.14159265358979 * 440.0 / sc.dawRate;
        }
    };

    Result res;
    res.outRate = sc.outRate;
    std::vector<float> buf(size_t(sc.outPeriod) * 2);
    const double t0 = 1000.0;                       // arbitrary epoch
    clock.start(t0);
    bool havePending = false;
    double nextOut = t0 + 0.003;
    size_t change = 0;
    double outPeriodSeconds = sc.outPeriod / (sc.outRate * (1 + sc.outDriftPPM * 1e-6));
    double tickWake = clock.due();
    double outWake = nextOut;
    while (true) {
        double now = std::min(tickWake, outWake);
        if (now > t0 + sc.seconds) break;
        while (change < sc.changes.size() && t0 + sc.changes[change].first <= now) {
            ramp.glideTo(sc.changes[change].second, t0 + sc.changes[change].first);
            change++;
        }
        if (tickWake <= outWake) {
            bool reanchored = false;
            double stamp = clock.tick(now, sc.dawBuffer, sc.dawRate, ramp, &reanchored);
            if (reanchored) bridge.requestReset();
            if (havePending) bridge.push(dawL.data(), dawR.data(), sc.dawBuffer, stamp);
            renderDaw();
            havePending = true;
            tickWake = clock.due() + sc.clockJitter * u(rng);
        } else {
            double padding = 2 * outPeriodSeconds;
            bridge.render(buf.data(), sc.outPeriod, now, now + padding, sc.outRate, ramp);
            for (uint32_t i = 0; i < sc.outPeriod; i++) res.out.push_back(buf[i * 2]);
            if (getenv("VS_TRACE")) { BridgeStats s = bridge.stats(); static uint64_t lu=0; if (s.underruns!=lu || res.out.size() % (sc.outPeriod*20) == 0) { lu=s.underruns; std::printf("t=%.3f D=%.1f fill=%.1f err=%.3f under=%llu resync=%llu speed=%.3f\n", now-t0, s.targetFillMs, s.ringFillMs, s.timelineErrorMs, (unsigned long long)s.underruns, (unsigned long long)s.resyncs, s.speed);} }
            nextOut += outPeriodSeconds;
            outWake = std::max(now, nextOut + sc.outJitter * u(rng));
        }
    }
    res.stats = bridge.stats();
    return res;
}

// Frequency of the output between two times (seconds since start), by interpolated zero crossings.
double Frequency(const Result &r, double from, double to) {
    size_t a = size_t(from * r.outRate), b = std::min(r.out.size(), size_t(to * r.outRate));
    double first = -1, last = -1;
    int count = 0;
    for (size_t i = a + 1; i < b; i++) {
        if (r.out[i - 1] < 0 && r.out[i] >= 0) {
            double x = (i - 1) + r.out[i - 1] / (r.out[i - 1] - r.out[i]);
            if (first < 0) first = x; else count++;
            last = x;
        }
    }
    return count > 0 ? count / ((last - first) / r.outRate) : 0;
}

void TestRamp() {
    Ramp r;
    Check(r.speedAt(0) == 1.0, "ramp starts at 100%");
    r.glideTo(0.5, 10.0);
    Check(std::fabs(r.speedAt(10.0) - 1.0) < 1e-12, "glide starts from the current speed");
    Check(std::fabs(r.speedAt(10.4) - 0.5) < 1e-12, "an octave down takes 0.4 s");
    r.glideTo(1.0, 20.0);
    Check(std::fabs(r.speedAt(20.79) - 1.0) > 1e-3 && std::fabs(r.speedAt(20.8) - 1.0) < 1e-12, "an octave up takes 0.8 s");
    r.glideTo(5.0, 30.0);
    Check(r.target() == kMaxSpeed, "target clamped to 200%");
    r.jumpTo(0.75);
    Check(r.speedAt(0) == 0.75 && r.speedAt(1e9) == 0.75, "jump");
    // Tick spacing matches the speed: 256 frames at 48 kHz and 50% take 10.667 ms.
    r.jumpTo(0.5);
    Check(std::fabs(NextTickTime(5.0, 256, 48000, r) - (5.0 + 256 / 24000.0)) < 1e-12, "tick spacing at 50%");
    // Over a glide, the clock's DAW frames follow the integral of the speed curve.
    r.jumpTo(1.0);
    r.glideTo(2.0, 0.0);
    double t = 0;
    uint64_t frames = 0;
    while (t < 1.0) { t = NextTickTime(t, 64, 48000, r); frames += 64; }
    // integral of s over [0,T] for 1/s linear: ln(s(T)/s(0)) / k with k = d(1/s)/dt
    double dur = (1.0 - 0.5) / kRiseRate, k = -0.5 / dur;
    double expected = 48000 * (std::log(1.0 + k * dur) / k + (t - dur) * 2.0);
    Check(std::fabs(double(frames) - expected) < 2.0, "clock integrates the glide exactly");
}

void TestSteady(double speed) {
    Scenario sc;
    sc.seconds = 4;
    sc.changes = {{0.0, speed}};
    Result r = Run(sc);
    double f = Frequency(r, 2.0, 3.9);
    double expected = 440.0 * speed / (1 + sc.outDriftPPM * 1e-6);
    char msg[200];
    std::snprintf(msg, sizeof msg, "steady %.0f%%: %.3f Hz (expected %.3f), glitches %llu, underruns %llu, resyncs %llu, latency %.1f ms",
                  speed * 100, f, expected, (unsigned long long)r.stats.glitches, (unsigned long long)r.stats.underruns,
                  (unsigned long long)r.stats.resyncs, r.stats.latencyMs);
    Check(std::fabs(f / expected - 1) < 2e-4 && r.stats.glitches == 0 && r.stats.resyncs == 0, msg);
}

void TestGlides(uint32_t dawBuffer, double outRate, uint32_t outPeriod) {
    Scenario sc;
    sc.dawBuffer = dawBuffer;
    sc.outRate = outRate;
    sc.outPeriod = outPeriod;
    sc.seconds = 12;
    sc.changes = {{1.0, 0.5}, {2.5, 2.0}, {4.0, 0.75}, {5.0, 1.5}, {5.05, 0.6}, {5.1, 1.9}, {5.2, 0.5}, {6.5, 1.0}};
    for (int i = 0; i < 40; i++) sc.changes.push_back({8.0 + i * 0.03, 0.5 + 1.5 * std::fabs(std::sin(i * 0.7))});
    sc.changes.push_back({9.5, 1.0});
    Result r = Run(sc);
    double f = Frequency(r, 11.0, 11.9);
    char msg[240];
    std::snprintf(msg, sizeof msg, "glides (DAW %u frames, output %.0f Hz / %u): end pitch %.3f Hz, glitches %llu, underruns %llu, resyncs %llu, max latency %.1f ms",
                  dawBuffer, outRate, outPeriod, f, (unsigned long long)r.stats.glitches, (unsigned long long)r.stats.underruns,
                  (unsigned long long)r.stats.resyncs, r.stats.latencyMs);
    // Start-up primes once (one underrun-free resync is not counted); glides must be clean.
    Check(r.stats.glitches == 0 && r.stats.resyncs == 0 && r.stats.underruns <= 1 && std::fabs(f / 440.0 - 1) < 3e-4, msg);
}

void TestRecorder() {
    auto path = std::filesystem::temp_directory_path() / "varispeed_core_test.wav";
    Recorder rec;
    Check(rec.start(path, 44100), "recorder starts");
    Scenario sc;
    sc.seconds = 2;
    sc.recorder = &rec;
    sc.changes = {{0.0, 0.8}};
    Run(sc);
    RecorderStatus st = rec.status();
    Check(st.recording && st.seconds > 1.9 && st.droppedFrames == 0, "recorder captured what the output played");
    Check(rec.stop(48000), "recorder stops and converts to the DAW's rate");
    int rate = 0;
    double secs = 0;
    Check(ReadWavInfo(path, &rate, &secs) && rate == 48000 && std::fabs(secs - 2.0) < 0.05, "take is a 48 kHz WAV of the right length");
    std::filesystem::remove(path);
}
}  // namespace

int main() {
    TestRamp();
    for (double s : {0.5, 0.75, 1.0, 1.5, 2.0}) TestSteady(s);
    TestGlides(256, 44100, 441);
    TestGlides(64, 48000, 480);
    TestGlides(32, 48000, 144);
    TestGlides(1024, 96000, 960);
    TestRecorder();
    std::printf(failures ? "\n%d FAILED\n" : "\nall passed\n", failures);
    return failures ? 1 : 0;
}
