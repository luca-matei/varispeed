// Varispeed for Windows: WASAPI output. See WasapiOutput.h.
#include "WasapiOutput.h"
#include "../common/VSShared.h"

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mmreg.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace vs {

namespace {
template <class T>
void SafeRelease(T *&p) { if (p) { p->Release(); p = nullptr; } }

enum class SampleFormat { Float32, Int16, Int24, Int32, Unsupported };

SampleFormat FormatOf(const WAVEFORMATEX *f) {
    WORD tag = f->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22) {
        const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(f);
        // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT / _PCM differ only in Data1 (3 / 1).
        tag = WORD(ext->SubFormat.Data1);
    }
    if (tag == WAVE_FORMAT_IEEE_FLOAT && f->wBitsPerSample == 32) return SampleFormat::Float32;
    if (tag == WAVE_FORMAT_PCM) {
        switch (f->wBitsPerSample) {
            case 16: return SampleFormat::Int16;
            case 24: return SampleFormat::Int24;
            case 32: return SampleFormat::Int32;
        }
    }
    return SampleFormat::Unsupported;
}

// KSDATAFORMAT_SUBTYPE_PCM / _IEEE_FLOAT, defined here so no extra GUID library is needed.
const GUID kSubtypePcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

// A format the device takes in exclusive mode: the DAW's rate if it can, else its usual one;
// float, then the deepest integer format.
bool FindExclusiveFormat(IAudioClient *client, const WAVEFORMATEX *mix, double preferredRate, WAVEFORMATEXTENSIBLE *out) {
    const DWORD rates[] = {DWORD(preferredRate + 0.5), mix->nSamplesPerSec, 48000, 44100, 96000, 88200};
    struct Kind { const GUID *sub; WORD bits, valid; };
    const Kind kinds[] = {{&kSubtypeFloat, 32, 32}, {&kSubtypePcm, 32, 24}, {&kSubtypePcm, 32, 32}, {&kSubtypePcm, 24, 24}, {&kSubtypePcm, 16, 16}};
    DWORD mixMask = 0;
    if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22) mixMask = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(mix)->dwChannelMask;
    const WORD channelOptions[] = {mix->nChannels, 2};
    for (DWORD rate : rates) {
        if (rate < 8000) continue;
        for (WORD channels : channelOptions) {
            for (const Kind &k : kinds) {
                WAVEFORMATEXTENSIBLE f{};
                f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
                f.Format.nChannels = channels;
                f.Format.nSamplesPerSec = rate;
                f.Format.wBitsPerSample = k.bits;
                f.Format.nBlockAlign = WORD(channels * k.bits / 8);
                f.Format.nAvgBytesPerSec = rate * f.Format.nBlockAlign;
                f.Format.cbSize = 22;
                f.Samples.wValidBitsPerSample = k.valid;
                f.dwChannelMask = channels == mix->nChannels && mixMask ? mixMask : (channels == 2 ? 0x3 : 0);
                f.SubFormat = *k.sub;
                if (client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &f.Format, nullptr) == S_OK) {
                    *out = f;
                    return true;
                }
            }
        }
    }
    return false;
}

inline float Clip(float v) { return v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v); }

// Writes interleaved stereo `src` into channels left/left+1 of the device buffer (zeroed first).
void WriteFrames(BYTE *dst, const float *src, UINT32 frames, int channels, int left, SampleFormat fmt) {
    int right = left + 1 < channels ? left + 1 : -1;
    switch (fmt) {
        case SampleFormat::Float32: {
            float *d = reinterpret_cast<float *>(dst);
            for (UINT32 i = 0; i < frames; i++) {
                d[i * channels + left] = src[i * 2];
                if (right >= 0) d[i * channels + right] = src[i * 2 + 1];
            }
            break;
        }
        case SampleFormat::Int16: {
            int16_t *d = reinterpret_cast<int16_t *>(dst);
            for (UINT32 i = 0; i < frames; i++) {
                d[i * channels + left] = int16_t(std::lrintf(Clip(src[i * 2]) * 32767.0f));
                if (right >= 0) d[i * channels + right] = int16_t(std::lrintf(Clip(src[i * 2 + 1]) * 32767.0f));
            }
            break;
        }
        case SampleFormat::Int24: {
            for (UINT32 i = 0; i < frames; i++) {
                for (int c = 0; c < 2; c++) {
                    int ch = c == 0 ? left : right;
                    if (ch < 0) continue;
                    int32_t v = int32_t(std::lrint(double(Clip(src[i * 2 + c])) * 8388607.0));
                    BYTE *p = dst + (size_t(i) * channels + ch) * 3;
                    p[0] = BYTE(v); p[1] = BYTE(v >> 8); p[2] = BYTE(v >> 16);
                }
            }
            break;
        }
        case SampleFormat::Int32: {
            int32_t *d = reinterpret_cast<int32_t *>(dst);
            for (UINT32 i = 0; i < frames; i++) {
                d[i * channels + left] = int32_t(std::lrint(double(Clip(src[i * 2])) * 2147483647.0));
                if (right >= 0) d[i * channels + right] = int32_t(std::lrint(double(Clip(src[i * 2 + 1])) * 2147483647.0));
            }
            break;
        }
        default: break;
    }
}
}  // namespace

