// Varispeed for Windows: WAV recorder. See VSRecorder.h.
#include "VSRecorder.h"
#include "samplerate.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <vector>

namespace vs {

namespace {
constexpr long kWavHeaderBytes = 58;    // RIFF + fmt (18) + fact + data headers

void PutU32(uint8_t *p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }
void PutU16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
uint32_t GetU32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }

// 32-bit IEEE float stereo WAV header (WAVE_FORMAT_IEEE_FLOAT with an 18-byte fmt and a fact chunk).
void WriteWavHeader(std::FILE *f, double sampleRate, uint64_t frames) {
    uint8_t h[kWavHeaderBytes];
    uint32_t dataBytes = uint32_t(frames * 2 * sizeof(float));
    uint32_t rate = uint32_t(std::llround(sampleRate));
    std::memcpy(h, "RIFF", 4);      PutU32(h + 4, kWavHeaderBytes - 8 + dataBytes);
    std::memcpy(h + 8, "WAVE", 4);
    std::memcpy(h + 12, "fmt ", 4); PutU32(h + 16, 18);
    PutU16(h + 20, 3);                                   // IEEE float
    PutU16(h + 22, 2);                                   // channels
    PutU32(h + 24, rate);
    PutU32(h + 28, rate * 2 * sizeof(float));
    PutU16(h + 32, 2 * sizeof(float));                   // block align
    PutU16(h + 34, 32);                                  // bits per sample
    PutU16(h + 36, 0);                                   // cbSize
    std::memcpy(h + 38, "fact", 4); PutU32(h + 42, 4); PutU32(h + 46, uint32_t(frames));
    std::memcpy(h + 50, "data", 4); PutU32(h + 54, dataBytes);
    std::fseek(f, 0, SEEK_SET);
    std::fwrite(h, 1, sizeof h, f);
}

bool ConvertFile(const std::filesystem::path &path, double fromRate, double toRate, uint64_t frames) {
    std::filesystem::path tmp = path;
    tmp += ".converting";
    std::FILE *in = OpenFile(path, "rb"), *out = OpenFile(tmp, "wb");
    if (!in || !out) { if (in) std::fclose(in); if (out) std::fclose(out); return false; }
    int err = 0;
    SRC_STATE *src = src_new(SRC_SINC_BEST_QUALITY, 2, &err);
    if (!src) { std::fclose(in); std::fclose(out); return false; }

    constexpr long kChunk = 8192;
    double ratio = toRate / fromRate;
    long outCap = long(std::ceil(kChunk * ratio)) + 256;
    std::vector<float> ib(size_t(kChunk) * 2), ob(size_t(outCap) * 2);
    WriteWavHeader(out, toRate, 0);
    std::fseek(in, kWavHeaderBytes, SEEK_SET);

    uint64_t outFrames = 0, remaining = frames;
    bool ok = true, eof = false;
    long have = 0, offset = 0;                            // unconsumed input frames in ib
    while (ok) {
        if (have == 0 && !eof) {
            long n = long(remaining < uint64_t(kChunk) ? remaining : uint64_t(kChunk));
            n = long(std::fread(ib.data(), sizeof(float) * 2, size_t(n), in));
            remaining -= uint64_t(n);
            have = n; offset = 0;
            if (remaining == 0 || n == 0) eof = true;
        }
        SRC_DATA d{};
        d.data_in = ib.data() + offset * 2;
        d.data_out = ob.data();
        d.input_frames = have;
        d.output_frames = outCap;
        d.end_of_input = eof ? 1 : 0;
        d.src_ratio = ratio;
        if (src_process(src, &d) != 0) { ok = false; break; }
        offset += d.input_frames_used; have -= d.input_frames_used;
        std::fwrite(ob.data(), sizeof(float) * 2, size_t(d.output_frames_gen), out);
        outFrames += uint64_t(d.output_frames_gen);
        if (eof && have == 0 && d.output_frames_gen == 0) break;
    }
    WriteWavHeader(out, toRate, outFrames);
    src_delete(src);
    std::fclose(in);
    std::fclose(out);
    std::error_code ec;
    if (!ok) { std::filesystem::remove(tmp, ec); return false; }
    std::filesystem::remove(path, ec);
    std::filesystem::rename(tmp, path, ec);
    return !ec;
}
}  // namespace

