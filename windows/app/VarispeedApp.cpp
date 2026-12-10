// Varispeed for Windows: the tray app.
//
// The Windows counterpart of the macOS menu bar app: a dial icon in the notification area opens
// a small panel with the speed controls, the recorder and the output settings. The audio itself
// runs inside the DAW, in the Varispeed ASIO driver; this app only talks to it (VSShared.h), so
// it can be closed and reopened at any time without interrupting the DAW.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include "../common/VSDevices.h"
#include "../common/VSShared.h"
#include "../core/VSCore.h"
#include "../core/VSRecorder.h"

#include <commctrl.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace vs;

namespace {

// ---- ids, messages

enum : int {
    IDC_TITLE = 100, IDC_STATE_DOT, IDC_STATE_TEXT, IDC_NOTICE,
    IDC_PERCENT, IDC_SEMITONES, IDC_TARGET, IDC_MIN_LABEL, IDC_SLIDER, IDC_MAX_LABEL,
    IDC_DOWN12, IDC_DOWN1, IDC_UP1, IDC_UP12, IDC_RESET, IDC_SEP1,
    IDC_RECORD, IDC_RECORD_TEXT, IDC_TAKE_HINT, IDC_TAKE, IDC_REC_PROBLEM,
    IDC_SAVE_LABEL, IDC_FOLDER, IDC_FOLDER_DEFAULT, IDC_FOLDER_CHANGE, IDC_SEP2,
    IDC_OUTPUT_ON, IDC_DEVICE, IDC_CHANNELS, IDC_EXCLUSIVE, IDC_OUTPUT_STATUS, IDC_SEP3, IDC_QUIT,
    IDC_EDIT,
    IDM_OPEN = 300, IDM_RESET, IDM_STARTUP, IDM_QUIT,
};

constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT WM_END_EDIT = WM_APP + 2;
constexpr UINT WM_SHOW_PANEL = WM_APP + 3;
constexpr UINT_PTR kTimer = 1;
constexpr const wchar_t *kMainClass = L"VarispeedTray";
constexpr const wchar_t *kPanelClass = L"VarispeedPanel";
constexpr const wchar_t *kTakeClass = L"VarispeedTake";
constexpr const wchar_t *kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr int kWidth = 340;                    // panel width, in 96-dpi pixels
const double kMinSemitones = 12 * std::log2(kMinSpeed);
const double kMaxSemitones = 12 * std::log2(kMaxSpeed);

COLORREF kSecondary = RGB(110, 110, 110), kWarning = RGB(200, 100, 0), kLink = RGB(0, 102, 204),
         kGreen = RGB(40, 170, 70), kRed = RGB(210, 40, 40);

// ---- state

struct Take {
    fs::path path;
    int sampleRate = 0;
    double seconds = 0;
};

struct App {
    HINSTANCE instance = nullptr;
    HWND main = nullptr, panel = nullptr, tooltip = nullptr, edit = nullptr;
    NOTIFYICONDATAW tray{};
    UINT taskbarCreated = 0;
    HICON icon = nullptr, iconLarge = nullptr;
    HFONT font = nullptr, fontBold = nullptr, fontBig = nullptr, fontSmall = nullptr;
    HBRUSH background = nullptr;
    int dpi = 96;
    bool modal = false;                        // a dialog is open: don't hide on deactivation
    double hiddenAt = 0;                       // when the panel last hid (tray clicks toggle)

    SharedBlock shared;
    Settings settings;
    std::vector<OutputDeviceInfo> devices;     // Windows output devices, then ASIO drivers
    std::wstring defaultDeviceId;
    bool haveAsio = false;
    int channelsShown = 0;                     // channel count the outputs list was built for
    double targetSpeed = 1.0;
    VSStatus status{};
    bool driverAlive = false;
    uint32_t lastTakeSeq = 0;
    Take take;                                 // the latest take in the folder (path empty: none)
    int editing = 0;                           // IDC_PERCENT / IDC_SEMITONES while typing a value
    DWORD lastSliderClick = 0;
    POINT lastSliderPoint{};
    std::wstring shownText[64];                // last text set on each control (avoid flicker)
};
App app;

int S(int v) { return MulDiv(v, app.dpi, 96); }
HWND Ctl(int id) { return GetDlgItem(app.panel, id); }

// ---- formatting

std::wstring Format(const wchar_t *fmt, ...) {
    wchar_t buf[512];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, args);
    va_end(args);
    return buf;
}

std::wstring Percent(double s) { return Format(L"%.1f%%", s * 100); }

std::wstring SemitoneText(double st) {
    if (std::fabs(st) < 0.005) return L"0 st";
    double a = std::fabs(st);
    std::wstring v = std::fabs(st - std::round(st)) < 0.005 ? Format(L"%.0f", a) : Format(L"%.2f", a);
    return (st < 0 ? L"−" : L"+") + v + L" st";
}

std::wstring Duration(double seconds) {
    int s = int(std::floor(seconds));
    return Format(L"%d:%02d", s / 60, s % 60);
}

void SetText(int id, const std::wstring &text) {
    std::wstring &shown = app.shownText[(id - IDC_TITLE) & 63];
    if (shown == text) return;
    shown = text;
    SetWindowTextW(Ctl(id), text.c_str());
}

// ---- speed

double Semitones() { return 12 * std::log2(app.targetSpeed); }

void SendSpeed() {
    if (VSShared *sh = app.shared.get()) sh->targetSpeed.store(app.targetSpeed);
    app.shared.wake();
}

void SetSpeed(double s) {
    app.targetSpeed = ClampSpeed(s);
    SendSpeed();
}

void SetSemitones(double st) {
    st = std::fmin(std::fmax(st, kMinSemitones), kMaxSemitones);
    SetSpeed(std::pow(2.0, st / 12));
}

// Bumps by some semitones; rounds away float fuzz so repeated bumps land on exact semitones.
void NudgeSemitones(double delta) { SetSemitones(std::round(Semitones() * 1000) / 1000 + delta); }

// Slider -1000...1000 with 100% in the middle: left half 50%...100%, right half 100%...200%.
int SliderPosition() {
    double st = Semitones();
    double p = st < 0 ? st / -kMinSemitones : st / kMaxSemitones;
    return int(std::lround(p * 1000));
}

void SetSliderPosition(int pos) {
    double p = pos / 1000.0;
    if (std::fabs(p) < 0.015) p = 0;            // snap to 100% near the middle
    SetSemitones(p < 0 ? p * -kMinSemitones : p * kMaxSemitones);
}

// ---- settings & takes

void SaveAndNotify() {
    SaveSettings(app.settings);
    if (VSShared *sh = app.shared.get()) sh->configSeq.fetch_add(1);
    app.shared.wake();
}

