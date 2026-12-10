// Varispeed for Windows: portable engine. See VSCore.h.
//
// Realtime rules for push() and render(): no allocation, no locks, no logging. The two threads
// talk only through atomics.
#include "VSCore.h"
#include "VSRecorder.h"
#include "samplerate.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace vs {

// ---- Ramp

Ramp::Ramp() = default;

Ramp::Params Ramp::read() const {
    Params p;
    uint64_t s1, s2;
    do {
        s1 = seq_.load(std::memory_order_acquire);
        p.from = from_.load(std::memory_order_relaxed);
        p.to = to_.load(std::memory_order_relaxed);
        p.start = start_.load(std::memory_order_relaxed);
        p.dur = dur_.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        s2 = seq_.load(std::memory_order_relaxed);
    } while ((s1 & 1) || s1 != s2);
    return p;
}

void Ramp::write(const Params &p) {
    seq_.fetch_add(1, std::memory_order_acq_rel);          // odd: writing
    std::atomic_thread_fence(std::memory_order_release);
    from_.store(p.from, std::memory_order_relaxed);
    to_.store(p.to, std::memory_order_relaxed);
    start_.store(p.start, std::memory_order_relaxed);
    dur_.store(p.dur, std::memory_order_relaxed);
    seq_.fetch_add(1, std::memory_order_release);          // even: done
}

double Ramp::speedAt(double t) const {
    Params p = read();
    if (p.dur <= 0 || t >= p.start + p.dur) return p.to;
    if (t <= p.start) return p.from;
    double f = (t - p.start) / p.dur;
    return 1.0 / (1.0 / p.from + (1.0 / p.to - 1.0 / p.from) * f);
}

double Ramp::target() const { return read().to; }

void Ramp::glideTo(double target, double now) {
    target = ClampSpeed(target);
    double from = speedAt(now);
    if (std::fabs(from - target) < 1e-9 && std::fabs(read().to - target) < 1e-9) return;
    double rate = target > from ? kRiseRate : kFallRate;
    double dur = std::max(kMinRampSeconds, std::fabs(1.0 / from - 1.0 / target) / rate);
    write({from, target, now, dur});
}

void Ramp::jumpTo(double speed) {
    speed = ClampSpeed(speed);
    write({speed, speed, 0.0, 0.0});
}

double NextTickTime(double t, uint32_t frames, double rate, const Ramp &ramp) {
    // Solve  integral_t^(t+h) rate * s(u) du = frames  for h: a couple of midpoint iterations.
    double h = frames / (rate * ramp.speedAt(t));
    for (int i = 0; i < 2; i++) h = frames / (rate * ramp.speedAt(t + 0.5 * h));
    return t + h;
}

double TickClock::tick(double now, uint32_t frames, double rate, const Ramp &ramp, bool *reanchored) {
    double t = next_;
    double longestPeriod = frames / (rate * kMinSpeed);
    *reanchored = now - t > std::max(0.05, 4.0 * longestPeriod);
    if (*reanchored) t = now;
    next_ = NextTickTime(t, frames, rate, ramp);
    ticks_++;
    return t;
}



// ---- Bridge

