// Varispeed for Windows: COM plumbing for the ASIO driver DLL (class factory, registration).
//
// regsvr32 VarispeedASIO.dll registers it; hosts find it under HKLM\SOFTWARE\ASIO\Varispeed.
#include "VarispeedASIO.h"

#include <new>

using namespace vs;

namespace {
std::atomic<long> gLocks{0};

class ClassFactory : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory *>(this);
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }     // static instance
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown *outer, REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        auto *driver = new (std::nothrow) VarispeedDriver();
        if (!driver) return E_OUTOFMEMORY;
        HRESULT hr = driver->QueryInterface(riid, ppv);
        driver->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) gLocks++; else gLocks--;
        return S_OK;
    }
};
ClassFactory gFactory;

bool SetString(HKEY root, const std::wstring &path, const wchar_t *name, const std::wstring &value) {
    HKEY key;
    if (RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    LONG r = RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value.c_str()), DWORD((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

const std::wstring kClsidKey = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + kVarispeedCLSIDString;
const wchar_t *kAsioKey = L"SOFTWARE\\ASIO\\Varispeed";
}  // namespace

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        gModule = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}

extern "C" HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID clsid, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!IsEqualCLSID(clsid, kVarispeedCLSID)) return CLASS_E_CLASSNOTAVAILABLE;
    return gFactory.QueryInterface(riid, ppv);
}

extern "C" HRESULT STDAPICALLTYPE DllCanUnloadNow() {
    return gObjectCount == 0 && gLocks == 0 ? S_OK : S_FALSE;
}

extern "C" HRESULT STDAPICALLTYPE DllRegisterServer() {
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(gModule, path, MAX_PATH)) return E_FAIL;
    bool ok = SetString(HKEY_LOCAL_MACHINE, kClsidKey, nullptr, L"Varispeed ASIO Driver")
              && SetString(HKEY_LOCAL_MACHINE, kClsidKey + L"\\InprocServer32", nullptr, path)
              && SetString(HKEY_LOCAL_MACHINE, kClsidKey + L"\\InprocServer32", L"ThreadingModel", L"Apartment")
              && SetString(HKEY_LOCAL_MACHINE, kAsioKey, L"CLSID", kVarispeedCLSIDString)
              && SetString(HKEY_LOCAL_MACHINE, kAsioKey, L"Description", L"Varispeed");
    return ok ? S_OK : E_ACCESSDENIED;   // needs administrator rights
}

extern "C" HRESULT STDAPICALLTYPE DllUnregisterServer() {
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, kClsidKey.c_str());
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, kAsioKey);
    return S_OK;
}