std::FILE *OpenFile(const std::filesystem::path &path, const char *mode) {
#ifdef _WIN32
    wchar_t wmode[8] = {};
    for (int i = 0; mode[i] && i < 7; i++) wmode[i] = wchar_t(mode[i]);
    return _wfopen(path.c_str(), wmode);
#else
    return std::fopen(path.c_str(), mode);
#endif
}

bool ReadWavInfo(const std::filesystem::path &path, int *sampleRate, double *seconds) {
    std::FILE *f = OpenFile(path, "rb");
    if (!f) return false;
    uint8_t h[kWavHeaderBytes];
    size_t n = std::fread(h, 1, sizeof h, f);
    std::fseek(f, 0, SEEK_END);
    long size = std::ftell(f);
    std::fclose(f);
    if (n < 28 || std::memcmp(h, "RIFF", 4) != 0 || std::memcmp(h + 8, "WAVE", 4) != 0) return false;
    *sampleRate = int(GetU32(h + 24));
    *seconds = *sampleRate > 0 ? std::max(0L, size - kWavHeaderBytes) / double(*sampleRate * 8) : 0.0;
    return true;
}

Recorder::Recorder() {
    ring_ = static_cast<float *>(std::calloc(size_t(kRingFrames) * 2, sizeof(float)));
}

Recorder::~Recorder() {
    if (active_.load()) stop(0);
    std::free(ring_);
}

void Recorder::drain() {
    uint64_t r = readPos_.load(std::memory_order_relaxed);
    uint64_t w = writePos_.load(std::memory_order_acquire);
    while (r < w) {
        uint64_t start = r & kRingMask;
        uint64_t n = w - r;
        if (start + n > kRingFrames) n = kRingFrames - start;   // up to the wrap point
        std::fwrite(&ring_[start * 2], sizeof(float) * 2, size_t(n), file_);
        r += n;
        framesWritten_.fetch_add(n, std::memory_order_relaxed);
    }
    readPos_.store(r, std::memory_order_release);
}

void Recorder::writerLoop() {
    while (threadRunning_.load()) {
        drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    drain();
}

bool Recorder::start(const std::filesystem::path &path, double sampleRate) {
    if (active_.load() || sampleRate <= 0) return false;
    file_ = OpenFile(path, "wb");
    if (!file_) return false;
    path_ = path;
    sampleRate_ = sampleRate;
    WriteWavHeader(file_, sampleRate, 0);
    writePos_ = 0; readPos_ = 0; dropped_ = 0; framesWritten_ = 0; peak_ = 0.0f;
    threadRunning_ = true;
    thread_ = std::thread([this] { writerLoop(); });
    active_.store(true, std::memory_order_release);
    return true;
}

bool Recorder::stop(double targetSampleRate) {
    if (!active_.load()) return false;
    active_.store(false, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));   // let an in-flight cycle finish pushing
    threadRunning_ = false;
    if (thread_.joinable()) thread_.join();
    uint64_t frames = framesWritten_.load();
    WriteWavHeader(file_, sampleRate_, frames);
    std::fclose(file_);
    file_ = nullptr;
    std::error_code ec;
    if (frames == 0) { std::filesystem::remove(path_, ec); return false; }
    if (targetSampleRate > 0 && std::fabs(targetSampleRate - sampleRate_) > 0.5)
        return ConvertFile(path_, sampleRate_, targetSampleRate, frames);
    return true;
}

void Recorder::push(const float *x, uint32_t frames) {
    if (!active_.load(std::memory_order_acquire)) return;
    uint64_t w = writePos_.load(std::memory_order_relaxed);
    uint64_t r = readPos_.load(std::memory_order_acquire);
    if (kRingFrames - (w - r) < frames) {
        dropped_.fetch_add(frames, std::memory_order_relaxed);
        return;
    }
    float peak = peak_.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < frames; i++) {
        float *dst = &ring_[((w + i) & kRingMask) * 2];
        dst[0] = x[i * 2];
        dst[1] = x[i * 2 + 1];
        float a = std::fmax(std::fabs(dst[0]), std::fabs(dst[1]));
        if (a > peak) peak = a;
    }
    peak_.store(peak, std::memory_order_relaxed);
    writePos_.store(w + frames, std::memory_order_release);
}

RecorderStatus Recorder::status() const {
    RecorderStatus s;
    s.recording = active_.load();
    s.seconds = sampleRate_ > 0 ? double(writePos_.load()) / sampleRate_ : 0;
    s.peak = peak_.load();
    s.droppedFrames = dropped_.load();
    return s;
}

}  // namespace vs