fs::path Folder() { return RecordingsFolder(app.settings); }

void LoadTake() {
    app.take = Take();
    std::error_code ec;
    fs::file_time_type newest{};
    for (const auto &entry : fs::directory_iterator(Folder(), ec)) {
        if (!entry.is_regular_file(ec)) continue;
        std::wstring ext = entry.path().extension().wstring();
        for (auto &c : ext) c = wchar_t(towlower(c));
        if (ext != L".wav") continue;
        auto t = entry.last_write_time(ec);
        if (app.take.path.empty() || t > newest) {
            newest = t;
            app.take.path = entry.path();
        }
    }
    if (!app.take.path.empty() && !ReadWavInfo(app.take.path, &app.take.sampleRate, &app.take.seconds)) app.take.sampleRate = 0;
}

void RevealRecordings() {
    std::error_code ec;
    fs::create_directories(Folder(), ec);
    if (!app.take.path.empty()) {
        std::wstring args = L"/select,\"" + app.take.path.wstring() + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(nullptr, L"open", Folder().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void ChooseFolder() {
    IFileOpenDialog *dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return;
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dialog->SetTitle(L"Choose where Varispeed saves recordings");
    dialog->SetOkButtonLabel(L"Use This Folder");
    IShellItem *current = nullptr;
    std::error_code ec;
    fs::create_directories(Folder(), ec);
    if (SUCCEEDED(SHCreateItemFromParsingName(Folder().c_str(), nullptr, IID_PPV_ARGS(&current)))) {
        dialog->SetFolder(current);
        current->Release();
    }
    app.modal = true;
    if (SUCCEEDED(dialog->Show(app.panel))) {
        IShellItem *item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                app.settings.recordingsFolder = fs::path(path) == fs::path(DefaultRecordingsFolder()) ? L"" : path;
                CoTaskMemFree(path);
                SaveAndNotify();
                LoadTake();
            }
            item->Release();
        }
    }
    app.modal = false;
    dialog->Release();
}

// ---- drag and drop of the latest take

class DropSource : public IDropSource {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDropSource)) { *ppv = this; return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD keys) override {
        if (escape) return DRAGDROP_S_CANCEL;
        if (!(keys & MK_LBUTTON)) return DRAGDROP_S_DROP;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
};

void DragTake() {
    if (app.take.path.empty()) return;
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(app.take.path.c_str());
    if (!pidl) return;
    IShellFolder *parent = nullptr;
    PCUITEMID_CHILD child = nullptr;
    if (SUCCEEDED(SHBindToParent(pidl, IID_IShellFolder, reinterpret_cast<void **>(&parent), &child))) {
        IDataObject *data = nullptr;
        if (SUCCEEDED(parent->GetUIObjectOf(app.panel, 1, &child, IID_IDataObject, nullptr, reinterpret_cast<void **>(&data)))) {
            DropSource source;
            DWORD effect = 0;
            app.modal = true;
            DoDragDrop(data, &source, DROPEFFECT_COPY | DROPEFFECT_LINK, &effect);
            app.modal = false;
            data->Release();
        }
        parent->Release();
    }
    ILFree(pidl);
}

// ---- startup with Windows

bool StartsWithWindows() {
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &key) != ERROR_SUCCESS) return false;
    bool on = RegQueryValueExW(key, L"Varispeed", nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    RegCloseKey(key);
    return on;
}

void SetStartsWithWindows(bool on) {
    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(path) + L"\" --background";
        RegSetValueExW(key, L"Varispeed", 0, REG_SZ, reinterpret_cast<const BYTE *>(cmd.c_str()), DWORD((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, L"Varispeed");
    }
    RegCloseKey(key);
}

// ---- icon: a dial, drawn at any size (no image files needed)

HICON MakeDialIcon(int size) {
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof bi;
    bi.bV5Width = size;
    bi.bV5Height = -size;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00ff0000; bi.bV5GreenMask = 0x0000ff00; bi.bV5BlueMask = 0x000000ff; bi.bV5AlphaMask = 0xff000000;
    void *bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO *>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (!color) return nullptr;
    auto *px = static_cast<uint32_t *>(bits);
    // Coverage by 4x4 supersampling: a ring, a needle at about 2 o'clock, and a hub.
    const double c = size / 2.0, rOuter = size * 0.46, rInner = size * 0.46 - std::fmax(1.2, size * 0.1);
    const double angle = -3.14159265 / 5;      // needle direction (from 12 o'clock, clockwise)
    const double nx = std::sin(-angle), ny = -std::cos(-angle), needleLen = size * 0.36, needleW = std::fmax(0.8, size * 0.06);
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            int hits = 0;
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    double dx = x + (sx + 0.5) / 4 - c, dy = y + (sy + 0.5) / 4 - c;
                    double r = std::sqrt(dx * dx + dy * dy);
                    bool ring = r <= rOuter && r >= rInner;
                    double along = dx * nx + dy * ny, across = std::fabs(dx * ny - dy * nx);
                    bool needle = along >= 0 && along <= needleLen && across <= needleW;
                    bool hub = r <= size * 0.1;
                    if (ring || needle || hub) hits++;
                }
            }
            uint32_t a = uint32_t(hits * 255 / 16);
            // White glyph (the notification area is dark by default), premultiplied.
            px[y * size + x] = (a << 24) | (a << 16) | (a << 8) | a;
        }
    }
    HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = color;
    ii.hbmMask = mask;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(color);
    DeleteObject(mask);
    return icon;
}

// ---- tray

void UpdateTrayTip() {
    double s = app.driverAlive ? app.status.currentSpeed : app.targetSpeed;
    std::wstring tip = L"Varispeed – " + Percent(s);
    if (wcscmp(app.tray.szTip, tip.c_str()) == 0) return;
    wcsncpy_s(app.tray.szTip, tip.c_str(), _TRUNCATE);
    app.tray.uFlags = NIF_TIP | NIF_SHOWTIP;
    Shell_NotifyIconW(NIM_MODIFY, &app.tray);
}

void AddTrayIcon() {
    app.tray.cbSize = sizeof app.tray;
    app.tray.hWnd = app.main;
    app.tray.uID = 1;
    app.tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    app.tray.uCallbackMessage = WM_TRAY;
    app.tray.hIcon = app.icon;
    wcsncpy_s(app.tray.szTip, L"Varispeed", _TRUNCATE);
    Shell_NotifyIconW(NIM_ADD, &app.tray);
    app.tray.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &app.tray);
}

// ---- panel: controls and layout

HWND Make(const wchar_t *cls, const wchar_t *text, DWORD style, int id, HFONT font = nullptr) {
    HWND h = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, app.panel,
                             reinterpret_cast<HMENU>(INT_PTR(id)), app.instance, nullptr);
    SendMessageW(h, WM_SETFONT, WPARAM(font ? font : app.font), TRUE);
    return h;
}