namespace {
constexpr int kChannels = 2;
constexpr double kResyncSeconds = 0.03;        // position error beyond this -> jump instead of correcting
constexpr double kMinDelay = 0.001;
constexpr double kMaxDelay = 0.2;
// D's hard minimum: the output's buffer, the resampler's look-ahead, and this much for the clock
// thread waking a little late (it hands each DAW buffer over at the start of the next one).
constexpr double kWakeMarginSeconds = 0.0005;
// D adapts so that the spare input (slack) just before each DAW buffer arrives stays between
// lo = kLowSlackSeconds + cushion and lo + kSlackHysteresisSeconds.
constexpr double kLowSlackSeconds = 0.0005;
constexpr double kSlackHysteresisSeconds = 0.001;
constexpr double kSlackWindowSeconds = 2.0;    // slack is judged by its minimum over this long
constexpr double kDelayDecayStep = 0.0005;     // shorten D by at most this per window
constexpr double kMaxDelayStep = 0.025;        // lengthen D by at most this per step
// Don't shorten D again this soon after lengthening it; after a dropout, wait longer, so a
// system that stalls now and then keeps the latency that covers its stalls.
constexpr double kHoldAfterStepUpSeconds = 10;
constexpr double kHoldAfterDropoutSeconds = 120;
constexpr double kBigSlackSeconds = 0.03;
constexpr double kInputPausedSeconds = 0.1;    // no input for this long -> output silence, don't adapt
// The output buffer is resampled in pieces of at most this long, each at one exact ratio, so
// speed glides come out as many tiny steps (inaudible) and the read position stays exact.
constexpr double kMaxChunkSeconds = 0.0025;
constexpr double kPi = 3.14159265358979323846;

int SrcType(Quality q) {
    switch (q) {
        case Quality::Medium: return SRC_SINC_MEDIUM_QUALITY;
        case Quality::Fast: return SRC_SINC_FASTEST;
        default: return SRC_SINC_BEST_QUALITY;
    }
}

// Half the length of libsamplerate's sinc filters, in input frames: how far ahead of its
// position the resampler reads.
double SrcDelayFrames(Quality q) {
    switch (q) {
        case Quality::Medium: return 22438.0 / 491.0;
        case Quality::Fast: return 2464.0 / 128.0;
        default: return 340239.0 / 2381.0;
    }
}
}  // namespace

Bridge::Bridge(Quality q) : quality_(q) {
    ring_ = static_cast<float *>(std::calloc(size_t(kRingFrames) * kChannels, sizeof(float)));
    srcIn_ = static_cast<float *>(std::calloc(size_t(kScratchFrames) * kChannels, sizeof(float)));
    int err = 0;
    src_ = src_new(SrcType(q), kChannels, &err);
    resamplerDelayFrames_ = SrcDelayFrames(q);
    configure(48000.0, 256);
}

Bridge::~Bridge() {
    if (src_) src_delete(src_);
    std::free(ring_);
    std::free(srcIn_);
}

void Bridge::configure(double inputRate, uint32_t inputBufferFrames) {
    inNominal_.store(inputRate);
    inBufferFrames_ = inputBufferFrames ? inputBufferFrames : 256;
    writePos_.store(0);
    readPos_.store(0);
    histCount_.store(0);
    histFloor_ = 0;
    resetRequested_.store(false);
    if (src_) src_reset(src_);
    primed_ = false;
    playPos_ = errLP_ = 0;
    delay_ = 0;                                // set just above the minimum on the first cycle
    minSlack_ = 1.0;
    clock_ = slackWindowStart_ = 0;
    holdUntil_ = 0;
    stalled_ = false;
    lowSince_ = -1;
    lowestSlack_ = 0;
    glitchWarmup_ = 4096;
}

void Bridge::push(const float *left, const float *right, uint32_t frames, double t) {
    // The producer always writes, even if nobody is reading (output off): the reader resyncs
    // to the newest audio when it starts, and treats a lag of nearly a whole ring as overflow.
    uint64_t w = writePos_.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < frames; i++) {
        float *dst = &ring_[((w + i) & kRingMask) * kChannels];
        dst[0] = left ? left[i] : 0.0f;
        dst[1] = right ? right[i] : dst[0];
    }
    uint64_t n = histCount_.load(std::memory_order_relaxed);
    histHost_[n & kHistoryMask] = t;
    histPos_[n & kHistoryMask] = w;
    histCount_.store(n + 1, std::memory_order_release);
    writePos_.store(w + frames, std::memory_order_release);
    inputCycles_.fetch_add(1, std::memory_order_relaxed);
}

