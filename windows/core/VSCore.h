// Varispeed for Windows: the portable engine (no Windows APIs, so it can be tested anywhere).
//
//   Ramp      the speed curve. Glides are linear in 1/speed (constant semitones per DAW frame),
//             like the macOS driver's.
//   NextTick  schedules the DAW's buffer callbacks on the real-time axis: at speed s the DAW is
//             asked for a buffer of N frames every N / (rate * s) seconds.
//   Bridge    the DAW's buffers --> lock-free ring --> libsamplerate --> the output device.
//             A port of bridge/VSBridge.c: every buffer the DAW renders is stamped with the real
//             time its first frame sits at on the Varispeed timeline; the output plays that
//             timeline delayed by D seconds, resampling with the exact speed curve and steering
//             gently toward the stamped timeline. D adapts to the smallest safe value.
//
// All times are in seconds on one monotonic clock (QueryPerformanceCounter on Windows).
#pragma once

#include <atomic>
#include <cstdint>

struct SRC_STATE_tag;

namespace vs {

constexpr double kMinSpeed = 0.5;
constexpr double kMaxSpeed = 2.0;

// Glide limits. On macOS these came from Core Audio's clock estimation; here they keep glides
// tape-like and give the DAW time to adapt: an octave takes about 0.4 s down and 0.8 s up, as on
// the Mac at 128-frame buffers. Rates are in (1/speed) per second.
constexpr double kMinRampSeconds = 0.1;
constexpr double kRiseRate = 1.25;    // speeding up: |d(1/s)/dt|
constexpr double kFallRate = 2.5;     // slowing down

inline double ClampSpeed(double s) {
    if (!(s > 0)) return 1.0;          // also catches NaN
    return s < kMinSpeed ? kMinSpeed : (s > kMaxSpeed ? kMaxSpeed : s);
}

// The speed curve. One writer (glideTo / jumpTo), any number of lock-free readers.
class Ramp {
public:
    Ramp();
    double speedAt(double t) const;
    double target() const;
    // Starts a glide from wherever the speed is at `now` to `target` (clamped).
    void glideTo(double target, double now);
    void jumpTo(double speed);
    uint64_t generation() const { return seq_.load(std::memory_order_acquire) >> 1; }

private:
    struct Params { double from, to, start, dur; };
    Params read() const;
    void write(const Params &p);
    std::atomic<uint64_t> seq_{0};
    std::atomic<double> from_{1.0}, to_{1.0}, start_{0.0}, dur_{0.0};
};

// Real time of the DAW buffer after one that starts at `t` (frames long, DAW sample rate `rate`).
double NextTickTime(double t, uint32_t frames, double rate, const Ramp &ramp);

// The DAW's buffer clock. The driver's clock thread waits until due(), then calls tick(now),
// hands the DAW buffer it filled last time to the Bridge stamped with the returned time, and
// asks the DAW for the next buffer.
class TickClock {
public:
    void start(double now) { next_ = now; ticks_ = 0; }
    double due() const { return next_; }
    uint64_t ticks() const { return ticks_; }
    // If the thread fell far behind (DAW overloaded, system asleep), the clock re-anchors to
    // `now` instead of firing a burst of catch-up callbacks, and sets *reanchored.
    double tick(double now, uint32_t frames, double rate, const Ramp &ramp, bool *reanchored);

private:
    double next_ = 0;
    uint64_t ticks_ = 0;
};

class Recorder;

enum class Quality { Best = 0, Medium = 1, Fast = 2 };

struct BridgeStats {
    double inputRate = 0, outputRate = 0;   // nominal
    double speed = 0;                       // playback speed in the last output cycle
    double timelineErrorMs = 0;             // play position minus the stamped timeline
    double ringFillMs = 0, targetFillMs = 0;
    double latencyMs = 0;                   // D: stamped time to leaving the output buffer
    double cpuLoad = 0;
    uint64_t underruns = 0, overflows = 0, resets = 0, resyncs = 0, glitches = 0;
    uint64_t inputCycles = 0, outputCycles = 0;
};

class Bridge {
public:
    // Medium: 121 dB SNR, flat to 90% of Nyquist, ~1 ms look-ahead (Best needs ~3 ms).
    explicit Bridge(Quality q = Quality::Medium);
    ~Bridge();
    Bridge(const Bridge &) = delete;
    Bridge &operator=(const Bridge &) = delete;

