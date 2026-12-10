// Varispeed for Windows: how the tray app and the ASIO driver (running inside the DAW) talk.
//
//   * Settings (output device, outputs, recordings folder) live in the registry under
//     HKCU\Software\Varispeed. The app writes them, then bumps VSShared::configSeq.
//   * Everything live goes through a small block of named shared memory: the app writes the
//     target speed and whether it wants to record; the driver publishes its status.
//   * The app signals kWakeEventName after every change so the driver reacts at once.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

namespace vs {

constexpr const wchar_t *kSharedName = L"Local\\Varispeed.Control.v1";
constexpr const wchar_t *kWakeEventName = L"Local\\Varispeed.Wake.v1";
constexpr const wchar_t *kRegistryKey = L"Software\\Varispeed";
constexpr uint32_t kSharedMagic = 0x56535044;   // 'VSPD'
constexpr uint32_t kSharedVersion = 1;

// The driver's status, published under a sequence lock (odd while being written).
struct VSStatus {
    int32_t clockRunning;            // the DAW has started the driver
    int32_t bufferFrames;            // the DAW's buffer size
    double sampleRate;               // the DAW's (project's) sample rate
    double currentSpeed;             // mid-glide included
    int32_t outputRunning;           // passthrough to the output device is playing
    int32_t recording, saving;
    double outputSampleRate;
    double latencyMs;                // DAW buffer to speaker, roughly
    uint64_t dropouts;               // underruns + resyncs since the output started
    double recordSeconds;
    uint32_t takeSeq;                // bumped when a take has been saved
    wchar_t outputName[128];
    wchar_t problem[256];            // empty, or why the output isn't playing
    wchar_t recordingProblem[256];
    wchar_t lastTake[520];           // full path of the latest saved take
    wchar_t hostName[64];            // the DAW's process name
};

struct VSShared {
    uint32_t magic, version, size, reserved;
    // app -> driver
    std::atomic<double> targetSpeed;
    std::atomic<int32_t> configSeq;      // registry settings changed
    std::atomic<int32_t> recordWant;     // 1: the app wants a recording running
    // driver -> app
    std::atomic<int32_t> driverPid;      // process hosting the driver that publishes status
    std::atomic<int64_t> heartbeatMs;    // GetTickCount64() of the last status publish
    std::atomic<uint32_t> statusSeq;
    VSStatus status;
};

// Maps the shared block, creating and initializing it if nobody has yet.
class SharedBlock {
public:
    SharedBlock() {
        mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(VSShared), kSharedName);
        if (!mapping_) return;
        bool created = GetLastError() != ERROR_ALREADY_EXISTS;
        shared_ = static_cast<VSShared *>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(VSShared)));
        if (shared_ && created) {
            shared_->targetSpeed.store(1.0);
            shared_->size = sizeof(VSShared);
            shared_->version = kSharedVersion;
            shared_->magic = kSharedMagic;
        }
        wake_ = CreateEventW(nullptr, FALSE, FALSE, kWakeEventName);
    }
    ~SharedBlock() {
        if (shared_) UnmapViewOfFile(shared_);
        if (mapping_) CloseHandle(mapping_);
        if (wake_) CloseHandle(wake_);
    }
    SharedBlock(const SharedBlock &) = delete;
    SharedBlock &operator=(const SharedBlock &) = delete;

    VSShared *get() const { return shared_; }
    HANDLE wakeEvent() const { return wake_; }
    void wake() const { if (wake_) SetEvent(wake_); }

    void publishStatus(const VSStatus &s) {
        shared_->statusSeq.fetch_add(1, std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(&shared_->status, &s, sizeof s);
        shared_->statusSeq.fetch_add(1, std::memory_order_release);
        shared_->heartbeatMs.store(int64_t(GetTickCount64()), std::memory_order_release);
    }
    bool readStatus(VSStatus *out) const {
        for (int attempt = 0; attempt < 100; attempt++) {
            uint32_t s1 = shared_->statusSeq.load(std::memory_order_acquire);
            if (s1 & 1) { YieldProcessor(); continue; }
            std::memcpy(out, &shared_->status, sizeof *out);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (shared_->statusSeq.load(std::memory_order_relaxed) == s1) return true;
        }
        return false;
    }
    // True if a driver published status in the last 2 seconds.
    bool driverAlive() const {
        return shared_ && int64_t(GetTickCount64()) - shared_->heartbeatMs.load() < 2000;
    }

private:
    HANDLE mapping_ = nullptr, wake_ = nullptr;
    VSShared *shared_ = nullptr;
};