// Ring position the Varispeed timeline had reached at time t (interpolated between pushes,
// extrapolated past the newest one). False if t is older than the history.
bool Bridge::positionAt(double t, double inRate, double *outPos) {
    uint64_t n = histCount_.load(std::memory_order_acquire);
    if (n < 2 || n < histFloor_ + 2) return false;
    uint64_t newest = n - 1, oldest = n > kHistory - 16 ? n - (kHistory - 16) : 0;
    if (oldest < histFloor_) oldest = histFloor_;
    double tNew = histHost_[newest & kHistoryMask];
    if (t >= tNew) {
        *outPos = double(histPos_[newest & kHistoryMask]) + (t - tNew) * inRate;
        return true;
    }
    if (t < histHost_[oldest & kHistoryMask]) return false;
    uint64_t lo = oldest, hi = newest;                   // invariant: host[lo] <= t < host[hi]
    while (hi - lo > 1) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (histHost_[mid & kHistoryMask] <= t) lo = mid; else hi = mid;
    }
    double h0 = histHost_[lo & kHistoryMask], h1 = histHost_[hi & kHistoryMask];
    double p0 = double(histPos_[lo & kHistoryMask]), p1 = double(histPos_[hi & kHistoryMask]);
    *outPos = h1 > h0 ? p0 + (p1 - p0) * (t - h0) / (h1 - h0) : p0;
    return true;
}

void Bridge::reset() {
    if (src_) src_reset(src_);
    primed_ = false;
    histFloor_ = histCount_.load(std::memory_order_acquire);   // old timeline no longer valid
    delay_ = 0;
    stalled_ = false;
    glitchWarmup_ = 4096;
    resets_.fetch_add(1, std::memory_order_relaxed);
}

void Bridge::requestReset() { resetRequested_.store(true, std::memory_order_release); }

void Bridge::render(float *out, uint32_t frames, double now, double tStart, double outputRate,
                    const Ramp &ramp) {
    double t0 = cpuClock ? cpuClock() : 0.0;
    uint32_t maxChunk = std::max<uint32_t>(16, uint32_t(outputRate * kMaxChunkSeconds));
    uint32_t pieces = (frames + maxChunk - 1) / maxChunk;
    uint32_t done = 0;
    for (uint32_t i = 0; i < pieces; i++) {
        uint32_t n = (frames - done) / (pieces - i);
        // Every piece is rendered now; only its place on the output's timeline moves on.
        renderChunk(out + size_t(done) * kChannels, n, now, tStart + done / outputRate, outputRate, ramp);
        done += n;
    }
    if (cpuClock && frames)
        statCpu_.store((cpuClock() - t0) / (frames / outputRate), std::memory_order_relaxed);
}