void AddTip(int id, const wchar_t *text) {
    TOOLINFOW ti{};
    ti.cbSize = sizeof ti;
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = app.panel;
    ti.uId = UINT_PTR(Ctl(id));
    ti.lpszText = const_cast<wchar_t *>(text);
    SendMessageW(app.tooltip, TTM_ADDTOOLW, 0, LPARAM(&ti));
}

void UpdateTip(int id, const std::wstring &text) {
    TOOLINFOW ti{};
    ti.cbSize = sizeof ti;
    ti.hwnd = app.panel;
    ti.uId = UINT_PTR(Ctl(id));
    ti.lpszText = const_cast<wchar_t *>(text.c_str());
    SendMessageW(app.tooltip, TTM_UPDATETIPTEXTW, 0, LPARAM(&ti));
}

void MakeFonts() {
    for (HFONT f : {app.font, app.fontBold, app.fontBig, app.fontSmall}) if (f) DeleteObject(f);
    auto make = [](int pt, int weight) {
        return CreateFontW(-MulDiv(pt, app.dpi, 72), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    };
    app.font = make(9, FW_NORMAL);
    app.fontBold = make(10, FW_SEMIBOLD);
    app.fontBig = make(22, FW_SEMIBOLD);
    app.fontSmall = make(8, FW_NORMAL);
}

LRESULT CALLBACK SliderProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    // Double-click resets to 100% (trackbars don't report double-clicks themselves).
    if (msg == WM_LBUTTONDBLCLK) { SetSpeed(1.0); return 0; }
    if (msg == WM_LBUTTONDOWN) {
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        DWORD t = GetMessageTime();
        if (t - app.lastSliderClick <= GetDoubleClickTime() && std::abs(p.x - app.lastSliderPoint.x) <= GetSystemMetrics(SM_CXDOUBLECLK)
            && std::abs(p.y - app.lastSliderPoint.y) <= GetSystemMetrics(SM_CYDOUBLECLK)) {
            app.lastSliderClick = 0;
            SetSpeed(1.0);
            return 0;
        }
        app.lastSliderClick = t;
        app.lastSliderPoint = p;
    }
    return DefSubclassProc(h, msg, wp, lp);
}

LRESULT CALLBACK EditProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_GETDLGCODE) return DLGC_WANTALLKEYS;
    if (msg == WM_KEYDOWN && (wp == VK_RETURN || wp == VK_ESCAPE)) {
        PostMessageW(app.panel, WM_END_EDIT, wp == VK_RETURN, 0);
        return 0;
    }
    if (msg == WM_CHAR && (wp == L'\r' || wp == 27)) return 0;
    if (msg == WM_KILLFOCUS) PostMessageW(app.panel, WM_END_EDIT, 0, 0);
    return DefSubclassProc(h, msg, wp, lp);
}

void BeginEdit(int id) {
    if (app.edit) return;
    app.editing = id;
    RECT r;
    GetWindowRect(Ctl(id), &r);
    MapWindowPoints(nullptr, app.panel, reinterpret_cast<POINT *>(&r), 2);
    std::wstring value = id == IDC_PERCENT ? Format(L"%.1f", app.targetSpeed * 100) : Format(L"%.2f", Semitones());
    app.edit = CreateWindowExW(0, L"EDIT", value.c_str(), WS_CHILD | WS_VISIBLE | WS_BORDER | ES_RIGHT | ES_AUTOHSCROLL,
                               r.left, r.top, std::max<int>(r.right - r.left, S(id == IDC_PERCENT ? 110 : 70)), r.bottom - r.top,
                               app.panel, reinterpret_cast<HMENU>(INT_PTR(IDC_EDIT)), app.instance, nullptr);
    SendMessageW(app.edit, WM_SETFONT, WPARAM(id == IDC_PERCENT ? app.fontBig : app.font), TRUE);
    SetWindowSubclass(app.edit, EditProc, 1, 0);
    SetFocus(app.edit);
    SendMessageW(app.edit, EM_SETSEL, 0, -1);
}

// Accepts a leading + or - (including the typographic minus), the unit, and a comma decimal point.
bool ParseNumber(std::wstring text, double *out) {
    std::wstring cleaned;
    for (wchar_t c : text) {
        if (c == L'−') c = L'-';
        if (c == L',') c = L'.';
        if ((c >= L'0' && c <= L'9') || c == L'.' || c == L'-') cleaned += c;
    }
    if (cleaned.empty()) return false;
    wchar_t *end = nullptr;
    *out = wcstod(cleaned.c_str(), &end);
    return end && *end == 0;
}

void EndEdit(bool commit) {
    if (!app.edit) return;
    HWND e = app.edit;
    app.edit = nullptr;
    if (commit) {
        wchar_t buf[64] = {};
        GetWindowTextW(e, buf, 64);
        double v;
        if (ParseNumber(buf, &v)) {
            if (app.editing == IDC_PERCENT) SetSpeed(v / 100);
            else SetSemitones(v);
        }
    }
    DestroyWindow(e);
    app.editing = 0;
}