    // Call while neither push() nor render() can run.
    void configure(double inputRate, uint32_t inputBufferFrames);

    // Producer (the clock thread): one DAW buffer, planar float. Null channels are silence.
    // `t` is the real time at which the buffer's first frame sits on the Varispeed timeline.
    void push(const float *left, const float *right, uint32_t frames, double t);

    // Consumer (the output thread): `frames` interleaved stereo frames that start playing at
    // real time `tStart`; `now` is the current time. Writes silence where there is nothing.
    void render(float *outStereo, uint32_t frames, double now, double tStart, double outputRate,
                const Ramp &ramp);

    void requestReset();                    // the timeline jumped (clock re-anchored, rate change)
    void setRecorder(Recorder *rec) { recorder_.store(rec, std::memory_order_release); }
    void resetCounters();
    BridgeStats stats() const;

    double cushionMs = 1.0;                 // spare audio kept beyond the measured minimum
    double errorSmoothingSeconds = 0.04;    // low-pass on the position error
    double correctionSeconds = 0.25;        // remove a position error over about this long
    double maxCorrection = 0.06;            // max rate change the steering may apply

private:
    static constexpr uint32_t kRingFrames = 1u << 16;
    static constexpr uint32_t kRingMask = kRingFrames - 1;
    static constexpr uint32_t kScratchFrames = 16384;
    static constexpr uint32_t kHistory = 2048;
    static constexpr uint32_t kHistoryMask = kHistory - 1;

    bool positionAt(double t, double inRate, double *outPos);
    void reset();
    uint32_t renderChunk(float *out, uint32_t frames, double now, double tStart, double outputRate,
                         const Ramp &ramp);

    Quality quality_;
    SRC_STATE_tag *src_ = nullptr;
    float *ring_ = nullptr, *srcIn_ = nullptr;
    std::atomic<uint64_t> writePos_{0}, readPos_{0};
    double histHost_[kHistory] = {};
    uint64_t histPos_[kHistory] = {};
    std::atomic<uint64_t> histCount_{0};
    uint64_t histFloor_ = 0;
    std::atomic<bool> resetRequested_{false};
    std::atomic<double> inNominal_{48000.0}, outNominal_{48000.0};
    uint32_t inBufferFrames_ = 256;

    // output-thread state
    bool primed_ = false;
    double playPos_ = 0, errLP_ = 0, delay_ = 0;
    double minSlack_ = 1.0, slackWindowStart_ = 0, clock_ = 0;
    double holdUntil_ = 0, lowSince_ = -1, lowestSlack_ = 0;
    bool stalled_ = false;                  // the last cycle ran out of input
    double resamplerDelayFrames_ = 0;
    float glitchX1_ = 0, glitchX2_ = 0, glitchPeak_ = 0;
    int glitchWarmup_ = 0;

    std::atomic<Recorder *> recorder_{nullptr};

    // stats
    std::atomic<double> statSpeed_{0}, statErr_{0}, statFill_{0}, statTarget_{0}, statCpu_{0};
    std::atomic<uint64_t> underruns_{0}, overflows_{0}, resets_{0}, resyncs_{0}, glitches_{0};
    std::atomic<uint64_t> inputCycles_{0}, outputCycles_{0};

public:
    // Measures CPU load of render() if set (seconds on any monotonic clock).
    double (*cpuClock)() = nullptr;
};

}  // namespace vs
