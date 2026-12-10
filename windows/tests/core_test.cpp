// Simulation test for the portable engine (runs anywhere, no audio hardware, no real time).
//
// A simulated DAW renders a 440 Hz sine in 256-frame buffers whenever the TickClock asks for
// one (with wake-up jitter, like the driver's clock thread). A simulated output device pulls
// audio from the Bridge at its own rate and clock drift. The speed glides around. Checks:
// no glitches, no underruns or resyncs after start-up, the pitch follows the speed exactly,
// and the recorder writes a WAV at the DAW's rate.
#include "../core/VSCore.h"
#include "../core/VSRecorder.h"

#include <algorithm>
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
    double latency = -1;             // step scenarios: DAW buffer request to the speaker, seconds
};

struct Scenario {
    double dawRate = 48000, outRate = 44100;
    uint32_t dawBuffer = 256, outPeriod = 441;
    double outDriftPPM = 80;          // output device runs fast vs the system clock
    double clockJitter = 0.0008;      // clock thread wakes up to this late
    double outJitter = 0.0005;
    double seconds = 10;
    double outAhead = 2;              // output periods queued ahead of the one being written
    double outDeviceLatency = 0;      // from leaving the output buffer to the speaker, seconds
    double stepAt = -1;               // >= 0: the DAW plays silence, then a DC step from here
    double stallEvery = 0, stallSeconds = 0;   // the clock thread now and then wakes this late
    Quality quality = Quality::Medium;
    Recorder *recorder = nullptr;
    // speed changes: (time, target)
    std::vector<std::pair<double, double>> changes;
};

