// Varispeed for Windows: records what you hear to a 32-bit float stereo WAV file.
// A port of bridge/VSRecorder.c. The audio thread only copies samples into a lock-free ring
// (push); a background thread writes the file. On stop, the file is converted to the requested
// sample rate (the DAW's) if it was recorded at another one (the output device's).
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <thread>

namespace vs {

struct RecorderStatus {
    bool recording = false;
    double seconds = 0;
    double peak = 0;
    uint64_t droppedFrames = 0;
};

class Recorder {
public:
    Recorder();
    ~Recorder();
    Recorder(const Recorder &) = delete;
    Recorder &operator=(const Recorder &) = delete;

    bool start(const std::filesystem::path &path, double sampleRate);
    // Stops, finalizes the file and converts it to targetSampleRate (0 = keep). Blocks until done.
    // Returns false if no file was written or the conversion failed.
    bool stop(double targetSampleRate);
    // Realtime-safe. Ignored unless recording.
    void push(const float *interleavedStereo, uint32_t frames);
    RecorderStatus status() const;
    bool active() const { return active_.load(std::memory_order_acquire); }

private:
    static constexpr uint32_t kRingFrames = 1u << 19;     // ~11 s at 48 kHz
    static constexpr uint32_t kRingMask = kRingFrames - 1;
    void drain();
    void writerLoop();

    float *ring_ = nullptr;
    std::atomic<uint64_t> writePos_{0}, readPos_{0}, dropped_{0}, framesWritten_{0};
    std::atomic<bool> active_{false}, threadRunning_{false};
    std::atomic<float> peak_{0.0f};
    std::FILE *file_ = nullptr;
    std::filesystem::path path_;
    double sampleRate_ = 0;
    std::thread thread_;
};

// Opens a file with a Unicode path on Windows too.
std::FILE *OpenFile(const std::filesystem::path &path, const char *mode);

// Reads the sample rate and duration of a WAV file written by Recorder. False if it isn't one.
bool ReadWavInfo(const std::filesystem::path &path, int *sampleRate, double *seconds);

}  // namespace vs
