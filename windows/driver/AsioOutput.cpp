// Varispeed for Windows: ASIO output (your interface's own driver). See AsioOutput.h.
#include "AsioOutput.h"
#include "../common/VSShared.h"
#include "WasapiOutput.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vs {

std::unique_ptr<AudioOutput> MakeOutput(const std::wstring &deviceId) {
    if (IsAsioId(deviceId)) return std::make_unique<AsioOutput>();
    return std::make_unique<WasapiOutput>();
}

std::atomic<AsioOutput *> AsioOutput::active_{nullptr};

namespace {
constexpr double kNoCallbackSeconds = 1.0;     // started, but no buffer switch for this long: failed

inline double Clip(float v) { return v > 1.0f ? 1.0 : (v < -1.0f ? -1.0 : double(v)); }

bool Supported(ASIOSampleType t) {
    switch (t) {
        case ASIOSTInt16LSB: case ASIOSTInt24LSB: case ASIOSTInt32LSB: case ASIOSTFloat32LSB: case ASIOSTFloat64LSB:
        case ASIOSTInt32LSB16: case ASIOSTInt32LSB18: case ASIOSTInt32LSB20: case ASIOSTInt32LSB24:
            return true;
        default:
            return false;   // big-endian and DSD formats
    }
}

size_t SampleBytes(ASIOSampleType t) {
    switch (t) {
        case ASIOSTInt16LSB: return 2;
        case ASIOSTInt24LSB: return 3;
        case ASIOSTFloat64LSB: return 8;
        default: return 4;
    }
}

// One channel of interleaved stereo `src` (every other float) into an ASIO buffer.
void Convert(void *dst, const float *src, long frames, ASIOSampleType type) {
    auto ints = [&](double scale) {
        int32_t *d = static_cast<int32_t *>(dst);
        for (long i = 0; i < frames; i++) d[i] = int32_t(std::lrint(Clip(src[i * 2]) * scale));
    };
    switch (type) {
        case ASIOSTFloat32LSB: {
            float *d = static_cast<float *>(dst);
            for (long i = 0; i < frames; i++) d[i] = src[i * 2];
            break;
        }
        case ASIOSTFloat64LSB: {
            double *d = static_cast<double *>(dst);
            for (long i = 0; i < frames; i++) d[i] = src[i * 2];
            break;
        }
        case ASIOSTInt16LSB: {
            int16_t *d = static_cast<int16_t *>(dst);
            for (long i = 0; i < frames; i++) d[i] = int16_t(std::lrint(Clip(src[i * 2]) * 32767.0));
            break;
        }
        case ASIOSTInt24LSB: {
            uint8_t *d = static_cast<uint8_t *>(dst);
            for (long i = 0; i < frames; i++) {
                int32_t v = int32_t(std::lrint(Clip(src[i * 2]) * 8388607.0));
                d[i * 3] = uint8_t(v);
                d[i * 3 + 1] = uint8_t(v >> 8);
                d[i * 3 + 2] = uint8_t(v >> 16);
            }
            break;
        }
        case ASIOSTInt32LSB: ints(2147483647.0); break;
        case ASIOSTInt32LSB16: ints(32767.0); break;
        case ASIOSTInt32LSB18: ints(131071.0); break;
        case ASIOSTInt32LSB20: ints(524287.0); break;
        case ASIOSTInt32LSB24: ints(8388607.0); break;
        default: break;
    }
}

// A hidden window for the driver: init() takes the host's window handle, and some drivers post
// messages to it.
HWND CreateHostWindow() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&CreateHostWindow), &module);
    static const wchar_t *kClass = L"VarispeedAsioHost";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = module;
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);   // fails harmlessly if already registered
    return CreateWindowExW(WS_EX_TOOLWINDOW, kClass, L"Varispeed", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, module, nullptr);
}
}  // namespace

long AsioOutput::ChooseBufferSize(long minSize, long maxSize, long preferred, long granularity, long cap) {
    if (preferred <= 0) preferred = minSize > 0 ? minSize : 256;
    if (preferred <= cap || granularity == 0 || minSize >= preferred) return preferred;
    if (minSize >= cap) return minSize;
    long best = preferred;
    if (granularity == -1) {                         // powers of two between min and max
        for (long size = 1; size <= maxSize && size <= cap; size *= 2)
            if (size >= minSize) best = size;
    } else if (granularity > 0) {
        best = minSize + (cap - minSize) / granularity * granularity;
    }
    return best;
}

std::wstring AsioOutput::error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_;
}

void AsioOutput::fail(const std::wstring &message) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        error_ = message;
    }
    failed_ = true;
}

int32_t AsioOutput::kind() const { return kOutputAsio; }

std::vector<std::wstring> AsioOutput::channelNames() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return channelNames_;
}