uint32_t Bridge::renderChunk(float *res, uint32_t frames, double now, double tStart, double outRate,
                             const Ramp &ramp) {
    outputCycles_.fetch_add(1, std::memory_order_relaxed);
    if (resetRequested_.exchange(false, std::memory_order_acq_rel)) reset();

    double inNominal = inNominal_.load(std::memory_order_relaxed);
    outNominal_.store(outRate, std::memory_order_relaxed);
    double inRate = inNominal * ramp.speedAt(now);
    double dt = frames / outRate;
    clock_ += dt;
    double tEnd = tStart + dt;

    uint32_t produced = 0;
    double p0 = 0, p1 = 0;
    uint64_t w = writePos_.load(std::memory_order_acquire);
    uint64_t r = readPos_.load(std::memory_order_relaxed);

    // Input paused (DAW stopped its driver, or the clock is re-anchoring)? Play silence and
    // resync when it resumes, rather than treating the gap as an underrun and growing D.
    uint64_t hc = histCount_.load(std::memory_order_acquire);
    bool inputPaused = hc <= histFloor_ || now - histHost_[(hc - 1) & kHistoryMask] > kInputPausedSeconds + delay_;
    if (inputPaused) primed_ = false;
    // Fell so far behind that the producer overwrote what we were about to read?
    if (primed_ && w > r && w - r > kRingFrames - 4096) {
        overflows_.fetch_add(1, std::memory_order_relaxed);
        primed_ = false;
    }

    // D can never be less than how far ahead of now the output plays (its buffer) plus the
    // resampler's look-ahead: audio for later times doesn't exist yet.
    double lookaheadEstimate = resamplerDelayFrames_ * std::max(1.0, inRate / outRate) + 8.0;
    double floor = (tEnd - now) + kWakeMarginSeconds + lookaheadEstimate / inRate;
    double lo = kLowSlackSeconds + cushionMs / 1000.0;
    double hi = lo + kSlackHysteresisSeconds;
    if (delay_ <= 0) delay_ = floor + hi;      // fresh start: just above the minimum
    delay_ = std::clamp(std::max(delay_, floor), kMinDelay, kMaxDelay);

    if (!inputPaused && positionAt(tStart - delay_, inRate, &p0) && positionAt(tEnd - delay_, inRate, &p1) && p1 > p0) {
        double lookahead = resamplerDelayFrames_ * std::max(1.0, (p1 - p0) / frames) + 8.0;

        double err = playPos_ - p0;                          // > 0: ahead of the timeline
        // Playback stopped short for want of input (a stalled clock thread, an overloaded DAW):
        // carry on from where the sound stopped, and lengthen D by the gap, like tape that
        // paused, rather than skipping audio or catching up with a pitch bump.
        if (primed_ && stalled_ && err < 0 && -err < kMaxDelayStep * inRate) {
            delay_ = std::min(kMaxDelay, delay_ - err / inRate);
            lowSince_ = -1;                                  // this stall is accounted for
            if (!positionAt(tStart - delay_, inRate, &p0) || !positionAt(tEnd - delay_, inRate, &p1) || p1 <= p0) primed_ = false;
            err = playPos_ - p0;
        }

        // jump instead of correcting when far off (first cycle, very long stalls, resets)
        if (!primed_ || std::fabs(err) > kResyncSeconds * inRate) {
            double minPos = double(w) - double(kRingFrames - 8192);
            double target = std::max(p0, minPos);
            if (primed_) resyncs_.fetch_add(1, std::memory_order_relaxed);
            r = uint64_t(std::llround(std::max(0.0, target)));
            playPos_ = double(r);
            err = 0;
            errLP_ = 0;
            primed_ = true;
            src_reset(src_);
            glitchWarmup_ = 4096;
        }

        // Input frames this buffer covers, from the exact speed curve, plus a slow, smoothed
        // correction toward the stamped timeline (clock drift between QPC and the output device).
        double curveSpeed = ramp.speedAt(0.5 * (tStart + tEnd) - delay_);
        double span = curveSpeed * inNominal * dt;
        errLP_ += (err - errLP_) * std::min(1.0, dt / errorSmoothingSeconds);
        double nudge = errLP_ * dt / correctionSeconds;
        double maxNudge = maxCorrection * span;
        nudge = std::clamp(nudge, -maxNudge, maxNudge);
        double ratio = std::clamp(frames / (span - nudge), 1.0 / 256.0, 256.0);

        // How much spare input is there beyond what this cycle needs, once playback is where D
        // puts it? (Judged at the target, so a change of D counts at once, while the steering
        // still eases playback toward it.)
        double slack = (double(w) - (p0 + span + lookahead)) / inRate;
        if (clock_ - slackWindowStart_ > kSlackWindowSeconds) {
            if (clock_ > holdUntil_) {
                if (minSlack_ > kBigSlackSeconds + hi) delay_ -= minSlack_ - 0.5 * (lo + hi);   // resyncs once
                else if (minSlack_ > hi) delay_ -= std::min(kDelayDecayStep, minSlack_ - 0.5 * (lo + hi));
            }
            minSlack_ = slack;
            slackWindowStart_ = clock_;
        } else if (slack < minSlack_) {
            minSlack_ = slack;
        }
        // Too little spare input: lengthen D by the worst shortfall of the episode (a stalled
        // clock thread runs it down for as long as the stall lasts), once the episode is over.
        if (slack < lo) {
            if (lowSince_ < 0) { lowSince_ = clock_; lowestSlack_ = slack; }
            lowestSlack_ = std::min(lowestSlack_, slack);
        }
        if (lowSince_ >= 0 && (slack >= lo || clock_ - lowSince_ > 0.05)) {
            delay_ += std::clamp(0.5 * (lo + hi) - lowestSlack_, 0.00025, kMaxDelayStep);
            holdUntil_ = std::max(holdUntil_, clock_ + kHoldAfterStepUpSeconds);
            lowSince_ = slack < lo ? clock_ : -1.0;
            lowestSlack_ = slack;
        }
        delay_ = std::clamp(std::max(delay_, floor), kMinDelay, kMaxDelay);

        for (int guard = 0; produced < frames && guard < 16; guard++) {
            w = writePos_.load(std::memory_order_acquire);
            uint64_t avail = w > r ? w - r : 0;
            uint64_t want = uint64_t(std::ceil((frames - produced) / ratio)) + 8;
            uint64_t n = std::min<uint64_t>({avail, want, kScratchFrames});
            for (uint64_t i = 0; i < n; i++) {
                const float *s = &ring_[((r + i) & kRingMask) * kChannels];
                srcIn_[i * kChannels] = s[0];
                srcIn_[i * kChannels + 1] = s[1];
            }
            SRC_DATA d{};
            d.data_in = srcIn_;
            d.data_out = res + size_t(produced) * kChannels;
            d.input_frames = long(n);
            d.output_frames = long(frames - produced);
            d.end_of_input = 0;
            d.src_ratio = ratio;
            // A step to the new ratio (libsamplerate would otherwise ease into it over the
            // call, and read a little more or less input than playPos_ accounts for).
            src_set_ratio(src_, ratio);
            if (src_process(src_, &d) != 0) break;
            r += uint64_t(d.input_frames_used);
            produced += uint32_t(d.output_frames_gen);
            if (d.input_frames_used == 0 && d.output_frames_gen == 0) break;   // starved
        }
        readPos_.store(r, std::memory_order_release);
        playPos_ += produced / ratio;              // exactly where the resampler now stands
        stalled_ = produced < frames;
        if (stalled_) {
            underruns_.fetch_add(1, std::memory_order_relaxed);
            holdUntil_ = clock_ + kHoldAfterDropoutSeconds;   // keep the D this leads to for a while
        }
        statSpeed_.store(span / dt / inNominal, std::memory_order_relaxed);
        statErr_.store(err / inRate, std::memory_order_relaxed);
    }
    if (produced < frames) std::memset(res + size_t(produced) * kChannels, 0, size_t(frames - produced) * kChannels * sizeof(float));

    // Test-tone glitch detector (only meaningful while a pure tone <= 880 Hz plays; used by tests):
    // a sine's second difference never exceeds A*w^2; missing / repeated samples spike far above.
    double wmax = 2.0 * kPi * 1000.0 / outRate;
    for (uint32_t i = 0; i < frames; i++) {
        float v = res[i * kChannels];
        float a = std::fabs(v);
        glitchPeak_ = a > glitchPeak_ ? a : glitchPeak_ * 0.99999f;
        float d2 = v - 2.0f * glitchX1_ + glitchX2_;
        if (glitchWarmup_ > 0) glitchWarmup_--;
        else if (glitchPeak_ > 0.01f && std::fabs(d2) > 4.0 * glitchPeak_ * wmax * wmax + 1e-4) {
            glitches_.fetch_add(1, std::memory_order_relaxed);
            glitchWarmup_ = 64;
        }
        glitchX2_ = glitchX1_;
        glitchX1_ = v;
    }

    if (Recorder *rec = recorder_.load(std::memory_order_acquire)) rec->push(res, frames);

    statFill_.store((double(w) - playPos_) / inRate, std::memory_order_relaxed);
    statTarget_.store(delay_, std::memory_order_relaxed);
    return produced;
}

void Bridge::resetCounters() {
    underruns_ = 0; overflows_ = 0; resets_ = 0; resyncs_ = 0; glitches_ = 0;
}

BridgeStats Bridge::stats() const {
    BridgeStats s;
    s.inputRate = inNominal_.load();
    s.outputRate = outNominal_.load();
    s.speed = statSpeed_.load();
    s.timelineErrorMs = statErr_.load() * 1000.0;
    s.ringFillMs = statFill_.load() * 1000.0;
    s.targetFillMs = statTarget_.load() * 1000.0;
    // The resampler's output is centred on playPos_ (it looks ahead rather than lagging), so
    // a frame stamped t plays at exactly t + D.
    s.latencyMs = s.targetFillMs;
    s.cpuLoad = statCpu_.load();
    s.underruns = underruns_.load();
    s.overflows = overflows_.load();
    s.resets = resets_.load();
    s.resyncs = resyncs_.load();
    s.glitches = glitches_.load();
    s.inputCycles = inputCycles_.load();
    s.outputCycles = outputCycles_.load();
    return s;
}



}  // namespace vs
