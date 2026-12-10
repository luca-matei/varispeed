// Varispeed for Windows: output device list and clock. See VSDevices.h.
#include "VSDevices.h"
#include "VSShared.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propidl.h>

namespace vs {

namespace {
// PKEY_Device_FriendlyName, defined here so no extra GUID library is needed.
const PROPERTYKEY kFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

template <class T>
void SafeRelease(T *&p) { if (p) { p->Release(); p = nullptr; } }
}  // namespace

std::wstring DeviceFriendlyName(IMMDevice *device) {
    std::wstring name;
    IPropertyStore *props = nullptr;
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(props->GetValue(kFriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) name = v.pwszVal;
        PropVariantClear(&v);
        props->Release();
    }
    return name;
}

std::vector<OutputDeviceInfo> ListOutputDevices(std::wstring *defaultId) {
    std::vector<OutputDeviceInfo> result;
    if (defaultId) defaultId->clear();
    IMMDeviceEnumerator *enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void **>(&enumerator))))
        return result;
    IMMDevice *def = nullptr;
    if (defaultId && SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &def))) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(def->GetId(&id))) { *defaultId = id; CoTaskMemFree(id); }
        def->Release();
    }
    IMMDeviceCollection *devices = nullptr;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices))) {
        UINT count = 0;
        devices->GetCount(&count);
        for (UINT i = 0; i < count; i++) {
            IMMDevice *device = nullptr;
            if (FAILED(devices->Item(i, &device))) continue;
            OutputDeviceInfo info;
            LPWSTR id = nullptr;
            if (SUCCEEDED(device->GetId(&id))) { info.id = id; CoTaskMemFree(id); }
            info.name = DeviceFriendlyName(device);
            IAudioClient *client = nullptr;
            if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client)))) {
                WAVEFORMATEX *mix = nullptr;
                if (SUCCEEDED(client->GetMixFormat(&mix)) && mix) { info.channels = mix->nChannels; CoTaskMemFree(mix); }
                client->Release();
            }
            device->Release();
            if (!info.id.empty()) result.push_back(info);
        }
        devices->Release();
    }
    SafeRelease(enumerator);
    return result;
}

std::vector<OutputDeviceInfo> ListAsioDrivers() {
    std::vector<OutputDeviceInfo> result;
    HKEY asio;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ, &asio) != ERROR_SUCCESS) return result;
    for (DWORD i = 0;; i++) {
        wchar_t keyName[256];
        DWORD len = 256;
        if (RegEnumKeyExW(asio, i, keyName, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        HKEY driver;
        if (RegOpenKeyExW(asio, keyName, 0, KEY_READ, &driver) != ERROR_SUCCESS) continue;
        std::wstring clsid = RegReadString(driver, L"CLSID");
        std::wstring description = RegReadString(driver, L"Description");
        RegCloseKey(driver);
        CLSID parsed;
        if (clsid.empty() || FAILED(CLSIDFromString(clsid.c_str(), &parsed))) continue;
        if (_wcsicmp(clsid.c_str(), L"{B80A791C-79F6-4932-8348-14F33BDDE786}") == 0) continue;   // Varispeed itself
        OutputDeviceInfo info;
        info.id = kAsioPrefix + clsid;
        info.name = description.empty() ? keyName : description;
        info.asio = true;
        std::vector<std::wstring> names = LoadChannelNames(info.id);
        info.channels = names.empty() ? 2 : int(names.size());
        result.push_back(info);
    }
    RegCloseKey(asio);
    return result;
}

bool AsioClsid(const std::wstring &id, CLSID *clsid) {
    return IsAsioId(id) && SUCCEEDED(CLSIDFromString(id.c_str() + 5, clsid));
}

double Now() {
    static const double ticksPerSecond = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return double(c.QuadPart) / ticksPerSecond;
}

std::string ToUtf8(const std::wstring &s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring FromUtf8(const std::string &s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring out(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n);
    return out;
}

}  // namespace vs
