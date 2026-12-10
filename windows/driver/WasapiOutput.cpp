// Varispeed for Windows: WASAPI output. See WasapiOutput.h.
#include "WasapiOutput.h"

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mmreg.h>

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

std::wstring WasapiOutput::error() const { return error_ ? error_ : L""; }

void WasapiOutput::fail(const wchar_t *message) {
    error_ = message;
    failed_ = true;
}

bool WasapiOutput::start(const std::wstring &deviceId, int leftChannel, Bridge *bridge, const Ramp *ramp) {
    stop();
    deviceId_ = deviceId;
    leftChannel_ = leftChannel < 0 ? 0 : leftChannel;
    bridge_ = bridge;
    ramp_ = ramp;
    error_ = nullptr;
    failed_ = false;
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    readyEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE ready = readyEvent_;
    thread_ = std::thread([this, ready] { run(ready); });
    WaitForSingleObject(ready, 10000);
    if (!running_) {
        stop();
        if (!error_) error_ = L"The output device didn't start";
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
    if (!avrt) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    IMMDeviceEnumerator *enumerator = nullptr;
    IMMDevice *device = nullptr;
    IAudioClient *client = nullptr;
    IAudioClient3 *client3 = nullptr;
    IAudioRenderClient *render = nullptr;
    WAVEFORMATEX *mix = nullptr;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool readySignalled = false;
    auto signalReady = [&] { if (!readySignalled) { readySignalled = true; SetEvent(ready); } };

    do {
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                    reinterpret_cast<void **>(&enumerator)))) { fail(L"Windows audio isn't available"); break; }
        HRESULT hr = deviceId_.empty() ? enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)
                                       : enumerator->GetDevice(deviceId_.c_str(), &device);
        if (FAILED(hr) || !device) { fail(L"Output device not connected"); break; }
        name_ = DeviceFriendlyName(device);
        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client)))) {
            fail(L"Can't open the output device"); break;
        }
        if (FAILED(client->GetMixFormat(&mix)) || !mix) { fail(L"Can't read the output device's format"); break; }
        SampleFormat fmt = FormatOf(mix);
        if (fmt == SampleFormat::Unsupported) { fail(L"The output device uses an unsupported sample format"); break; }
        int channels = mix->nChannels;
        int left = leftChannel_;
        if (left + 1 >= channels) left = channels >= 2 ? channels - 2 : 0;
        rate_ = mix->nSamplesPerSec;

        // Low-latency shared mode (Windows 10+): ask for a ~5 ms period if the driver allows it.
        bool initialized = false;
        if (SUCCEEDED(client->QueryInterface(__uuidof(IAudioClient3), reinterpret_cast<void **>(&client3)))) {
            UINT32 def = 0, fund = 0, minP = 0, maxP = 0;
            if (SUCCEEDED(client3->GetSharedModeEnginePeriod(mix, &def, &fund, &minP, &maxP)) && fund > 0) {
                UINT32 want = UINT32(rate_ * 0.005);
                UINT32 period = minP;
                while (period < want && period + fund <= def) period += fund;
                initialized = SUCCEEDED(client3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, mix, nullptr));
            }
        }
        if (!initialized) {
            initialized = SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, mix, nullptr));
        }
        if (!initialized) { fail(L"The output device is busy or in exclusive use by another app"); break; }
        if (FAILED(client->SetEventHandle(event))) { fail(L"Can't drive the output device"); break; }
        UINT32 bufferFrames = 0;
        client->GetBufferSize(&bufferFrames);
        if (FAILED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void **>(&render)))) {
            fail(L"Can't drive the output device"); break;
        }
        REFERENCE_TIME streamLatency = 0;
        client->GetStreamLatency(&streamLatency);
        latency_ = double(streamLatency) * 1e-7;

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
            UINT32 padding = 0;
            hr = client->GetCurrentPadding(&padding);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) { fail(L"Output device went away"); break; }
            if (FAILED(hr)) continue;
            UINT32 frames = bufferFrames - padding;
            if (frames == 0) continue;
            hr = render->GetBuffer(frames, &data);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) { fail(L"Output device went away"); break; }
            if (FAILED(hr)) continue;
            double now = Now();
            bridge_->render(scratch.data(), frames, now, now + padding / rate_, rate_, *ramp_);
            std::memset(data, 0, size_t(frames) * mix->nBlockAlign);
            WriteFrames(data, scratch.data(), frames, channels, left, fmt);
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