LRESULT CALLBACK TakeProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT r;
            GetClientRect(h, &r);
            HBRUSH fill = CreateSolidBrush(RGB(236, 236, 236));
            HPEN pen = CreatePen(PS_SOLID, 1, RGB(214, 214, 214));
            HGDIOBJ oldBrush = SelectObject(dc, fill), oldPen = SelectObject(dc, pen);
            RoundRect(dc, r.left, r.top, r.right, r.bottom, S(8), S(8));
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
            DeleteObject(fill);
            DeleteObject(pen);
            SetBkMode(dc, TRANSPARENT);
            HGDIOBJ oldFont = SelectObject(dc, app.font);
            RECT t = r;
            t.left += S(10);
            t.right -= S(10);
            std::wstring name = app.take.path.stem().wstring();
            if (name.rfind(L"Varispeed ", 0) == 0) name = name.substr(10);
            SetTextColor(dc, kSecondary);
            DrawTextW(dc, L"♪", -1, &t, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
            t.left += S(18);
            SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
            DrawTextW(dc, name.c_str(), -1, &t, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
            SetTextColor(dc, kSecondary);
            std::wstring right = Duration(app.take.seconds) + L"   ≡";
            DrawTextW(dc, right.c_str(), -1, &t, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
            SelectObject(dc, oldFont);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        case WM_LBUTTONDOWN: {
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ClientToScreen(h, &p);
            if (DragDetect(h, p)) DragTake();
            return 0;
        }
        case WM_LBUTTONDBLCLK:
            RevealRecordings();
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void CreateControls() {
    Make(L"STATIC", L"Varispeed", SS_LEFT, IDC_TITLE, app.fontBold);
    Make(L"STATIC", L"●", SS_RIGHT, IDC_STATE_DOT, app.fontSmall);
    Make(L"STATIC", L"", SS_RIGHT | SS_ENDELLIPSIS, IDC_STATE_TEXT, app.fontSmall);
    Make(L"STATIC", L"", SS_LEFT, IDC_NOTICE);
    Make(L"STATIC", L"100.0%", SS_LEFT | SS_NOTIFY, IDC_PERCENT, app.fontBig);
    Make(L"STATIC", L"0 st", SS_LEFT | SS_NOTIFY, IDC_SEMITONES);
    Make(L"STATIC", L"", SS_RIGHT, IDC_TARGET, app.fontSmall);
    Make(L"STATIC", L"50%", SS_RIGHT, IDC_MIN_LABEL, app.fontSmall);
    HWND slider = Make(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_BOTTOM, IDC_SLIDER);
    SendMessageW(slider, TBM_SETRANGEMIN, FALSE, -1000);
    SendMessageW(slider, TBM_SETRANGEMAX, FALSE, 1000);
    SendMessageW(slider, TBM_SETPAGESIZE, 0, 83);         // ~1 semitone
    SendMessageW(slider, TBM_SETLINESIZE, 0, 7);
    SendMessageW(slider, TBM_CLEARTICS, FALSE, 0);
    SendMessageW(slider, TBM_SETTIC, 0, 0);                // the 100% mark
    SetWindowSubclass(slider, SliderProc, 1, 0);
    Make(L"STATIC", L"200%", SS_LEFT, IDC_MAX_LABEL, app.fontSmall);
    Make(L"BUTTON", L"−12 st", WS_TABSTOP | BS_PUSHBUTTON, IDC_DOWN12);
    Make(L"BUTTON", L"−1 st", WS_TABSTOP | BS_PUSHBUTTON, IDC_DOWN1);
    Make(L"BUTTON", L"+1 st", WS_TABSTOP | BS_PUSHBUTTON, IDC_UP1);
    Make(L"BUTTON", L"+12 st", WS_TABSTOP | BS_PUSHBUTTON, IDC_UP12);
    Make(L"BUTTON", L"100%", WS_TABSTOP | BS_PUSHBUTTON, IDC_RESET);
    Make(L"STATIC", L"", SS_ETCHEDHORZ, IDC_SEP1);
    Make(L"BUTTON", L"●  Record", WS_TABSTOP | BS_PUSHBUTTON, IDC_RECORD);
    Make(L"STATIC", L"Records what you hear", SS_LEFT, IDC_RECORD_TEXT);
    Make(L"STATIC", L"Drag and drop into your DAW", SS_LEFT, IDC_TAKE_HINT, app.fontSmall);
    CreateWindowExW(0, kTakeClass, L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, app.panel,
                    reinterpret_cast<HMENU>(INT_PTR(IDC_TAKE)), app.instance, nullptr);
    Make(L"STATIC", L"", SS_LEFT, IDC_REC_PROBLEM, app.fontSmall);
    Make(L"STATIC", L"Save to", SS_LEFT, IDC_SAVE_LABEL, app.fontSmall);
    Make(L"STATIC", L"", SS_LEFT | SS_NOTIFY | SS_PATHELLIPSIS, IDC_FOLDER, app.fontSmall);
    Make(L"STATIC", L"Default", SS_RIGHT | SS_NOTIFY, IDC_FOLDER_DEFAULT, app.fontSmall);
    Make(L"BUTTON", L"Change…", WS_TABSTOP | BS_PUSHBUTTON, IDC_FOLDER_CHANGE, app.fontSmall);
    Make(L"STATIC", L"", SS_ETCHEDHORZ, IDC_SEP2);
    Make(L"BUTTON", L"Output to device", WS_TABSTOP | BS_AUTOCHECKBOX, IDC_OUTPUT_ON);
    Make(L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, IDC_DEVICE);
    Make(L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, IDC_CHANNELS);
    Make(L"BUTTON", L"Exclusive mode (lower latency; other apps can't use this device)", WS_TABSTOP | BS_AUTOCHECKBOX | BS_MULTILINE, IDC_EXCLUSIVE, app.fontSmall);
    Make(L"STATIC", L"", SS_LEFT, IDC_OUTPUT_STATUS, app.fontSmall);
    Make(L"STATIC", L"", SS_ETCHEDHORZ, IDC_SEP3);
    Make(L"BUTTON", L"Quit Varispeed", WS_TABSTOP | BS_PUSHBUTTON, IDC_QUIT);

    app.tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                  0, 0, 0, 0, app.panel, nullptr, app.instance, nullptr);
    SendMessageW(app.tooltip, TTM_SETMAXTIPWIDTH, 0, S(300));
    AddTip(IDC_SLIDER, L"Double-click to reset to 100%");
    AddTip(IDC_PERCENT, L"Double-click to type a value");
    AddTip(IDC_SEMITONES, L"Double-click to type a value");
    AddTip(IDC_DOWN12, L"Down 12 semitones");
    AddTip(IDC_DOWN1, L"Down 1 semitone");
    AddTip(IDC_UP1, L"Up 1 semitone");
    AddTip(IDC_UP12, L"Up 12 semitones");
    AddTip(IDC_RESET, L"Back to normal speed (Ctrl+0)");
    AddTip(IDC_TAKE, L"Drag into your DAW");
    AddTip(IDC_FOLDER, L"Show in File Explorer");
    AddTip(IDC_FOLDER_DEFAULT, L"Go back to Music\\Varispeed Recordings");
    AddTip(IDC_EXCLUSIVE, L"Plays straight to the device, skipping Windows' mixer: other apps go silent on it meanwhile");
    AddTip(IDC_DEVICE, L"Your interface's ASIO driver gives the lowest latency");
}

bool Visible(int id) { return IsWindowVisible(Ctl(id)) != FALSE; }
void Show(int id, bool on) { ShowWindow(Ctl(id), on ? SW_SHOWNA : SW_HIDE); }

int TextHeight(HFONT font, const std::wstring &text, int width) {
    HDC dc = GetDC(app.panel);
    HGDIOBJ old = SelectObject(dc, font);
    RECT r{0, 0, width, 0};
    DrawTextW(dc, text.empty() ? L"X" : text.c_str(), -1, &r, DT_CALCRECT | DT_WORDBREAK);
    SelectObject(dc, old);
    ReleaseDC(app.panel, dc);
    return r.bottom;
}

int TextWidth(HFONT font, const std::wstring &text) {
    HDC dc = GetDC(app.panel);
    HGDIOBJ old = SelectObject(dc, font);
    SIZE sz{};
    GetTextExtentPoint32W(dc, text.c_str(), int(text.size()), &sz);
    SelectObject(dc, old);
    ReleaseDC(app.panel, dc);
    return sz.cx;
}

std::wstring ControlText(int id) {
    wchar_t buf[600] = {};
    GetWindowTextW(Ctl(id), buf, 600);
    return buf;
}

void Layout() {
    const int pad = S(16), w = S(kWidth), inner = w - 2 * pad;
    auto place = [](int id, int x, int y, int cx, int cy) { SetWindowPos(Ctl(id), nullptr, x, y, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE); };
    int y = pad;
    int stateW = TextWidth(app.fontSmall, ControlText(IDC_STATE_TEXT)) + S(4);
    place(IDC_TITLE, pad, y, S(120), S(22));
    place(IDC_STATE_TEXT, w - pad - stateW, y + S(4), stateW, S(18));
    place(IDC_STATE_DOT, w - pad - stateW - S(14), y + S(4), S(12), S(18));
    y += S(30);
    if (Visible(IDC_NOTICE)) {
        int h = TextHeight(app.font, ControlText(IDC_NOTICE), inner);
        place(IDC_NOTICE, pad, y, inner, h);
        y += h + S(10);
    }
    int percentW = TextWidth(app.fontBig, L"200.0%") + S(6);
    place(IDC_PERCENT, pad, y, percentW, S(40));
    place(IDC_SEMITONES, pad + percentW + S(6), y + S(15), S(80), S(20));
    place(IDC_TARGET, w - pad - S(90), y + S(17), S(90), S(18));
    y += S(46);
    place(IDC_MIN_LABEL, pad, y + S(6), S(30), S(16));
    place(IDC_SLIDER, pad + S(32), y, inner - S(66), S(30));
    place(IDC_MAX_LABEL, w - pad - S(32), y + S(6), S(32), S(16));
    y += S(36);
    int bw = S(52), bh = S(26);
    place(IDC_DOWN12, pad, y, bw, bh);
    place(IDC_DOWN1, pad + (bw + S(6)), y, bw, bh);
    place(IDC_UP1, pad + 2 * (bw + S(6)), y, bw, bh);
    place(IDC_UP12, pad + 3 * (bw + S(6)), y, bw, bh);
    place(IDC_RESET, w - pad - S(56), y, S(56), bh);
    y += bh + S(14);
    place(IDC_SEP1, pad, y, inner, 2);
    y += S(14);
    place(IDC_RECORD, pad, y, S(92), S(28));
    place(IDC_RECORD_TEXT, pad + S(102), y + S(5), inner - S(102), S(20));
    y += S(38);
    if (Visible(IDC_TAKE)) {
        place(IDC_TAKE_HINT, pad, y, inner, S(16));
        y += S(18);
        place(IDC_TAKE, pad, y, inner, S(30));
        y += S(38);
    }
    if (Visible(IDC_REC_PROBLEM)) {
        int h = TextHeight(app.fontSmall, ControlText(IDC_REC_PROBLEM), inner);
        place(IDC_REC_PROBLEM, pad, y, inner, h);
        y += h + S(8);
    }
    int changeW = S(70), defaultW = Visible(IDC_FOLDER_DEFAULT) ? S(48) : 0;
    place(IDC_SAVE_LABEL, pad, y + S(5), S(44), S(16));
    place(IDC_FOLDER, pad + S(46), y + S(5), inner - S(46) - changeW - defaultW - S(8), S(16));
    place(IDC_FOLDER_DEFAULT, w - pad - changeW - defaultW - S(4), y + S(5), defaultW, S(16));
    place(IDC_FOLDER_CHANGE, w - pad - changeW, y, changeW, S(26));
    y += S(26) + S(14);
    place(IDC_SEP2, pad, y, inner, 2);
    y += S(12);
    place(IDC_OUTPUT_ON, pad, y, inner, S(22));
    y += S(28);
    place(IDC_DEVICE, pad, y, inner, S(300));
    y += S(30);
    place(IDC_CHANNELS, pad, y, inner, S(300));
    y += S(32);
    if (Visible(IDC_EXCLUSIVE)) {
        place(IDC_EXCLUSIVE, pad, y, inner, S(34));
        y += S(38);
    }
    if (Visible(IDC_OUTPUT_STATUS)) {
        int h = TextHeight(app.fontSmall, ControlText(IDC_OUTPUT_STATUS), inner);
        place(IDC_OUTPUT_STATUS, pad, y, inner, h);
        y += h + S(10);
    }
    place(IDC_SEP3, pad, y, inner, 2);
    y += S(12);
    place(IDC_QUIT, w - pad - S(110), y, S(110), S(28));
    y += S(28) + pad;

    RECT r{0, 0, w, y};
    AdjustWindowRectExForDpi(&r, DWORD(GetWindowLongPtrW(app.panel, GWL_STYLE)), FALSE, DWORD(GetWindowLongPtrW(app.panel, GWL_EXSTYLE)), UINT(app.dpi));
    SetWindowPos(app.panel, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// ---- panel: contents

std::wstring DeviceLabel(const OutputDeviceInfo &d) {
    if (!d.asio) return d.name;
    std::wstring upper = d.name;
    for (auto &c : upper) c = wchar_t(towupper(c));
    return upper.find(L"ASIO") == std::wstring::npos ? d.name + L" (ASIO)" : d.name;
}

bool SelectedIsAsio() { return IsAsioId(app.settings.outputDeviceId); }

void FillDevices() {
    app.devices = ListOutputDevices(&app.defaultDeviceId);
    std::vector<OutputDeviceInfo> asio = ListAsioDrivers();
    app.haveAsio = !asio.empty();
    app.devices.insert(app.devices.end(), asio.begin(), asio.end());
    HWND combo = Ctl(IDC_DEVICE);
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    std::wstring defaultName;
    for (auto &d : app.devices) if (d.id == app.defaultDeviceId) defaultName = d.name;
    std::wstring first = L"Windows default" + (defaultName.empty() ? L"" : L" (" + defaultName + L")");
    SendMessageW(combo, CB_ADDSTRING, 0, LPARAM(first.c_str()));
    int selected = app.settings.outputDeviceId.empty() ? 0 : -1;
    for (size_t i = 0; i < app.devices.size(); i++) {
        SendMessageW(combo, CB_ADDSTRING, 0, LPARAM(DeviceLabel(app.devices[i]).c_str()));
        if (app.devices[i].id == app.settings.outputDeviceId) selected = int(i) + 1;
    }
    if (selected < 0) {
        selected = int(SendMessageW(combo, CB_ADDSTRING, 0, LPARAM(L"Not connected")));
    }
    SendMessageW(combo, CB_SETCURSEL, WPARAM(selected), 0);
}

int SelectedDeviceChannels() {
    const std::wstring &id = app.settings.outputDeviceId.empty() ? app.defaultDeviceId : app.settings.outputDeviceId;
    for (auto &d : app.devices) if (d.id == id) return d.channels;
    return 2;
}

void FillChannels() {
    HWND combo = Ctl(IDC_CHANNELS);
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    // ASIO drivers name their outputs; Varispeed learns the names the first time it plays
    // through one.
    std::vector<std::wstring> names;
    if (SelectedIsAsio()) names = LoadChannelNames(app.settings.outputDeviceId);
    int n = names.empty() ? SelectedDeviceChannels() : int(names.size());
    app.channelsShown = n;
    int selected = 0, index = 0;
    for (int left = 0; left < std::max(n - 1, 1); left += 2, index++) {
        std::wstring name = Format(L"Outputs %d–%d", left + 1, left + 2);
        if (left + 1 < int(names.size())) name = names[size_t(left)] + L" + " + names[size_t(left) + 1];
        SendMessageW(combo, CB_ADDSTRING, 0, LPARAM(name.c_str()));
        if (left == app.settings.outputLeftChannel) selected = index;
    }
    SendMessageW(combo, CB_SETCURSEL, WPARAM(selected), 0);
    Button_SetCheck(Ctl(IDC_EXCLUSIVE), app.settings.outputExclusive ? BST_CHECKED : BST_UNCHECKED);
}

void Refresh(bool force = false) {
    VSShared *sh = app.shared.get();
    app.driverAlive = app.shared.driverAlive();
    if (app.driverAlive) app.shared.readStatus(&app.status);
    else app.status = VSStatus{};
    if (sh) {
        // Another copy of the app, or a restarted one, may have changed the target.
        double shared = ClampSpeed(sh->targetSpeed.load());
        if (std::fabs(shared - app.targetSpeed) > 1e-9) app.targetSpeed = shared;
    }
    if (app.status.takeSeq != app.lastTakeSeq) {
        app.lastTakeSeq = app.status.takeSeq;
        LoadTake();
        force = true;
    }
    UpdateTrayTip();
    if (!app.panel || (!IsWindowVisible(app.panel) && !force)) return;

    const VSStatus &st = app.status;
    bool running = app.driverAlive && st.clockRunning;
    bool passthrough = running && st.outputRunning;
    double current = running ? st.currentSpeed : app.targetSpeed;
    bool layout = force;
    auto show = [&](int id, bool on) { if (Visible(id) != on) { Show(id, on); layout = true; } };

    SetText(IDC_STATE_DOT, L"●");
    std::wstring state = passthrough ? L"Audio passthrough on" : L"Audio passthrough off";
    if (ControlText(IDC_STATE_TEXT) != state) layout = true;
    SetText(IDC_STATE_TEXT, state);
    InvalidateRect(Ctl(IDC_STATE_DOT), nullptr, TRUE);

    std::wstring notice;
    if (!app.driverAlive) notice = L"Varispeed isn't open in a DAW. In your DAW's audio settings, choose the Varispeed ASIO driver.";
    else if (!st.clockRunning) notice = L"Your DAW has the Varispeed driver open, but its audio is stopped.";
    if (ControlText(IDC_NOTICE) != notice) layout = true;
    SetText(IDC_NOTICE, notice);
    show(IDC_NOTICE, !notice.empty());

    if (app.editing != IDC_PERCENT) SetText(IDC_PERCENT, Percent(current));
    if (app.editing != IDC_SEMITONES) SetText(IDC_SEMITONES, SemitoneText(12 * std::log2(current)));
    SetText(IDC_TARGET, std::fabs(current - app.targetSpeed) > 0.0005 ? L"→ " + Percent(app.targetSpeed) : L"");
    HWND slider = Ctl(IDC_SLIDER);
    if (GetCapture() != slider && SendMessageW(slider, TBM_GETPOS, 0, 0) != SliderPosition())
        SendMessageW(slider, TBM_SETPOS, TRUE, SliderPosition());

    bool recording = running && st.recording;
    SetText(IDC_RECORD, recording ? L"■  Stop" : L"●  Record");
    EnableWindow(Ctl(IDC_RECORD), passthrough && !st.saving);
    SetText(IDC_RECORD_TEXT, recording ? Duration(st.recordSeconds) : (st.saving ? L"Saving…" : L"Records what you hear"));
    show(IDC_TAKE_HINT, !app.take.path.empty());
    show(IDC_TAKE, !app.take.path.empty());
    if (!app.take.path.empty()) UpdateTip(IDC_TAKE, Format(L"%d Hz · drag into your DAW", app.take.sampleRate));
    std::wstring recProblem = app.driverAlive ? st.recordingProblem : L"";
    if (ControlText(IDC_REC_PROBLEM) != recProblem) layout = true;
    SetText(IDC_REC_PROBLEM, recProblem);
    show(IDC_REC_PROBLEM, !recProblem.empty());
    SetText(IDC_FOLDER, Folder().wstring());
    UpdateTip(IDC_FOLDER, Folder().wstring() + L" (click to show in File Explorer)");
    show(IDC_FOLDER_DEFAULT, !app.settings.recordingsFolder.empty());
    EnableWindow(Ctl(IDC_FOLDER_CHANGE), !recording && !st.saving);

    Button_SetCheck(Ctl(IDC_OUTPUT_ON), app.settings.outputEnabled ? BST_CHECKED : BST_UNCHECKED);
    show(IDC_EXCLUSIVE, !SelectedIsAsio());
    // An ASIO output just told us its channels: offer them.
    if (running && st.outputRunning && st.outputKind == kOutputAsio && st.outputChannels > 0 && st.outputChannels != app.channelsShown
        && GetFocus() != Ctl(IDC_CHANNELS))
        FillChannels();
    std::wstring outputStatus;
    if (running && app.settings.outputEnabled) {
        if (st.problem[0]) outputStatus = st.problem;
        else if (st.outputRunning) {
            outputStatus = Format(L"Latency %.0f ms · dropouts %llu", st.latencyMs, (unsigned long long)st.dropouts);
            if (st.outputKind == kOutputShared)
                outputStatus += app.haveAsio ? L"\nFor much less latency, choose your audio interface's ASIO driver above."
                                             : L"\nFor less latency, turn on exclusive mode.";
        }
    }
    if (ControlText(IDC_OUTPUT_STATUS) != outputStatus) layout = true;
    SetText(IDC_OUTPUT_STATUS, outputStatus);
    show(IDC_OUTPUT_STATUS, !outputStatus.empty());
    if (layout) {
        Layout();
        InvalidateRect(app.panel, nullptr, TRUE);
    }
}

// ---- panel: showing and hiding

void PositionPanel() {
    RECT pr;
    GetWindowRect(app.panel, &pr);
    int pw = pr.right - pr.left, ph = pr.bottom - pr.top;
    NOTIFYICONIDENTIFIER id{};
    id.cbSize = sizeof id;
    id.hWnd = app.main;
    id.uID = 1;
    RECT icon{};
    POINT anchor;
    if (SUCCEEDED(Shell_NotifyIconGetRect(&id, &icon))) anchor = {(icon.left + icon.right) / 2, (icon.top + icon.bottom) / 2};
    else GetCursorPos(&anchor);
    HMONITOR mon = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(mon, &mi);
    RECT work = mi.rcWork;
    int x = anchor.x - pw / 2, y;
    // Open toward the screen's middle from wherever the taskbar is.
    if (anchor.y > (work.top + work.bottom) / 2) y = work.bottom - ph - S(8);
    else y = work.top + S(8);
    if (anchor.x > work.right) x = work.right - pw - S(8);
    x = std::max<int>(work.left + S(8), std::min<int>(x, work.right - pw - S(8)));
    SetWindowPos(app.panel, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE);
}

void ShowPanel() {
    UINT dpi = GetDpiForWindow(app.panel);
    if (int(dpi) != app.dpi && dpi) {
        app.dpi = int(dpi);
        MakeFonts();
        EnumChildWindows(app.panel, [](HWND h, LPARAM) -> BOOL { SendMessageW(h, WM_SETFONT, WPARAM(app.font), TRUE); return TRUE; }, 0);
    }
    app.settings = LoadSettings();
    FillDevices();
    FillChannels();
    LoadTake();
    Refresh(true);
    PositionPanel();
    ShowWindow(app.panel, SW_SHOW);
    SetForegroundWindow(app.panel);
}

void HidePanel() {
    EndEdit(false);
    ShowWindow(app.panel, SW_HIDE);
    app.hiddenAt = Now();
}

void TogglePanel() {
    // A click on the tray icon first deactivates (hides) the panel: don't reopen it at once.
    if (IsWindowVisible(app.panel)) HidePanel();
    else if (Now() - app.hiddenAt > 0.3) ShowPanel();
}

void ToggleRecording() {
    VSShared *sh = app.shared.get();
    if (!sh) return;
    sh->recordWant.store(app.status.recording ? 0 : 1);
    app.shared.wake();
}

void Quit() {
    // Like the Mac app: finish any recording and put the speed back to 100%.
    if (VSShared *sh = app.shared.get()) {
        sh->recordWant.store(0);
        sh->targetSpeed.store(1.0);
    }
    app.shared.wake();
    Shell_NotifyIconW(NIM_DELETE, &app.tray);
    DestroyWindow(app.panel);
    DestroyWindow(app.main);
}

LRESULT CALLBACK PanelProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && !app.modal && IsWindowVisible(h)) HidePanel();
            return 0;
        case WM_CTLCOLORSTATIC: {
            HDC dc = HDC(wp);
            int id = GetDlgCtrlID(HWND(lp));
            SetBkColor(dc, GetSysColor(COLOR_WINDOW));
            COLORREF color = GetSysColor(COLOR_WINDOWTEXT);
            switch (id) {
                case IDC_STATE_DOT: color = app.status.outputRunning && app.driverAlive && app.status.clockRunning ? kGreen : RGB(190, 190, 190); break;
                case IDC_STATE_TEXT: case IDC_SEMITONES: case IDC_TARGET: case IDC_MIN_LABEL: case IDC_MAX_LABEL:
                case IDC_RECORD_TEXT: case IDC_TAKE_HINT: case IDC_SAVE_LABEL: case IDC_OUTPUT_STATUS:
                    color = kSecondary;
                    if (id == IDC_OUTPUT_STATUS && app.status.problem[0]) color = kWarning;
                    if (id == IDC_RECORD_TEXT && app.status.recording) color = kRed;
                    break;
                case IDC_NOTICE: case IDC_REC_PROBLEM: color = kWarning; break;
                case IDC_FOLDER: case IDC_FOLDER_DEFAULT: color = kLink; break;
            }
            SetTextColor(dc, color);
            return LRESULT(app.background);
        }
        case WM_SETCURSOR: {
            int id = GetDlgCtrlID(HWND(wp));
            if (id == IDC_FOLDER || id == IDC_FOLDER_DEFAULT) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
            break;
        }
        case WM_HSCROLL:
            if (HWND(lp) == Ctl(IDC_SLIDER)) {
                SetSliderPosition(int(SendMessageW(Ctl(IDC_SLIDER), TBM_GETPOS, 0, 0)));
                Refresh();
            }
            return 0;
        case WM_COMMAND: {
            int id = LOWORD(wp), code = HIWORD(wp);
            switch (id) {
                case IDC_PERCENT: case IDC_SEMITONES: if (code == STN_DBLCLK) BeginEdit(id); break;
                case IDC_DOWN12: NudgeSemitones(-12); break;
                case IDC_DOWN1: NudgeSemitones(-1); break;
                case IDC_UP1: NudgeSemitones(1); break;
                case IDC_UP12: NudgeSemitones(12); break;
                case IDC_RESET: case IDM_RESET: SetSpeed(1.0); break;
                case IDC_RECORD: ToggleRecording(); break;
                case IDC_FOLDER: if (code == STN_CLICKED) RevealRecordings(); break;
                case IDC_FOLDER_DEFAULT:
                    if (code == STN_CLICKED) { app.settings.recordingsFolder.clear(); SaveAndNotify(); LoadTake(); }
                    break;
                case IDC_FOLDER_CHANGE: ChooseFolder(); break;
                case IDC_OUTPUT_ON:
                    app.settings.outputEnabled = Button_GetCheck(Ctl(IDC_OUTPUT_ON)) == BST_CHECKED;
                    SaveAndNotify();
                    break;
                case IDC_EXCLUSIVE:
                    app.settings.outputExclusive = Button_GetCheck(Ctl(IDC_EXCLUSIVE)) == BST_CHECKED;
                    SaveAndNotify();
                    break;
                case IDC_DEVICE:
                    if (code == CBN_DROPDOWN) {
                        app.modal = true;                  // the dropdown list takes activation on some systems
                        FillDevices();
                    } else if (code == CBN_CLOSEUP) {
                        app.modal = false;
                    } else if (code == CBN_SELCHANGE) {
                        int sel = int(SendMessageW(Ctl(IDC_DEVICE), CB_GETCURSEL, 0, 0));
                        if (sel == 0) app.settings.outputDeviceId.clear();
                        else if (sel - 1 < int(app.devices.size())) app.settings.outputDeviceId = app.devices[size_t(sel - 1)].id;
                        else break;                        // "Not connected"
                        app.settings.outputLeftChannel = 0;
                        SaveAndNotify();
                        FillChannels();
                    }
                    break;
                case IDC_CHANNELS:
                    if (code == CBN_DROPDOWN) app.modal = true;
                    else if (code == CBN_CLOSEUP) app.modal = false;
                    else if (code == CBN_SELCHANGE) {
                        app.settings.outputLeftChannel = int(SendMessageW(Ctl(IDC_CHANNELS), CB_GETCURSEL, 0, 0)) * 2;
                        SaveAndNotify();
                    }
                    break;
                case IDC_QUIT: case IDM_QUIT: Quit(); return 0;
                case IDCANCEL: HidePanel(); break;
            }
            Refresh();
            return 0;
        }
        case WM_END_EDIT:
            EndEdit(wp != 0);
            Refresh(true);
            return 0;
        case WM_DPICHANGED: {
            app.dpi = HIWORD(wp);
            MakeFonts();
            EnumChildWindows(h, [](HWND c, LPARAM) -> BOOL { SendMessageW(c, WM_SETFONT, WPARAM(app.font), TRUE); return TRUE; }, 0);
            SendMessageW(Ctl(IDC_TITLE), WM_SETFONT, WPARAM(app.fontBold), TRUE);
            SendMessageW(Ctl(IDC_PERCENT), WM_SETFONT, WPARAM(app.fontBig), TRUE);
            for (int id : {IDC_STATE_DOT, IDC_STATE_TEXT, IDC_TARGET, IDC_MIN_LABEL, IDC_MAX_LABEL, IDC_TAKE_HINT,
                           IDC_REC_PROBLEM, IDC_SAVE_LABEL, IDC_FOLDER, IDC_FOLDER_DEFAULT, IDC_FOLDER_CHANGE, IDC_OUTPUT_STATUS})
                SendMessageW(Ctl(id), WM_SETFONT, WPARAM(app.fontSmall), TRUE);
            Layout();
            return 0;
        }
        case WM_CLOSE:
            HidePanel();
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, IDM_OPEN, L"Open Varispeed");
    AppendMenuW(menu, MF_STRING, IDM_RESET, L"Back to 100%");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (StartsWithWindows() ? MF_CHECKED : 0), IDM_STARTUP, L"Start with Windows");
    AppendMenuW(menu, MF_STRING, IDM_QUIT, L"Quit Varispeed");
    SetMenuDefaultItem(menu, IDM_OPEN, FALSE);
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(app.main);
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, p.x, p.y, 0, app.main, nullptr);
    DestroyMenu(menu);
    switch (cmd) {
        case IDM_OPEN: ShowPanel(); break;
        case IDM_RESET: SetSpeed(1.0); Refresh(); break;
        case IDM_STARTUP: SetStartsWithWindows(!StartsWithWindows()); break;
        case IDM_QUIT: Quit(); break;
    }
}