std::wstring WasapiOutput::error() const {
    std::lock_guard<std::mutex> lock(errorMutex_);
    return error_;
}

void WasapiOutput::fail(const std::wstring &message) {
    {
        std::lock_guard<std::mutex> lock(errorMutex_);
        error_ = message;
    }
    failed_ = true;
}

int32_t WasapiOutput::kind() const { return request_.exclusive ? kOutputExclusive : kOutputShared; }

std::vector<std::wstring> WasapiOutput::channelNames() const {
    std::vector<std::wstring> names;
    for (int i = 0; i < channels_; i++) names.push_back(L"Output " + std::to_wstring(i + 1));
    return names;
}

bool WasapiOutput::start(const OutputRequest &request, Bridge *bridge, const Ramp *ramp) {
    stop();
    request_ = request;
    if (request_.leftChannel < 0) request_.leftChannel = 0;
    bridge_ = bridge;
    ramp_ = ramp;
    {
        std::lock_guard<std::mutex> lock(errorMutex_);
        error_.clear();
    }
    failed_ = false;
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    readyEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE ready = readyEvent_;
    thread_ = std::thread([this, ready] { run(ready); });
    WaitForSingleObject(ready, 10000);
    if (!running_) {
        stop();
        if (error().empty()) fail(L"The output device didn't start");
        failed_ = true;
        return false;
    }
    return true;
}

void WasapiOutput::stop() {
    if (stopEvent_) SetEvent(stopEvent_);
    if (thread_.joinable()) thread_.join();
    if (stopEvent_) { CloseHandle(stopEvent_); stopEvent_ = nullptr; }
    if (readyEvent_) { CloseHandle(readyEvent_); readyEvent_ = nullptr; }
    running_ = false;
}