// ---- Settings (HKCU\Software\Varispeed)

struct Settings {
    bool outputEnabled = true;
    std::wstring outputDeviceId;     // WASAPI endpoint ID; empty = Windows' default output
    int outputLeftChannel = 0;       // 0-based; right is +1
    std::wstring recordingsFolder;   // empty = default (Music\Varispeed Recordings)
};

inline std::wstring RegReadString(HKEY key, const wchar_t *name) {
    wchar_t buf[1024];
    DWORD size = sizeof buf, type = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE *>(buf), &size) != ERROR_SUCCESS || type != REG_SZ)
        return L"";
    buf[std::min<size_t>(size / sizeof(wchar_t), 1023)] = 0;
    return buf;
}

inline bool RegReadDword(HKEY key, const wchar_t *name, DWORD *value) {
    DWORD size = sizeof *value, type = 0;
    return RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE *>(value), &size) == ERROR_SUCCESS && type == REG_DWORD;
}

inline Settings LoadSettings() {
    Settings s;
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegistryKey, 0, KEY_READ, &key) != ERROR_SUCCESS) return s;
    DWORD v;
    if (RegReadDword(key, L"OutputEnabled", &v)) s.outputEnabled = v != 0;
    if (RegReadDword(key, L"OutputLeftChannel", &v)) s.outputLeftChannel = int(v);
    s.outputDeviceId = RegReadString(key, L"OutputDeviceId");
    s.recordingsFolder = RegReadString(key, L"RecordingsFolder");
    RegCloseKey(key);
    return s;
}

inline void SaveSettings(const Settings &s) {
    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegistryKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
    DWORD v = s.outputEnabled ? 1 : 0;
    RegSetValueExW(key, L"OutputEnabled", 0, REG_DWORD, reinterpret_cast<const BYTE *>(&v), sizeof v);
    v = DWORD(s.outputLeftChannel);
    RegSetValueExW(key, L"OutputLeftChannel", 0, REG_DWORD, reinterpret_cast<const BYTE *>(&v), sizeof v);
    auto putString = [&](const wchar_t *name, const std::wstring &value) {
        if (value.empty()) { RegDeleteValueW(key, name); return; }
        RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value.c_str()), DWORD((value.size() + 1) * sizeof(wchar_t)));
    };
    putString(L"OutputDeviceId", s.outputDeviceId);
    putString(L"RecordingsFolder", s.recordingsFolder);
    RegCloseKey(key);
}

// Music\Varispeed Recordings
inline std::wstring DefaultRecordingsFolder() {
    std::wstring result;
    PWSTR music = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Music, KF_FLAG_DEFAULT, nullptr, &music))) result = music;
    CoTaskMemFree(music);
    if (result.empty()) return L"";
    return result + L"\\Varispeed Recordings";
}

inline std::wstring RecordingsFolder(const Settings &s) {
    return s.recordingsFolder.empty() ? DefaultRecordingsFolder() : s.recordingsFolder;
}

// Copies a string into a fixed wchar_t array, always terminated.
template <size_t N>
inline void CopyTo(wchar_t (&dst)[N], const std::wstring &src) {
    size_t n = std::min(src.size(), N - 1);
    std::memcpy(dst, src.c_str(), n * sizeof(wchar_t));
    dst[n] = 0;
}

}  // namespace vs