bool AsioOutput::start(const OutputRequest &request, Bridge *bridge, const Ramp *ramp) {
    stop();
    request_ = request;
    bridge_ = bridge;
    ramp_ = ramp;
    failed_ = false;
    resetRequested_ = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        error_.clear();
    }
    name_ = L"The audio interface";
    for (const auto &d : ListAsioDrivers())
        if (_wcsicmp(d.id.c_str(), request.deviceId.c_str()) == 0) name_ = d.name;
    if (!AsioClsid(request.deviceId, &clsid_)) {
        fail(L"Output device not connected");
        return false;
    }
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    readyEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE ready = readyEvent_;
    thread_ = std::thread([this, ready] { run(ready); });
    WaitForSingleObject(ready, 15000);
    if (!running_) {
        stop();
        if (error().empty()) fail(name_ + L" didn't start");
        failed_ = true;
        return false;
    }
    return true;
}

void AsioOutput::stop() {
    if (stopEvent_) SetEvent(stopEvent_);
    if (thread_.joinable()) thread_.join();
    if (stopEvent_) { CloseHandle(stopEvent_); stopEvent_ = nullptr; }
    if (readyEvent_) { CloseHandle(readyEvent_); readyEvent_ = nullptr; }
    running_ = false;
}

void AsioOutput::run(HANDLE ready) {
    // ASIO drivers are apartment-threaded COM objects with no proxies: create and drive them
    // from one STA thread that pumps messages.
    HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HWND window = CreateHostWindow();
    bool ok = open(window);
    double startedAt = Now();
    if (ok) running_ = true;
    SetEvent(ready);

    while (ok) {
        DWORD w = MsgWaitForMultipleObjects(1, &stopEvent_, FALSE, 100, QS_ALLINPUT);
        if (w == WAIT_OBJECT_0) break;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (resetRequested_) {
            // The interface's settings changed (buffer size, sample rate...): reopen it.
            fail(name_ + L" is restarting");
            break;
        }
        if (latenciesChanged_.exchange(false)) readLatencies();
        if (Now() - std::max(lastCallback_.load(), startedAt) > kNoCallbackSeconds) {
            fail(name_ + L" stopped playing. Is it connected, and not in use by another program?");
            break;
        }
    }

    close();
    running_ = false;
    if (window) DestroyWindow(window);
    if (SUCCEEDED(com)) CoUninitialize();
}

bool AsioOutput::open(HWND window) {
    AsioOutput *expected = nullptr;
    if (!active_.compare_exchange_strong(expected, this)) {
        fail(L"Another Varispeed in this program is already playing through an ASIO driver");
        return false;
    }
    HRESULT hr = CoCreateInstance(clsid_, nullptr, CLSCTX_INPROC_SERVER, clsid_, reinterpret_cast<void **>(&driver_));
    if (FAILED(hr) || !driver_) {
        driver_ = nullptr;
        fail(L"Can't load the ASIO driver of " + name_ + L". Is it installed (64-bit)?");
        return false;
    }
    if (!driver_->init(window)) {
        char message[128] = {};
        driver_->getErrorMessage(message);
        message[127] = 0;
        fail(name_ + L" didn't start" + (message[0] ? L": " + FromUtf8(message) : std::wstring(L". Is it connected, and not in use by another program?")));
        return false;
    }

    long ins = 0, outs = 0;
    if (driver_->getChannels(&ins, &outs) != ASE_OK || outs < 1) {
        fail(name_ + L" has no outputs");
        return false;
    }
    std::vector<std::wstring> names;
    for (long c = 0; c < outs; c++) {
        ASIOChannelInfo info{};
        info.channel = c;
        info.isInput = ASIOFalse;
        std::wstring name;
        if (driver_->getChannelInfo(&info) == ASE_OK) name = FromUtf8(std::string(info.name, strnlen(info.name, sizeof info.name)));
        names.push_back(name.empty() ? L"Output " + std::to_wstring(c + 1) : name);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        channelNames_ = names;
    }

    // Its current sample rate (the Bridge converts from the DAW's); set one only if it has none.
    ASIOSampleRate rate = 0;
    if (driver_->getSampleRate(&rate) != ASE_OK || !(rate >= 8000)) {
        for (double r : {request_.preferredRate, 48000.0, 44100.0}) {
            if (driver_->canSampleRate(r) == ASE_OK && driver_->setSampleRate(r) == ASE_OK) { rate = r; break; }
        }
    }
    if (!(rate >= 8000 && rate <= 768000)) {
        fail(name_ + L" has no sample rate set");
        return false;
    }
    rate_ = rate;

    long minSize = 0, maxSize = 0, preferred = 0, granularity = 0;
    driver_->getBufferSize(&minSize, &maxSize, &preferred, &granularity);
    frames_ = ChooseBufferSize(minSize, maxSize, preferred, granularity, std::lround(128 * rate_ / 48000));

    int left = std::clamp(request_.leftChannel, 0, int(std::max<long>(0, outs - 2)));
    used_ = outs >= 2 ? 2 : 1;
    for (int c = 0; c < used_; c++) {
        buffers_[c].isInput = ASIOFalse;
        buffers_[c].channelNum = left + c;
        buffers_[c].buffers[0] = buffers_[c].buffers[1] = nullptr;
    }
    callbacks_ = {OnBufferSwitch, OnSampleRateChanged, OnMessage, OnBufferSwitchTimeInfo};
    scratch_.assign(size_t(std::max(frames_, preferred)) * 2, 0.0f);
    if (driver_->createBuffers(buffers_, used_, frames_, &callbacks_) != ASE_OK) {
        // Some drivers only really take their preferred size.
        if (frames_ == preferred || driver_->createBuffers(buffers_, used_, preferred, &callbacks_) != ASE_OK) {
            fail(name_ + L" didn't accept Varispeed's buffers. Try another buffer size in its control panel.");
            return false;
        }
        frames_ = preferred;
    }
    buffersCreated_ = true;
    for (int c = 0; c < used_; c++) {
        ASIOChannelInfo info{};
        info.channel = left + c;
        info.isInput = ASIOFalse;
        if (driver_->getChannelInfo(&info) != ASE_OK || !Supported(info.type) || !buffers_[c].buffers[0] || !buffers_[c].buffers[1]) {
            fail(name_ + L" uses a sample format Varispeed doesn't support");
            return false;
        }
        types_[c] = info.type;
        for (int h = 0; h < 2; h++) std::memset(buffers_[c].buffers[h], 0, size_t(frames_) * SampleBytes(types_[c]));
    }
    readLatencies();
    outputReady_ = driver_->outputReady() == ASE_OK;   // asking once is how hosts find out

    lastCallback_ = 0;
    live_.store(true, std::memory_order_release);
    if (driver_->start() != ASE_OK) {
        fail(name_ + L" didn't start playing. Is it in use by another program?");
        return false;
    }
    started_ = true;
    return true;
}