void WasapiOutput::run(HANDLE ready) {
    HRESULT comInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIndex = 0;
    HANDLE avrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (avrt) AvSetMmThreadPriority(avrt, AVRT_PRIORITY_CRITICAL);
    else SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    IMMDeviceEnumerator *enumerator = nullptr;
    IMMDevice *device = nullptr;
    IAudioClient *client = nullptr;
    IAudioClient3 *client3 = nullptr;
    IAudioRenderClient *render = nullptr;
    WAVEFORMATEX *mix = nullptr;
    WAVEFORMATEXTENSIBLE exclusiveFormat{};
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool readySignalled = false;
    auto signalReady = [&] { if (!readySignalled) { readySignalled = true; SetEvent(ready); } };
    const bool exclusive = request_.exclusive;

    do {
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                    reinterpret_cast<void **>(&enumerator)))) { fail(L"Windows audio isn't available"); break; }
        HRESULT hr = request_.deviceId.empty() ? enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)
                                               : enumerator->GetDevice(request_.deviceId.c_str(), &device);
        if (FAILED(hr) || !device) { fail(L"Output device not connected"); break; }
        name_ = DeviceFriendlyName(device);
        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client)))) {
            fail(L"Can't open the output device"); break;
        }
        if (FAILED(client->GetMixFormat(&mix)) || !mix) { fail(L"Can't read the output device's format"); break; }

        const WAVEFORMATEX *format = mix;
        if (exclusive) {
            if (!FindExclusiveFormat(client, mix, request_.preferredRate, &exclusiveFormat)) {
                fail(L"The output device has no format Varispeed can use in exclusive mode. Turn exclusive mode off."); break;
            }
            format = &exclusiveFormat.Format;
        }
        SampleFormat fmt = FormatOf(format);
        if (fmt == SampleFormat::Unsupported) { fail(L"The output device uses an unsupported sample format"); break; }
        channels_ = format->nChannels;
        int left = request_.leftChannel;
        if (left + 1 >= channels_) left = channels_ >= 2 ? channels_ - 2 : 0;
        rate_ = format->nSamplesPerSec;

        if (exclusive) {
            // The device's smallest period (not below 2 ms), both as period and buffer: each
            // event we fill one whole buffer while the other plays.
            REFERENCE_TIME defaultPeriod = 0, minPeriod = 0;
            client->GetDevicePeriod(&defaultPeriod, &minPeriod);
            REFERENCE_TIME period = std::max<REFERENCE_TIME>(minPeriod, 20000);
            if (defaultPeriod > 0) period = std::min(period, defaultPeriod);
            hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, format, nullptr);
            if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
                // Ask again with a period the device's buffer alignment allows.
                UINT32 aligned = 0;
                client->GetBufferSize(&aligned);
                period = REFERENCE_TIME(1e7 * aligned / rate_ + 0.5);
                SafeRelease(client);
                if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client)))) {
                    fail(L"Can't open the output device"); break;
                }
                hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, format, nullptr);
            }
            if (hr == AUDCLNT_E_DEVICE_IN_USE) { fail(L"The output device is in use by another app. Close it, or turn exclusive mode off."); break; }
            if (hr == AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED) {
                fail(L"Windows doesn't allow exclusive mode on this device (Sound settings › the device › Advanced). Turn exclusive mode off, or allow it there.");
                break;
            }
            if (FAILED(hr)) { fail(L"The output device didn't accept exclusive mode. Turn exclusive mode off."); break; }
        } else {
            // Low-latency shared mode (Windows 10+): ask for a ~3 ms period if the driver allows it.
            bool initialized = false;
            if (SUCCEEDED(client->QueryInterface(__uuidof(IAudioClient3), reinterpret_cast<void **>(&client3)))) {
                UINT32 def = 0, fund = 0, minP = 0, maxP = 0;
                if (SUCCEEDED(client3->GetSharedModeEnginePeriod(mix, &def, &fund, &minP, &maxP)) && fund > 0) {
                    UINT32 want = UINT32(rate_ * 0.003);
                    UINT32 period = minP;
                    while (period < want && period + fund <= def) period += fund;
                    initialized = SUCCEEDED(client3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, mix, nullptr));
                }
            }
            if (!initialized) {
                initialized = SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, mix, nullptr));
            }
            if (!initialized) { fail(L"The output device is busy or in exclusive use by another app"); break; }
        }
        if (FAILED(client->SetEventHandle(event))) { fail(L"Can't drive the output device"); break; }
        UINT32 bufferFrames = 0;
        client->GetBufferSize(&bufferFrames);
        if (FAILED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void **>(&render)))) {
            fail(L"Can't drive the output device"); break;
        }
        REFERENCE_TIME streamLatency = 0, defaultPeriod = 0, minPeriod = 0;
        client->GetStreamLatency(&streamLatency);
        client->GetDevicePeriod(&defaultPeriod, &minPeriod);
        latency_ = double(streamLatency) * 1e-7;
        period_ = exclusive ? bufferFrames : UINT32(double(defaultPeriod) * 1e-7 * rate_ + 0.5);
        if (!exclusive && client3) {
            UINT32 current = 0;
            WAVEFORMATEX *engineFormat = nullptr;
            if (SUCCEEDED(client3->GetCurrentSharedModeEnginePeriod(&engineFormat, &current)) && current) period_ = current;
            if (engineFormat) CoTaskMemFree(engineFormat);
        }

        BYTE *data = nullptr;
        if (SUCCEEDED(render->GetBuffer(bufferFrames, &data))) render->ReleaseBuffer(bufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
        std::vector<float> scratch(size_t(bufferFrames) * 2);
        if (FAILED(client->Start())) { fail(L"Can't start the output device"); break; }
        running_ = true;
        signalReady();

        HANDLE waits[2] = {stopEvent_, event};
        int timeouts = 0;
        while (true) {
            DWORD w = WaitForMultipleObjects(2, waits, FALSE, 500);
            if (w == WAIT_OBJECT_0) break;
            if (w == WAIT_TIMEOUT) {
                if (++timeouts >= 4) { fail(L"The output device stopped responding"); break; }
                continue;
            }
            timeouts = 0;
            // Shared: top up what Windows' mixer has used. Exclusive: fill the buffer that just
            // finished playing; it plays after the one playing now.
            UINT32 padding = 0;
            if (!exclusive) {
                hr = client->GetCurrentPadding(&padding);
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED) { fail(L"Output device went away"); break; }
                if (FAILED(hr)) continue;
            } else {
                padding = bufferFrames;
            }
            UINT32 frames = exclusive ? bufferFrames : bufferFrames - padding;
            if (frames == 0) continue;
            hr = render->GetBuffer(frames, &data);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) { fail(L"Output device went away"); break; }
            if (FAILED(hr)) continue;
            double now = Now();
            bridge_->render(scratch.data(), frames, now, now + padding / rate_, rate_, *ramp_);
            std::memset(data, 0, size_t(frames) * format->nBlockAlign);
            WriteFrames(data, scratch.data(), frames, channels_, left, fmt);
            render->ReleaseBuffer(frames, 0);
        }
        client->Stop();
    } while (false);

    running_ = false;
    signalReady();
    SafeRelease(render);
    SafeRelease(client3);
    SafeRelease(client);
    SafeRelease(device);
    SafeRelease(enumerator);
    if (mix) CoTaskMemFree(mix);
    CloseHandle(event);
    if (avrt) AvRevertMmThreadCharacteristics(avrt);
    if (SUCCEEDED(comInit)) CoUninitialize();
}

}  // namespace vs