LRESULT CALLBACK MainProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == app.taskbarCreated && msg) { AddTrayIcon(); return 0; }   // Explorer restarted
    switch (msg) {
        case WM_TRAY:
            switch (LOWORD(lp)) {
                case NIN_SELECT: case NIN_KEYSELECT: case WM_LBUTTONUP: TogglePanel(); break;
                case WM_CONTEXTMENU: case WM_RBUTTONUP: ShowTrayMenu(); break;
            }
            return 0;
        case WM_SHOW_PANEL:
            ShowPanel();
            return 0;
        case WM_TIMER:
            Refresh();
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmdLine, int) {
    std::wstring args = cmdLine ? cmdLine : L"";
    bool background = args.find(L"--background") != std::wstring::npos;

    // One copy at a time: a second launch just opens the first one's panel.
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\Varispeed.App.v1");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(kMainClass, nullptr)) {
            AllowSetForegroundWindow(ASFW_ANY);
            PostMessageW(other, WM_SHOW_PANEL, 0, 0);
        }
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    OleInitialize(nullptr);
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_BAR_CLASSES | ICC_STANDARD_CLASSES | ICC_TAB_CLASSES};
    InitCommonControlsEx(&icc);

    app.instance = instance;
    app.background = GetSysColorBrush(COLOR_WINDOW);
    app.icon = MakeDialIcon(GetSystemMetrics(SM_CXSMICON));
    app.iconLarge = MakeDialIcon(GetSystemMetrics(SM_CXICON));
    app.settings = LoadSettings();
    if (!app.shared.get()) {
        MessageBoxW(nullptr, L"Varispeed couldn't open its control channel.", L"Varispeed", MB_ICONERROR);
        return 1;
    }
    app.targetSpeed = ClampSpeed(app.shared.get()->targetSpeed.load());

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = MainProc;
    wc.hInstance = instance;
    wc.lpszClassName = kMainClass;
    wc.hIcon = app.iconLarge;
    RegisterClassExW(&wc);
    WNDCLASSEXW pc{sizeof pc};
    pc.lpfnWndProc = PanelProc;
    pc.hInstance = instance;
    pc.lpszClassName = kPanelClass;
    pc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    pc.hbrBackground = app.background;
    pc.hIcon = app.iconLarge;
    pc.style = CS_DROPSHADOW;
    RegisterClassExW(&pc);
    WNDCLASSEXW tc{sizeof tc};
    tc.lpfnWndProc = TakeProc;
    tc.hInstance = instance;
    tc.lpszClassName = kTakeClass;
    tc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    tc.style = CS_DBLCLKS;
    RegisterClassExW(&tc);

    app.main = CreateWindowExW(0, kMainClass, L"Varispeed", 0, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    app.panel = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kPanelClass, L"Varispeed", WS_POPUP | WS_BORDER,
                                0, 0, 100, 100, app.main, nullptr, instance, nullptr);
    app.dpi = int(GetDpiForWindow(app.panel));
    if (app.dpi <= 0) app.dpi = 96;
    MakeFonts();
    CreateControls();
    app.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    AddTrayIcon();
    SetTimer(app.main, kTimer, 100, nullptr);
    LoadTake();
    app.lastTakeSeq = app.shared.driverAlive() && app.shared.readStatus(&app.status) ? app.status.takeSeq : 0;
    if (!background) PostMessageW(app.main, WM_SHOW_PANEL, 0, 0);

    ACCEL accels[] = {{FCONTROL | FVIRTKEY, '0', IDM_RESET}, {FCONTROL | FVIRTKEY, 'Q', IDM_QUIT}};
    HACCEL accel = CreateAcceleratorTableW(accels, 2);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (app.panel && IsWindowVisible(app.panel) && !app.edit) {
            if (TranslateAcceleratorW(app.panel, accel, &m)) continue;
            if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE) { HidePanel(); continue; }
            if (IsDialogMessageW(app.panel, &m)) continue;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    DestroyAcceleratorTable(accel);
    OleUninitialize();
    if (single) CloseHandle(single);
    return 0;
}