void AsioOutput::close() {
    live_.store(false, std::memory_order_release);
    if (driver_) {
        if (started_) driver_->stop();
        if (buffersCreated_) driver_->disposeBuffers();
        driver_->Release();
        driver_ = nullptr;
    }
    started_ = buffersCreated_ = false;
    AsioOutput *self = this;
    active_.compare_exchange_strong(self, nullptr);
}

void AsioOutput::readLatencies() {
    // The driver's output latency counts from the buffer switch: one buffer (the half we fill
    // plays after the half playing now, which the Bridge already accounts for), then its own.
    long in = 0, out = 0;
    if (driver_ && driver_->getLatencies(&in, &out) == ASE_OK && out > 0)
        latency_ = std::max(0L, out - frames_) / rate_;
}

void AsioOutput::process(long index) {
    if (index < 0 || index > 1) return;
    double now = Now();
    lastCallback_.store(now, std::memory_order_relaxed);
    bridge_->render(scratch_.data(), uint32_t(frames_), now, now + frames_ / rate_, rate_, *ramp_);
    for (int c = 0; c < used_; c++) Convert(buffers_[c].buffers[index], scratch_.data() + c, frames_, types_[c]);
    if (outputReady_) driver_->outputReady();
}

void AsioOutput::OnBufferSwitch(long index, ASIOBool) {
    AsioOutput *o = active_.load(std::memory_order_acquire);
    if (o && o->live_.load(std::memory_order_acquire)) o->process(index);
}

ASIOTime *AsioOutput::OnBufferSwitchTimeInfo(ASIOTime *params, long index, ASIOBool direct) {
    OnBufferSwitch(index, direct);
    return params;
}

void AsioOutput::OnSampleRateChanged(ASIOSampleRate) {
    if (AsioOutput *o = active_.load(std::memory_order_acquire)) o->resetRequested_ = true;
}

long AsioOutput::OnMessage(long selector, long value, void *, double *) {
    AsioOutput *o = active_.load(std::memory_order_acquire);
    switch (selector) {
        case kAsioSelectorSupported:
            return value == kAsioResetRequest || value == kAsioEngineVersion || value == kAsioResyncRequest
                   || value == kAsioLatenciesChanged || value == kAsioSupportsTimeInfo || value == kAsioBufferSizeChange;
        case kAsioEngineVersion: return 2;
        case kAsioResetRequest:
        case kAsioBufferSizeChange:
            if (o) o->resetRequested_ = true;
            return 1;
        case kAsioResyncRequest: return 1;      // the Bridge rides out the glitch on its own
        case kAsioLatenciesChanged:
            if (o) o->latenciesChanged_ = true;
            return 1;
        case kAsioSupportsTimeInfo: return 1;
        default: return 0;
    }
}

}  // namespace vs