Result Run(const Scenario &sc) {
    Ramp ramp;
    Bridge bridge(sc.quality);
    bridge.configure(sc.dawRate, sc.dawBuffer);
    if (sc.recorder) bridge.setRecorder(sc.recorder);
    TickClock clock;
    std::mt19937 rng(1234);
    std::uniform_real_distribution<double> u(0.0, 1.0);

    std::vector<float> dawL(sc.dawBuffer), dawR(sc.dawBuffer);
    double phase = 0, stepTime = -1;   // stepTime: when the DAW was asked for the step's buffer
    const double t0 = 1000.0;                       // arbitrary epoch
    auto renderDaw = [&](double requested) {
        if (sc.stepAt >= 0) {
            if (stepTime < 0 && requested >= t0 + sc.stepAt) stepTime = requested;
            for (uint32_t i = 0; i < sc.dawBuffer; i++) dawL[i] = dawR[i] = stepTime < 0 ? 0.0f : 0.5f;
            return;
        }
        for (uint32_t i = 0; i < sc.dawBuffer; i++) {
            dawL[i] = dawR[i] = 0.5f * float(std::sin(phase));
            phase += 2 * 3.14159265358979 * 440.0 / sc.dawRate;
        }
    };

    Result res;
    res.outRate = sc.outRate;
    std::vector<float> buf(size_t(sc.outPeriod) * 2);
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
            renderDaw(stamp);
            havePending = true;
            tickWake = clock.due() + sc.clockJitter * u(rng);
            if (sc.stallEvery > 0 && std::floor((tickWake - t0) / sc.stallEvery) > std::floor((now - t0) / sc.stallEvery))
                tickWake += sc.stallSeconds;
        } else {
            // The device plays on its own clock: this buffer starts after the ones queued ahead.
            double tStart = nextOut + sc.outAhead * outPeriodSeconds;
            bridge.render(buf.data(), sc.outPeriod, now, tStart, sc.outRate, ramp);
            for (uint32_t i = 0; i < sc.outPeriod; i++) {
                if (stepTime >= 0 && res.latency < 0 && buf[i * 2] >= 0.25f) {
                    float a = i ? buf[i * 2 - 2] : 0.0f;
                    double x = i ? (i - 1) + (0.25 - a) / (buf[i * 2] - a) : 0.0;
                    res.latency = tStart + x * outPeriodSeconds / sc.outPeriod + sc.outDeviceLatency - stepTime;
                }
                res.out.push_back(buf[i * 2]);
            }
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

// The typical frequency over short windows: insensitive to the odd sub-ms adjustment of D (the
// engine eases those in over a quarter second, a few cents at most), not to a wrong pitch.
double MedianFrequency(const Result &r, double from, double to) {
    std::vector<double> f;
    for (double a = from; a + 0.25 <= to; a += 0.25) f.push_back(Frequency(r, a, a + 0.25));
    std::sort(f.begin(), f.end());
    return f.empty() ? 0 : f[f.size() / 2];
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
    double f = MedianFrequency(r, 1.0, 3.9);
    double expected = 440.0 * speed / (1 + sc.outDriftPPM * 1e-6);
    char msg[200];
    std::snprintf(msg, sizeof msg, "steady %.0f%%: %.3f Hz (expected %.3f), glitches %llu, underruns %llu, resyncs %llu, latency %.1f ms",
                  speed * 100, f, expected, (unsigned long long)r.stats.glitches, (unsigned long long)r.stats.underruns,
                  (unsigned long long)r.stats.resyncs, r.stats.latencyMs);
    Check(std::fabs(f / expected - 1) < 1e-4 && r.stats.glitches == 0 && r.stats.resyncs == 0, msg);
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
    double f = MedianFrequency(r, 10.5, 11.9);
    char msg[240];
    std::snprintf(msg, sizeof msg, "glides (DAW %u frames, output %.0f Hz / %u): end pitch %.3f Hz, glitches %llu, underruns %llu, resyncs %llu, max latency %.1f ms",
                  dawBuffer, outRate, outPeriod, f, (unsigned long long)r.stats.glitches, (unsigned long long)r.stats.underruns,
                  (unsigned long long)r.stats.resyncs, r.stats.latencyMs);
    // Start-up primes once (one underrun-free resync is not counted); glides must be clean.
    Check(r.stats.glitches == 0 && r.stats.resyncs == 0 && r.stats.underruns <= 1 && std::fabs(f / 440.0 - 1) < 3e-4, msg);
}

// How long a DAW buffer takes to reach the speaker, for typical output paths. The DAW renders
// silence, then a step; the time from the DAW being asked for the step's buffer to the step's
// midpoint at the speaker is the latency (it includes the DAW buffer, as on any interface).
// Now and then Windows wakes the clock thread a few ms late. Short stalls must be covered by the
// cushion. A longer one may cause one dropout (the sound pauses, then carries on where it
// stopped); after that, D covers it and the later ones must be clean.
void TestStalls(double stall, uint64_t maxDropouts) {
    Scenario sc;
    sc.outRate = 48000;
    sc.outPeriod = 64;
    sc.outAhead = 1;
    sc.dawBuffer = 128;
    sc.clockJitter = 0.0003;
    sc.outJitter = 0.0002;
    sc.seconds = 40;
    sc.stallEvery = 1.7;
    sc.stallSeconds = stall;
    sc.changes = {{0.0, 1.0}};
    Result r = Run(sc);
    char msg[200];
    std::snprintf(msg, sizeof msg, "%.0f ms clock stalls every 1.7 s for 40 s: %llu cycles short, %llu resyncs, latency now %.1f ms",
                  stall * 1000, (unsigned long long)r.stats.underruns, (unsigned long long)r.stats.resyncs, r.stats.latencyMs);
    Check(r.stats.underruns <= maxDropouts && r.stats.resyncs == 0 && r.stats.latencyMs < stall * 1000 + 10, msg);
}

struct OutputModel {
    const char *name;
    uint32_t period;          // frames at 48 kHz
    double ahead;             // periods queued ahead
    double deviceLatency;     // seconds after leaving our buffer (Windows' mixer, converters...)
    double maxLatencyMs;      // at 100%, DAW buffer 128: fail above this
};

void TestLatency() {
    const OutputModel models[] = {
        {"WASAPI shared (10 ms)", 480, 1, 0.013, 45},
        {"WASAPI shared (5 ms)", 240, 1, 0.008, 25},
        {"WASAPI exclusive (3 ms)", 144, 1, 0.0015, 15},
        {"ASIO 128", 128, 1, 0.002, 14},
        {"ASIO 64", 64, 1, 0.0015, 12},
    };
    for (const OutputModel &m : models) {
        for (uint32_t daw : {128u, 256u}) {
            char line[300];
            int n = std::snprintf(line, sizeof line, "latency, %-24s DAW %3u:", m.name, daw);
            bool ok = true;
            for (double speed : {0.5, 1.0, 2.0}) {
                Scenario sc;
                sc.dawBuffer = daw;
                sc.outRate = 48000;
                sc.outPeriod = m.period;
                sc.outAhead = m.ahead;
                sc.outDeviceLatency = m.deviceLatency;
                sc.clockJitter = 0.0005;
                sc.outJitter = 0.0003;
                sc.seconds = 12;
                sc.stepAt = 11;
                sc.changes = {{0.0, speed}};
                Result r = Run(sc);
                n += std::snprintf(line + n, sizeof line - n, "  %3.0f%% %5.1f ms", speed * 100, r.latency * 1000);
                if (r.latency <= 0 || r.stats.underruns > 1 || r.stats.resyncs > 0) ok = false;
                if (speed == 1.0 && daw == 128 && r.latency * 1000 > m.maxLatencyMs) ok = false;
            }
            Check(ok, line);
        }
    }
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
    TestStalls(0.003, 0);
    TestStalls(0.012, 12);       // one stall's worth of 1.3 ms cycles
    TestLatency();
    std::printf(failures ? "\n%d FAILED\n" : "\nall passed\n", failures);
    return failures ? 1 : 0;
}
