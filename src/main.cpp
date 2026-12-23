// LumaGuard Desktop - small native tray app that protects OLED monitors and handles per-monitor brightness.
//
// Design rules:
//  * Monitors are identified by the panel itself (EDID maker + serial), never by Windows' display number.
//  * An overlay window exists only while something is dimmed. While the screen is lit there is nothing on it.
//  * One coarse timer: 1 s normally, 100 ms only while a screen is dimmed so it wakes quickly.
//  * No input hooks, no gamma ramps, nothing left behind if the process dies.
//  * Brightness uses the best control the monitor offers: its own (DDC/CI or Samsung's network control), then Windows'
//    HDR desktop level, and a dimming overlay only when neither exists.
#define UNICODE
#define _UNICODE
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <windowsx.h>
#include <dbt.h>
#include <shellapi.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <powrprof.h>
#include <physicalmonitorenumerationapi.h>
#include <highlevelmonitorconfigurationapi.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <xinput.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <initguid.h>
#include <winnt.h>
#include <algorithm>
#include <cstdio>
#include <cstdarg>
#include <set>
#include <string>
#include <vector>
#include "resource.h"

using std::wstring;
using std::vector;

static const wchar_t kApp[] = L"LumaGuard Desktop";
static const wchar_t kMainClass[] = L"LumaGuardMain";
static const wchar_t kOverlayClass[] = L"LumaGuardOverlay";
static const wchar_t kBarClass[] = L"LumaGuardBar";
static const wchar_t kSettingsClass[] = L"LumaGuardSettings";
static const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

enum { WM_APP_TRAY = WM_APP + 1, WM_APP_SHOW, WM_APP_PANEL, WM_APP_PAIR, WM_APP_TEST_IDLE, WM_APP_REBUILD };   // TEST_IDLE: wParam = milliseconds of idle time to pretend have passed
enum { T_TICK = 1, T_FADE, T_REFRESH };
enum { HK_BLACKOUT = 1, HK_NIGHT };
enum { M_BLACKOUT = 100, M_SETTINGS, M_EXIT, M_NIGHT, M_RESUME, M_PAUSE30, M_PAUSE60, M_PAUSE120, M_PAUSEINF, M_IN30, M_IN60, M_IN120, M_INCANCEL };
enum { C_SCREEN = 500, C_AWAY, C_AUTOSTART, C_ADVANCED, C_AUTOHIDE, C_ALLAUTO, C_BLACKNOW, C_NIGHTNOW, C_NL = 520, C_NLK, C_NLKVAL, C_NLOPEN, C_MON = 1000 };  // C_MON + 10*i + {0 when-unused combo, 1 panel slider, 2 its value, 3 HDR slider, 4 its value, 5 connect button,
                                                                                      // 6 idle time, 7 dim level, 8 taskbar style, 9 Good night; + 500 keep lit, + 501 taskbar delay, + 502 taskbar fade,
                                                                                      // + 503 automatic/custom, + 504 is an OLED}

enum State { Lit, Dim, Black };          // also the per-monitor choice of what to do when it's unused
enum BarStyle { BarShow, BarFade, BarBlack };   // leave alone, fade to black, black at once
enum Hw { HwUnknown, HwNo, HwDdc, HwNet };

struct Mon {
    wstring key, name, gdi;
    HMONITOR h = nullptr;
    RECT rc{};
    bool primary = false, clone = false;
    bool automatic = true, oled = false;   // Automatic picks the options below; custom ones stay saved for later
    int mode = Lit;
    int idleMin = 5, dimTo = 30; // when it counts as unused, and how far Dim goes
    int barStyle = BarShow, barDelay = 2, barFade = 500; // seconds without the mouse on it, milliseconds
    bool night = true, keepLit = true;
    LUID adapter{}; UINT32 target_id = 0;
    bool hdr = false;            // Windows HDR is on for this monitor
    Hw hw = HwUnknown;           // real panel brightness, only probed while Settings is open
    int hwPct = 0;
    wstring note;                // status of the network link, shown in Settings
    bool pairing = false;
    wstring why;                 // why it is being kept lit, for the log
    bool hdrLocked = false;      // ignores its own brightness control while HDR is on
    int soft = 100;              // overlay brightness, the last resort
    HWND ov = nullptr;
    HWND bar = nullptr;          // black cover over the taskbar
    double barAlpha = 0;
    ULONGLONG barUsed = 0;
    State state = Lit;
    bool manual = false, armed = false;
    ULONGLONG lastActive = 0;
    double alpha = 0;
    int target = 0;
};

static HINSTANCE g_inst;
static HWND g_main, g_settings;
static vector<Mon> g_mons;
static wstring g_dir, g_ini, g_logPath;
static UINT g_taskbarCreated;
static int g_awayMin = 15;
static wstring g_shown;                  // key of the screen picked in Settings
static bool g_night = false, g_displaysOff = false;   // Good night: everything black, then the displays are switched off
static ULONGLONG g_sleepAt = 0;          // "Good night in..." timer
static ULONGLONG g_nightSince = 0, g_offAt = 0, g_lastInput = 0;
static POINT g_nightPt;
static ULONGLONG g_pauseUntil = 0;       // 0 = running, ~0 = until resumed
static bool g_refreshPending = false;
static int g_refreshTries = 0;
static UINT g_tickMs = 0;
static bool g_hotkeyOk = false, g_nightKeyOk = false;
static ULONGLONG g_lastFade = 0;

// ---------------------------------------------------------------- helpers

static void Log(const wchar_t* fmt, ...) {
    wchar_t msg[600];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(msg, _TRUNCATE, fmt, ap);
    va_end(ap);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(g_logPath.c_str(), GetFileExInfoStandard, &fa) && fa.nFileSizeLow > 256 * 1024)
        MoveFileExW(g_logPath.c_str(), (g_logPath + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_logPath.c_str(), L"a, ccs=UTF-8") || !f) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fwprintf(f, L"%04d-%02d-%02d %02d:%02d:%02d  %s\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, msg);
    fclose(f);
}

static int IniInt(const wchar_t* sec, const wchar_t* key, int def) {
    return (int)GetPrivateProfileIntW(sec, key, def, g_ini.c_str());
}
static void IniSet(const wchar_t* sec, const wchar_t* key, int v) {
    WritePrivateProfileStringW(sec, key, std::to_wstring(v).c_str(), g_ini.c_str());
}
static void SaveGlobals() { IniSet(L"General", L"GoodNightAfterMinutes", g_awayMin); }
static void SaveMon(const Mon& m) {
    WritePrivateProfileStringW(m.key.c_str(), L"Name", m.name.c_str(), g_ini.c_str());
    IniSet(m.key.c_str(), L"Automatic", m.automatic);
    IniSet(m.key.c_str(), L"Oled", m.oled);
    IniSet(m.key.c_str(), L"SoftwareBrightness", m.soft);
    IniSet(m.key.c_str(), L"BrightnessLockedInHdr", m.hdrLocked);
    if (m.automatic) return;
    IniSet(m.key.c_str(), L"WhenUnused", m.mode);   // 0 leave on, 1 dim, 2 black
    IniSet(m.key.c_str(), L"UnusedAfterMinutes", m.idleMin);
    IniSet(m.key.c_str(), L"DimToPercent", m.dimTo);
    IniSet(m.key.c_str(), L"Taskbar", m.barStyle);     // 0 leave alone, 1 fade to black, 2 black at once
    IniSet(m.key.c_str(), L"TaskbarDelaySeconds", m.barDelay);
    IniSet(m.key.c_str(), L"TaskbarFadeMs", m.barFade);
    IniSet(m.key.c_str(), L"GoodNight", m.night);
    IniSet(m.key.c_str(), L"KeepLitForFullscreenAndVideo", m.keepLit);
}
static bool AutostartOn() {
    wchar_t buf[MAX_PATH * 2]; DWORD cb = sizeof buf;
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kApp, RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS;
}
static void SetAutostart(bool on) {
    if (!on) { RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kApp); return; }
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wstring v = L"\"" + wstring(exe) + L"\"";
    RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kApp, REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}
// ---- Windows Night light. Windows has no official API for it, so this edits the same registry records its Settings page
// does ("CloudStore" values in Microsoft's Bond compact format) and leaves every field it doesn't know untouched.
typedef vector<BYTE> Bytes;
static const wchar_t kNlBase[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\CloudStore\\Store\\DefaultAccount\\Current\\";
static const wchar_t kNlSettings[] = L"default$windows.data.bluelightreduction.settings\\windows.data.bluelightreduction.settings";
static const wchar_t kNlState[] = L"default$windows.data.bluelightreduction.bluelightreductionstate\\windows.data.bluelightreduction.bluelightreductionstate";

static void PutVar(Bytes& b, ULONGLONG v) { for (; v >= 128; v >>= 7) b.push_back((BYTE)(v | 128)); b.push_back((BYTE)v); }
static bool GetVar(const Bytes& b, size_t& p, ULONGLONG& v) {
    v = 0;
    for (int sh = 0; p < b.size() && sh < 64; sh += 7) { BYTE c = b[p++]; v |= (ULONGLONG)(c & 127) << sh; if (!(c & 128)) return true; }
    return false;
}
struct Field { int id, type; size_t start, value, end; };
static bool NextField(const Bytes& b, size_t& p, Field& f) {     // false at the end of the record or on anything unexpected (type -1)
    f.type = -1; f.start = p;
    if (p >= b.size()) return false;
    BYTE h = b[p++]; f.type = h & 31; f.id = h >> 5;
    if (f.type == 0) return false;
    if (f.id == 6 && p < b.size()) f.id = b[p++];
    else if (f.id == 7) { f.type = -1; return false; }
    f.value = p;
    ULONGLONG v;
    if (f.type == 2 || f.type == 3 || f.type == 14) p++;
    else if ((f.type >= 4 && f.type <= 6) || (f.type >= 15 && f.type <= 17)) { if (!GetVar(b, p, v)) { f.type = -1; return false; } }
    else if (f.type == 10) { Field in; while (NextField(b, p, in)) {} if (in.type != 0) { f.type = -1; return false; } }
    else { f.type = -1; return false; }
    f.end = p;
    return p <= b.size();
}
// Returns the record inside the envelope; an untouched PC has an empty one.
static bool NlLoad(const wchar_t* key, Bytes& inner) {
    Bytes b(1024); DWORD cb = (DWORD)b.size();
    if (RegGetValueW(HKEY_CURRENT_USER, (wstring(kNlBase) + key).c_str(), L"Data", RRF_RT_REG_BINARY, nullptr, b.data(), &cb) != ERROR_SUCCESS) return false;
    b.resize(cb);
    static const BYTE head[] = { 0x43, 0x42, 1, 0, 0x0A, 2, 1, 0, 0x2A };
    if (cb < 13 || memcmp(b.data(), head, sizeof head)) return false;
    if (b[9] == 0x2A) { inner = { 0x43, 0x42, 1, 0, 0 }; return true; }
    size_t p = 10; ULONGLONG t, n;
    if (b[9] != 6 || !GetVar(b, p, t) || p + 4 > cb || b[p] != 0x2A || b[p + 1] != 0x2B || b[p + 2] != 0x0E) return false;
    p += 3;
    if (!GetVar(b, p, n) || p + n > cb || n < 5 || b[p] != 0x43 || b[p + 1] != 0x42) return false;
    inner.assign(b.begin() + p, b.begin() + p + (size_t)n);
    size_t q = 4; Field f; while (NextField(inner, q, f)) {}
    return f.type == 0;
}
static void NlSave(const wchar_t* key, const Bytes& inner) {
    Bytes b{ 0x43, 0x42, 1, 0, 0x0A, 2, 1, 0, 0x2A, 6 };
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    PutVar(b, ((ULONGLONG)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10000000 - 11644473600ull);
    b.insert(b.end(), { 0x2A, 0x2B, 0x0E }); PutVar(b, inner.size());
    b.insert(b.end(), inner.begin(), inner.end()); b.insert(b.end(), 3, 0);
    RegSetKeyValueW(HKEY_CURRENT_USER, (wstring(kNlBase) + key).c_str(), L"Data", REG_BINARY, b.data(), (DWORD)b.size());
}
static bool NlGet(bool& on, int& kelvin) {
    Bytes st, se; Field f; size_t p = 4;
    if (!NlLoad(kNlState, st) || !NlLoad(kNlSettings, se)) return false;
    on = false; kelvin = 4000;
    while (NextField(st, p, f)) if (f.id == 0 && f.type == 16) on = true;
    for (p = 4; NextField(se, p, f);) if (f.id == 40 && f.type == 15) { size_t q = f.value; ULONGLONG v; if (GetVar(se, q, v)) kelvin = (int)(v >> 1); }
    kelvin = std::clamp(kelvin, 1200, 6500);
    return true;
}
static void NlSetOn(bool on) {
    Bytes b{ 0x43, 0x42, 1, 0 };
    if (on) b.insert(b.end(), { 0x10, 0 });
    b.insert(b.end(), { 0xD0, 0x0A, 2, 0xC6, 0x14 });
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    PutVar(b, (ULONGLONG)ft.dwHighDateTime << 32 | ft.dwLowDateTime);
    b.push_back(0);
    NlSave(kNlState, b);
}
static void NlSetKelvin(int k) {
    Bytes b; Field f; size_t p = 4;
    if (!NlLoad(kNlSettings, b)) return;
    Bytes v{ 0xCF, 0x28 }; PutVar(v, (ULONGLONG)k * 2);
    size_t at = b.size() - 1;
    while (NextField(b, p, f)) {
        if (f.id == 40) { b.erase(b.begin() + f.start, b.begin() + f.end); at = f.start; break; }
        if (f.id > 40) { at = f.start; break; }
    }
    b.insert(b.begin() + at, v.begin(), v.end());
    NlSave(kNlSettings, b);
}

static bool Paused() { return g_pauseUntil && GetTickCount64() < g_pauseUntil; }

// First-run guess only; the choice in Settings decides after that.
static bool LooksLikeOled(const wstring& name) {
    static const wchar_t* known[] = { L"OLED", L"G80SD", L"G81SF", L"G60SD", L"G61SD", L"G85SB", L"G85SD", L"G95SC", L"G93SC", L"G95SD", L"G93SD",
        L"AW3423DW", L"AW3225QF", L"AW2725DF", L"AW2725Q ", L"PG27AQDM", L"PG27UCDM", L"PG32UCDM", L"PG34WCDM", L"PG39WCDM", L"PG42UQ", L"PG48UQ",
        L"XG27AQDM", L"FO32U2", L"FO27Q3", L"FI32U2", L"271QRX", L"321URX", L"321UPX", L"341CQPX", L"491CQPX", L"27GR95QE", L"27GS95QE", L"32GS95UE", L"45GR95QE", L"45GS95QE" };
    wstring n = name + L" ";
    CharUpperBuffW(&n[0], (DWORD)n.size());
    for (auto k : known) if (n.find(k) != wstring::npos) return true;
    return false;
}

// ---------------------------------------------------------------- monitor identity

// "\\?\DISPLAY#SAME035#5&141ead61&0&UID4353#{guid}" -> "SAM-<serial>" or, if the panel reports no serial, "SAME035".
// The connector (UID) is deliberately left out so a panel keeps its settings on another port, and the product code is
// left out when there is a serial because dual-mode monitors report a different product code per mode.
static wstring PanelKey(const wchar_t* path) {
    wstring p = path;
    size_t a = p.find(L'#');
    size_t b = a == wstring::npos ? a : p.find(L'#', a + 1);
    size_t c = b == wstring::npos ? b : p.find(L'#', b + 1);
    if (c == wstring::npos) return L"UNKNOWN";
    wstring hwid = p.substr(a + 1, b - a - 1), inst = p.substr(b + 1, c - b - 1);
    BYTE edid[512]; DWORD cb = sizeof edid;
    wstring rk = L"SYSTEM\\CurrentControlSet\\Enum\\DISPLAY\\" + hwid + L"\\" + inst + L"\\Device Parameters";
    if (RegGetValueW(HKEY_LOCAL_MACHINE, rk.c_str(), L"EDID", RRF_RT_REG_BINARY, nullptr, edid, &cb) == ERROR_SUCCESS && cb >= 16) {
        DWORD s = edid[12] | edid[13] << 8 | edid[14] << 16 | (DWORD)edid[15] << 24;
        if (s && s != 0x01010101 && s != 0xFFFFFFFF) {
            wchar_t buf[32]; swprintf_s(buf, L"%.3s-%08X", hwid.c_str(), s);
            return buf;
        }
    }
    return hwid;
}

// ---- Windows' HDR desktop level (the "SDR content brightness" slider): 80 nits + 4 per percent.
static bool HdrOn(const Mon& m) {
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 a{};
    a.header = { DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2, sizeof a, m.adapter, m.target_id };
    if (DisplayConfigGetDeviceInfo(&a.header) == ERROR_SUCCESS) return a.activeColorMode == DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR;
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO b{};   // before Windows 11 24H2
    b.header = { DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof b, m.adapter, m.target_id };
    return DisplayConfigGetDeviceInfo(&b.header) == ERROR_SUCCESS && b.advancedColorEnabled && !b.wideColorEnforced;
}
static int HdrLevel(const Mon& m) {
    DISPLAYCONFIG_SDR_WHITE_LEVEL w{};
    w.header = { DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof w, m.adapter, m.target_id };
    if (DisplayConfigGetDeviceInfo(&w.header) != ERROR_SUCCESS) return 0;
    return std::clamp(((int)w.SDRWhiteLevel - 1000 + 25) / 50, 0, 100);
}
static void SetHdrLevel(const Mon& m, int pct, bool final) {
    // Undocumented but long-stable request that Windows' own slider uses.
    struct { DISPLAYCONFIG_DEVICE_INFO_HEADER header; UINT32 level; BYTE final; } w{};
    w.header = { (DISPLAYCONFIG_DEVICE_INFO_TYPE)0xFFFFFFEE, sizeof w, m.adapter, m.target_id };
    w.level = 1000 + 50 * pct; w.final = final;
    DisplayConfigSetDeviceInfo(&w.header);
}

static void LoadMon(Mon& m) {
    const wchar_t* k = m.key.c_str();
    m.automatic = IniInt(k, L"Automatic", 1);
    m.oled = IniInt(k, L"Oled", LooksLikeOled(m.name));
    m.soft = std::clamp(IniInt(k, L"SoftwareBrightness", 100), 20, 100);
    m.hdrLocked = IniInt(k, L"BrightnessLockedInHdr", 0);
    if (m.automatic) {          // OLED: black and a hidden taskbar. Others: just dim.
        m.mode = m.oled ? Black : Dim; m.idleMin = 5; m.dimTo = 30;
        m.barStyle = m.oled ? BarFade : BarShow; m.barDelay = 2; m.barFade = 500;
        m.night = m.keepLit = true;
        return;
    }
    m.mode = std::clamp(IniInt(k, L"WhenUnused", m.oled ? Black : Lit), 0, 2);
    m.idleMin = std::max(IniInt(k, L"UnusedAfterMinutes", 5), 1);
    m.dimTo = std::clamp(IniInt(k, L"DimToPercent", 30), 0, 100);
    m.barStyle = std::clamp(IniInt(k, L"Taskbar", BarShow), 0, 2);
    m.barDelay = std::clamp(IniInt(k, L"TaskbarDelaySeconds", 2), 1, 3600);
    m.barFade = std::clamp(IniInt(k, L"TaskbarFadeMs", 500), 50, 10000);
    m.night = IniInt(k, L"GoodNight", 1);
    m.keepLit = IniInt(k, L"KeepLitForFullscreenAndVideo", 1);
}
static void SetAutomatic(Mon& m, bool on) {
    if (m.automatic == on) return;
    m.automatic = on;
    bool saved = IniInt(m.key.c_str(), L"WhenUnused", -1) >= 0;
    if (!on && saved) { IniSet(m.key.c_str(), L"Automatic", 0); LoadMon(m); }
    else { SaveMon(m); LoadMon(m); }        // the first time, Custom starts from what Automatic was doing
    m.manual = false; m.lastActive = GetTickCount64();
}

struct GdiMon { HMONITOR h; MONITORINFOEXW mi; };
static BOOL CALLBACK EnumMonCb(HMONITOR h, HDC, LPRECT, LPARAM lp) {
    GdiMon g{ h }; g.mi.cbSize = sizeof g.mi;
    if (GetMonitorInfoW(h, &g.mi)) ((vector<GdiMon>*)lp)->push_back(g);
    return TRUE;
}

// Reads the current layout. Returns false if Windows is mid-change and the answer isn't consistent yet.
static bool ReadLayout(vector<Mon>& out) {
    out.clear();
    vector<GdiMon> gdi;
    EnumDisplayMonitors(nullptr, nullptr, EnumMonCb, (LPARAM)&gdi);

    vector<DISPLAYCONFIG_PATH_INFO> paths; vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG rc = ERROR_INSUFFICIENT_BUFFER;
    for (int i = 0; i < 4 && rc == ERROR_INSUFFICIENT_BUFFER; i++) {
        UINT32 np = 0, nm = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return false;
        paths.resize(np); modes.resize(nm);
        rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr);
        if (rc == ERROR_SUCCESS) paths.resize(np);
    }
    if (rc != ERROR_SUCCESS) return false;

    struct Panel { wstring gdi, path, key, name; LUID adapter; UINT32 id; };
    vector<Panel> panels;
    for (auto& p : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME s{};
        s.header = { DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof s, p.sourceInfo.adapterId, p.sourceInfo.id };
        DISPLAYCONFIG_TARGET_DEVICE_NAME t{};
        t.header = { DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof t, p.targetInfo.adapterId, p.targetInfo.id };
        if (DisplayConfigGetDeviceInfo(&s.header) != ERROR_SUCCESS || DisplayConfigGetDeviceInfo(&t.header) != ERROR_SUCCESS) continue;
        Panel x{ s.viewGdiDeviceName, t.monitorDevicePath, PanelKey(t.monitorDevicePath), t.monitorFriendlyDeviceName, p.targetInfo.adapterId, p.targetInfo.id };
        if (x.name.empty()) x.name = L"Display (" + x.key + L")";
        panels.push_back(x);
    }
    // Two identical panels without serials: tell them apart by connection path.
    std::sort(panels.begin(), panels.end(), [](const Panel& a, const Panel& b) { return a.path < b.path; });
    for (size_t i = 0; i < panels.size(); i++) {
        int n = 1;
        for (size_t j = 0; j < i; j++) if (panels[j].key == panels[i].key || panels[j].key.rfind(panels[i].key + L"#", 0) == 0) n++;
        if (n > 1) panels[i].key += L"#" + std::to_wstring(n);
    }

    bool complete = true;
    for (auto& g : gdi) {
        Mon m; m.h = g.h; m.rc = g.mi.rcMonitor; m.gdi = g.mi.szDevice; m.primary = g.mi.dwFlags & MONITORINFOF_PRIMARY;
        int n = 0;
        for (auto& p : panels) {
            if (p.gdi != m.gdi) continue;
            Mon one; one.key = p.key; one.name = p.name;
            LoadMon(one);
            // Duplicate mode: several panels show one image, so the most protective choice wins.
            if (n == 0 || one.mode > m.mode) { m.key = p.key; m.mode = one.mode; m.adapter = p.adapter; m.target_id = p.id; }
            m.name += (n ? L" + " : L"") + p.name;
            n++;
        }
        if (!n) { complete = false; continue; }
        m.clone = n > 1;
        m.hdr = HdrOn(m);
        LoadMon(m);
        out.push_back(m);
    }
    std::sort(out.begin(), out.end(), [](const Mon& a, const Mon& b) { return a.rc.left != b.rc.left ? a.rc.left < b.rc.left : a.rc.top < b.rc.top; });
    return complete && !out.empty();
}

// ---------------------------------------------------------------- Samsung network control
//
// Samsung's smart monitors ignore DDC/CI but run "IP Remote", a small JSON-RPC server on the local network that sets the
// real panel brightness. Protocol as documented by github.com/OldValencia/samsung-odyssey-brightness (MIT).

struct NetLink { wstring ip, id, token; };      // id = the monitor's own network identity, used to find it again if its address changes
static const int kNetMax = 50;                  // the monitor's own brightness scale is 0-50

static wstring Protect(const wstring& s) {      // the token is stored encrypted for this Windows user
    DATA_BLOB in{ (DWORD)(s.size() * 2), (BYTE*)s.data() }, out{};
    if (s.empty() || !CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return L"";
    wstring h; wchar_t b[3];
    for (DWORD i = 0; i < out.cbData; i++) { swprintf_s(b, L"%02X", out.pbData[i]); h += b; }
    LocalFree(out.pbData);
    return h;
}
static wstring Unprotect(const wstring& h) {
    vector<BYTE> b;
    for (size_t i = 0; i + 1 < h.size(); i += 2) b.push_back((BYTE)wcstoul(h.substr(i, 2).c_str(), nullptr, 16));
    DATA_BLOB in{ (DWORD)b.size(), b.data() }, out{};
    if (b.empty() || !CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return L"";
    wstring s((wchar_t*)out.pbData, out.cbData / 2);
    LocalFree(out.pbData);
    return s;
}
static wstring IniStr(const wstring& sec, const wchar_t* key) {
    vector<wchar_t> b(4096);
    GetPrivateProfileStringW(sec.c_str(), key, L"", b.data(), (DWORD)b.size(), g_ini.c_str());
    return b.data();
}
static NetLink LoadLink(const wstring& key) { return { IniStr(key, L"NetworkAddress"), IniStr(key, L"NetworkId"), Unprotect(IniStr(key, L"NetworkToken")) }; }
static void SaveLink(const wstring& key, const NetLink& l) {
    WritePrivateProfileStringW(key.c_str(), L"NetworkAddress", l.ip.c_str(), g_ini.c_str());
    WritePrivateProfileStringW(key.c_str(), L"NetworkId", l.id.c_str(), g_ini.c_str());
    WritePrivateProfileStringW(key.c_str(), L"NetworkToken", Protect(l.token).c_str(), g_ini.c_str());
}
static bool IsSamsung(const Mon& m) { return m.key.rfind(L"SAM", 0) == 0; }

static std::string Utf8(const wstring& w) {
    std::string s(WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr), 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), (int)s.size(), nullptr, nullptr);
    return s;
}
// Finds "key": value in a flat JSON reply and returns it without quotes.
static std::string JsonGet(const std::string& j, const char* key) {
    size_t p = j.find("\"" + std::string(key) + "\"");
    if (p == std::string::npos || (p = j.find(':', p)) == std::string::npos) return "";
    p = j.find_first_not_of(" \t\r\n", p + 1);
    if (p == std::string::npos) return "";
    if (j[p] != '"') return j.substr(p, j.find_first_of(",} \r\n", p) - p);
    std::string v;
    for (p++; p < j.size() && j[p] != '"'; p++) { if (j[p] == '\\' && p + 1 < j.size()) p++; v += j[p]; }
    return v;
}
static bool Http(const wstring& ip, int port, const wchar_t* path, const std::string* post, int waitMs, std::string& reply) {
    struct H { HINTERNET h; ~H() { if (h) WinHttpCloseHandle(h); } };
    H s{ WinHttpOpen(L"LumaGuard Desktop", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0) };
    H c{ s.h ? WinHttpConnect(s.h, ip.c_str(), (INTERNET_PORT)port, 0) : nullptr };
    H r{ c.h ? WinHttpOpenRequest(c.h, post ? L"POST" : L"GET", path, nullptr, nullptr, nullptr, post ? WINHTTP_FLAG_SECURE : 0) : nullptr };
    if (!r.h) return false;
    // The monitor makes its own certificate, so there is no authority to check it against.
    DWORD f = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID | SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
    if (post) WinHttpSetOption(r.h, WINHTTP_OPTION_SECURITY_FLAGS, &f, sizeof f);
    WinHttpSetTimeouts(r.h, 2000, 2000, 2000, waitMs);
    const wchar_t* hd = post ? L"Content-Type: application/json\r\nAccept: application/json\r\n" : L"";
    DWORD n = post ? (DWORD)post->size() : 0, code = 0, cb = sizeof code;
    if (!WinHttpSendRequest(r.h, hd, (DWORD)-1, post ? (void*)post->data() : nullptr, n, n, 0) || !WinHttpReceiveResponse(r.h, nullptr)) return false;
    WinHttpQueryHeaders(r.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &cb, nullptr);
    reply.clear();
    char buf[2048]; DWORD got;
    while (WinHttpReadData(r.h, buf, sizeof buf, &got) && got && reply.size() < 65536) reply.append(buf, got);
    return code == 200;
}
static bool NetBrightness(const NetLink& l, int set, int& pct) {
    std::string q = "{\"jsonrpc\":\"2.0\",\"id\":\"1\",\"method\":\"backlightControl\",\"params\":{\"AccessToken\":\"" + Utf8(l.token) + "\"";
    if (set >= 0) q += ",\"backlight\":" + std::to_string((set * kNetMax + 50) / 100);
    q += "}}";
    std::string a;
    if (!Http(l.ip, 1516, L"/", &q, 4000, a)) return false;
    std::string v = JsonGet(a, "backlight");
    if (v.empty() || !isdigit((unsigned char)v[0])) return false;
    pct = std::clamp(atoi(v.c_str()) * 100 / kNetMax, 0, 100);
    return true;
}
// Looks for a Samsung monitor among the devices this PC already knows on the local network. Only runs when connecting,
// or when a linked monitor stopped answering at its old address.
static bool FindOnNetwork(NetLink& l) {
    static bool wsa = [] { WSADATA d; return WSAStartup(MAKEWORD(2, 2), &d) == 0; }();
    if (!wsa) return false;
    MIB_IPNET_TABLE2* t = nullptr;
    if (GetIpNetTable2(AF_INET, &t) != NO_ERROR) return false;
    struct Try { SOCKET s; wstring ip; };
    vector<Try> tries;
    for (ULONG i = 0; i < t->NumEntries && tries.size() < 60; i++) {
        auto& e = t->Table[i];
        const BYTE* b = (const BYTE*)&e.Address.Ipv4.sin_addr;
        bool lan = b[0] == 10 || (b[0] == 172 && (b[1] & 0xF0) == 16) || (b[0] == 192 && b[1] == 168);
        if (!lan || b[3] == 255 || e.State == NlnsUnreachable || e.State == NlnsIncomplete || e.PhysicalAddressLength != 6) continue;
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) continue;
        u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
        sockaddr_in a = e.Address.Ipv4; a.sin_port = htons(8001);
        connect(s, (sockaddr*)&a, sizeof a);
        wchar_t ip[32]; InetNtopW(AF_INET, &a.sin_addr, ip, 32);
        tries.push_back({ s, ip });
    }
    FreeMibTable(t);
    Sleep(900);
    bool found = false;
    for (auto& x : tries) {
        fd_set w; FD_ZERO(&w); FD_SET(x.s, &w);
        timeval zero{};
        bool open = select(0, nullptr, &w, nullptr, &zero) == 1;
        closesocket(x.s);
        std::string a;
        if (found || !open || !Http(x.ip, 8001, L"/api/v2/", nullptr, 3000, a)) continue;
        std::string model = JsonGet(a, "modelName"), id = JsonGet(a, "duid");
        wstring wid(id.begin(), id.end());
        if (l.id.empty() ? model.rfind("LS", 0) == 0 || model.rfind("LC", 0) == 0 : wid == l.id) { l.ip = x.ip; l.id = wid; found = true; }   // LS/LC = Samsung monitors, not TVs
    }
    return found;
}

struct PairResult { wstring key; bool ok; wstring note; NetLink link; };
static DWORD WINAPI PairThread(void* p) {
    auto* r = (PairResult*)p;
    std::string a, q = "{\"jsonrpc\":\"2.0\",\"id\":\"1\",\"method\":\"createAccessToken\"}";
    if (!FindOnNetwork(r->link)) r->note = L"Couldn't find the monitor. Is it on the same network as this PC?";
    else {
        bool sent = Http(r->link.ip, 1516, L"/", &q, 60000, a);
        DWORD err = GetLastError();
        std::string tok = sent ? JsonGet(a, "AccessToken") : "";
        r->ok = !tok.empty();
        r->link.token.assign(tok.begin(), tok.end());
        if (!r->ok) r->note = a.empty() && err != ERROR_WINHTTP_TIMEOUT ? L"Found it, but IP Remote is off in the monitor's network settings." : L"The monitor didn't approve the request. Try again.";
    }
    if (!PostMessageW(g_main, WM_APP_PAIR, 0, (LPARAM)r)) delete r;
    return 0;
}

// ---------------------------------------------------------------- brightness worker (slow calls stay off the UI thread)

struct Job { wstring key; HMONITOR h; int set; unsigned gen; NetLink link; };   // set < 0 = read
struct PanelResult { wstring key; Hw hw; int pct; unsigned gen; wstring note; int ignored; };   // ignored = the value the monitor wouldn't take, or -1
static SRWLOCK g_jobLock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_jobCv = CONDITION_VARIABLE_INIT;
static vector<Job> g_jobs;
static unsigned g_gen = 0;

static bool DdcDo(HMONITOR h, int set, int& pct) {
    DWORD n = 0;
    if (!GetNumberOfPhysicalMonitorsFromHMONITOR(h, &n) || n != 1) return false;
    PHYSICAL_MONITOR pm{};
    if (!GetPhysicalMonitorsFromHMONITOR(h, 1, &pm)) return false;
    bool ok = false; DWORD lo = 0, cur = 0, hi = 0;
    for (int i = 0; i < 3 && !ok; i++) {
        if (i) Sleep(60);
        ok = GetMonitorBrightness(pm.hPhysicalMonitor, &lo, &cur, &hi) && hi > lo;
    }
    if (ok && set >= 0) {
        cur = lo + (hi - lo) * set / 100;
        Sleep(40);
        ok = SetMonitorBrightness(pm.hPhysicalMonitor, cur);
    }
    if (ok) pct = (int)((cur - lo) * 100 / (hi - lo));
    DestroyPhysicalMonitor(pm.hPhysicalMonitor);
    return ok;
}
static DWORD WINAPI WorkThread(void*) {
    for (;;) {
        AcquireSRWLockExclusive(&g_jobLock);
        while (g_jobs.empty()) SleepConditionVariableSRW(&g_jobCv, &g_jobLock, INFINITE, 0);
        Job j = g_jobs.front(); g_jobs.erase(g_jobs.begin());
        ReleaseSRWLockExclusive(&g_jobLock);
        int pct = 0; Hw hw = HwNo; wstring note;
        if (!j.link.token.empty()) {
            bool ok = NetBrightness(j.link, j.set, pct);
            if (!ok && j.set < 0) {
                wstring old = j.link.ip;
                if (FindOnNetwork(j.link) && j.link.ip != old) { ok = NetBrightness(j.link, j.set, pct); if (ok) SaveLink(j.key, j.link); }
                if (!ok) note = L"The monitor isn't answering. Check that IP Remote is on, or connect again.";
            }
            if (ok) hw = HwNet;
        } else if (DdcDo(j.h, j.set, pct)) hw = HwDdc;
        bool ignored = false;
        if (hw == HwDdc && j.set >= 0) {         // some monitors accept the command and then ignore it, notably in HDR
            Sleep(400);
            AcquireSRWLockShared(&g_jobLock); bool last = g_jobs.empty(); ReleaseSRWLockShared(&g_jobLock);
            int is = 0;
            ignored = last && DdcDo(j.h, -1, is) && abs(is - j.set) > 3;
            if (ignored) { pct = is; }
        }
        if (j.set < 0 || ignored) {
            auto* r = new PanelResult{ j.key, hw, pct, j.gen, note, ignored ? j.set : -1 };
            if (!PostMessageW(g_main, WM_APP_PANEL, 0, (LPARAM)r)) delete r;
        }
    }
}
static void PanelPost(const Mon& m, int set) {
    static bool started = false;
    if (!started) { started = true; if (HANDLE t = CreateThread(nullptr, 0, WorkThread, nullptr, 0, nullptr)) CloseHandle(t); }
    AcquireSRWLockExclusive(&g_jobLock);
    bool merged = false;
    for (auto& j : g_jobs) if (set >= 0 && j.set >= 0 && j.key == m.key) { j.set = set; merged = true; }   // only the latest slider position matters
    if (!merged) g_jobs.push_back({ m.key, m.h, set, g_gen, IsSamsung(m) ? LoadLink(m.key) : NetLink{} });
    ReleaseSRWLockExclusive(&g_jobLock);
    WakeConditionVariable(&g_jobCv);
}

// ---------------------------------------------------------------- "is it really in use?" checks (only run when about to dim)

static bool Cloaked(HWND w) {
    DWORD c = 0;
    return SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &c, sizeof c)) && c;
}
struct FsCtx { RECT rc; bool result; HWND w; };
static BOOL CALLBACK FsCb(HWND w, LPARAM lp) {
    auto& c = *(FsCtx*)lp;
    if (!IsWindowVisible(w) || IsIconic(w)) return TRUE;
    LONG ex = GetWindowLongW(w, GWL_EXSTYLE);
    if (ex & (WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) return TRUE;
    RECT r, x;
    if (!GetWindowRect(w, &r) || !IntersectRect(&x, &r, &c.rc)) return TRUE;
    LONGLONG area = (LONGLONG)(x.right - x.left) * (x.bottom - x.top), full = (LONGLONG)(c.rc.right - c.rc.left) * (c.rc.bottom - c.rc.top);
    if (area * 2 < full || Cloaked(w)) return TRUE;
    wchar_t cls[64] = L""; GetClassNameW(w, cls, 64);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW")) return FALSE;
    // The first big window on this monitor decides. A maximized window is not fullscreen even where there is no taskbar.
    LONG st = GetWindowLongW(w, GWL_STYLE);
    c.w = w;
    c.result = area == full && !(IsZoomed(w) && (st & WS_CAPTION) == WS_CAPTION);
    return FALSE;
}
static HWND FullscreenOn(const Mon& m) {
    FsCtx c{ m.rc, false, nullptr };
    EnumWindows(FsCb, (LPARAM)&c);
    return c.result ? c.w : nullptr;
}

// Something (a video player, browser, game) is asking Windows to keep the display on.
static bool DisplayRequired() {
    ULONG s = 0;
    return CallNtPowerInformation(SystemExecutionState, nullptr, 0, &s, sizeof s) == 0 && (s & ES_DISPLAY_REQUIRED);
}

static wstring ExeOf(DWORD pid) {
    wstring r;
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t b[MAX_PATH]; DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(p, 0, b, &n)) { CharLowerBuffW(b, n); r.assign(b, n); }
        CloseHandle(p);
    }
    return r;
}
template <class T> struct Com { T* p = nullptr; ~Com() { if (p) p->Release(); } T* operator->() { return p; } T** operator&() { return &p; } };

static std::set<wstring> ExesPlayingAudio() {
    std::set<wstring> out;
    Com<IMMDeviceEnumerator> en; Com<IMMDeviceCollection> col;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en.p)))) return out;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) return out;
    UINT nd = 0; col->GetCount(&nd);
    for (UINT i = 0; i < nd; i++) {
        Com<IMMDevice> d; Com<IAudioSessionManager2> mgr; Com<IAudioSessionEnumerator> se;
        if (FAILED(col->Item(i, &d)) || FAILED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&mgr)) || FAILED(mgr->GetSessionEnumerator(&se))) continue;
        int ns = 0; se->GetCount(&ns);
        for (int k = 0; k < ns; k++) {
            Com<IAudioSessionControl> s; Com<IAudioSessionControl2> s2; AudioSessionState st; DWORD pid = 0;
            if (FAILED(se->GetSession(k, &s)) || FAILED(s->GetState(&st)) || st != AudioSessionStateActive) continue;
            if (FAILED(s->QueryInterface(IID_PPV_ARGS(&s2.p))) || s2->IsSystemSoundsSession() == S_OK || FAILED(s2->GetProcessId(&pid)) || !pid) continue;
            wstring e = ExeOf(pid);
            if (!e.empty()) out.insert(e);
        }
    }
    return out;
}
struct PlayCtx { HMONITOR h; const std::set<wstring>* exes; HWND found; };
static BOOL CALLBACK PlayCb(HWND w, LPARAM lp) {
    auto& c = *(PlayCtx*)lp;
    if (!IsWindowVisible(w) || IsIconic(w) || MonitorFromWindow(w, MONITOR_DEFAULTTONULL) != c.h) return TRUE;
    RECT r; GetWindowRect(w, &r);
    if (r.right - r.left < 200 || r.bottom - r.top < 150 || Cloaked(w)) return TRUE;
    DWORD pid = 0; GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId() || !c.exes->count(ExeOf(pid))) return TRUE;
    c.found = w;
    return FALSE;
}
static HWND VideoOn(const Mon& m) {
    static std::set<wstring> exes; static ULONGLONG when = 0;
    ULONGLONG now = GetTickCount64();
    if (!when || now - when > 5000) { exes = ExesPlayingAudio(); when = now; }
    if (exes.empty()) return nullptr;
    PlayCtx c{ m.h, &exes, nullptr };
    EnumWindows(PlayCb, (LPARAM)&c);
    return c.found;
}

// Xbox-style pads don't count as input for Windows, so look at them while a fullscreen game seems idle.
static bool PadActive(ULONGLONG tick) {
    static ULONGLONG asked = 0; static bool answer = false;
    if (asked == tick) return answer;
    asked = tick; answer = false;
    typedef DWORD(WINAPI * Fn)(DWORD, XINPUT_STATE*);
    static Fn fn = [] { HMODULE d = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); return d ? (Fn)GetProcAddress(d, "XInputGetState") : nullptr; }();
    static DWORD packet[4]; static bool on[4]; static ULONGLONG scan = 0;
    if (!fn) return false;
    ULONGLONG now = GetTickCount64();
    bool full = !scan || now - scan > 10000, active = false;   // empty slots are slow to query, so only rescan them now and then
    if (full) scan = now;
    for (DWORD i = 0; i < 4; i++) {
        if (!on[i] && !full) continue;
        XINPUT_STATE s{}; bool ok = fn(i, &s) == ERROR_SUCCESS;
        if (ok && on[i] && s.dwPacketNumber != packet[i]) active = true;
        on[i] = ok; packet[i] = s.dwPacketNumber;
    }
    return answer = active;
}

// ---------------------------------------------------------------- overlay

static void SetTick();

static void DropOverlay(Mon& m) {
    if (m.ov) { DestroyWindow(m.ov); m.ov = nullptr; }
    m.alpha = 0; m.target = 0;
}
static void MakeSolid(Mon& m, bool solid) {   // a black screen swallows clicks and hides the cursor; a dimmed one lets everything through
    LONG ex = GetWindowLongW(m.ov, GWL_EXSTYLE), want = solid ? ex & ~WS_EX_TRANSPARENT : ex | WS_EX_TRANSPARENT;
    if (ex == want) return;
    SetWindowLongW(m.ov, GWL_EXSTYLE, want);
    POINT p;
    if (solid && GetCursorPos(&p) && PtInRect(&m.rc, p)) SetCursorPos(p.x, p.y);  // makes Windows re-ask for the cursor shape
}
static void ApplyAlpha(Mon& m) {
    if (!m.ov) {
        if (m.target == 0) return;
        m.ov = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kOverlayClass, L"",
            WS_POPUP, m.rc.left, m.rc.top, m.rc.right - m.rc.left, m.rc.bottom - m.rc.top, nullptr, nullptr, g_inst, nullptr);
        if (!m.ov) return;
        SetPropW(m.ov, L"NonRudeHWND", (HANDLE)1);                       // don't let the shell treat it as a fullscreen app
        SetWindowDisplayAffinity(m.ov, WDA_EXCLUDEFROMCAPTURE);         // keep it out of screenshots, recordings and streams
        SetLayeredWindowAttributes(m.ov, 0, 0, LWA_ALPHA);
        SetWindowPos(m.ov, HWND_TOPMOST, m.rc.left, m.rc.top, m.rc.right - m.rc.left, m.rc.bottom - m.rc.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    SetLayeredWindowAttributes(m.ov, 0, (BYTE)(m.alpha + 0.5), LWA_ALPHA);
}
static void Fade() {
    ULONGLONG now = GetTickCount64();
    double dt = (double)std::min<ULONGLONG>(now - g_lastFade, 50); g_lastFade = now;
    bool busy = false;
    for (auto& m : g_mons) {
        if (m.bar && m.barStyle == BarFade && m.barAlpha < 255) {
            m.barAlpha = std::min(255.0, m.barAlpha + dt * 255 / m.barFade);
            SetLayeredWindowAttributes(m.bar, 0, (BYTE)m.barAlpha, LWA_ALPHA);
            if (m.barAlpha < 255) busy = true;
        }
        if (m.alpha != m.target) {
            double step = dt * 255 / (m.target > m.alpha ? 600 : 120);
            m.alpha = m.target > m.alpha ? std::min<double>(m.target, m.alpha + step) : std::max<double>(m.target, m.alpha - step);
            ApplyAlpha(m);
            if (m.alpha != m.target) busy = true;
        }
        if (m.alpha == m.target && m.ov) {
            if (m.target == 0) DropOverlay(m);
            else MakeSolid(m, m.state == Black);
        }
    }
    if (!busy) KillTimer(g_main, T_FADE);
}

// ---- Taskbar. Windows can only auto-hide it on every display at once, so on chosen screens it gets a black cover instead
// (OLED pixels off), which takes the first mouse movement over it as the signal to disappear. Hiding the real taskbar on one
// screen was tried and dropped: Explorer undoes it at random and a crash could leave it hidden.
static HWND TaskbarOf(const Mon& m) {
    HWND t = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (t && MonitorFromWindow(t, MONITOR_DEFAULTTONULL) != m.h)
        for (t = nullptr; (t = FindWindowExW(nullptr, t, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr && MonitorFromWindow(t, MONITOR_DEFAULTTONULL) != m.h;) {}
    return t;
}
static bool TaskbarRect(const Mon& m, HWND t, RECT& r) {
    RECT w;
    return t && GetWindowRect(t, &w) && IntersectRect(&r, &w, &m.rc) && r.bottom - r.top >= 12 && r.right - r.left >= 12;
}
static void DropBar(Mon& m) { if (m.bar) { DestroyWindow(m.bar); m.bar = nullptr; } m.barAlpha = 0; }
static bool AutoHide() { APPBARDATA a{ sizeof a }; return SHAppBarMessage(ABM_GETSTATE, &a) & ABS_AUTOHIDE; }
static void SetAutoHide(bool on) {          // the same switch as in Windows Settings
    APPBARDATA a{ sizeof a };
    a.hWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
    a.lParam = on ? ABS_AUTOHIDE : ABS_ALWAYSONTOP;
    SHAppBarMessage(ABM_SETSTATE, &a);
}
static bool ShellInFront() {      // Start, search, the tray flyouts or the taskbar itself are in use
    HWND f = GetForegroundWindow();
    wchar_t c[64] = L"";
    if (!f || !GetClassNameW(f, c, 64)) return false;
    if (wcsstr(c, L"TrayWnd") || !wcscmp(c, L"XamlExplorerHostIslandWindow") || !wcscmp(c, L"TopLevelWindowForOverflowXamlIsland")) return true;
    if (wcscmp(c, L"Windows.UI.Core.CoreWindow")) return false;
    DWORD pid = 0; GetWindowThreadProcessId(f, &pid);
    wstring e = ExeOf(pid);
    return e.find(L"startmenuexperiencehost") != wstring::npos || e.find(L"searchhost") != wstring::npos || e.find(L"shellexperiencehost") != wstring::npos;
}
static void UpdateBar(Mon& m, const POINT* pt, ULONGLONG now) {
    RECT r; HWND t = m.barStyle && !Paused() ? TaskbarOf(m) : nullptr;
    if (!TaskbarRect(m, t, r) || !IsWindowVisible(t) || m.state == Black) { DropBar(m); return; }
    if ((pt && PtInRect(&r, *pt)) || ShellInFront()) m.barUsed = now;
    if (now - m.barUsed < m.barDelay * 1000ull || FullscreenOn(m)) { DropBar(m); return; }
    if (!m.bar) {
        m.bar = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kBarClass, L"", WS_POPUP, r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr, g_inst, nullptr);
        if (!m.bar) return;
        SetWindowDisplayAffinity(m.bar, WDA_EXCLUDEFROMCAPTURE);
        m.barAlpha = m.barStyle == BarFade ? 1 : 255;
        SetLayeredWindowAttributes(m.bar, 0, (BYTE)m.barAlpha, LWA_ALPHA);
    }
    SetWindowPos(m.bar, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_SHOWWINDOW);
}

// ---------------------------------------------------------------- tray

static void Tray(DWORD msg) {
    NOTIFYICONDATAW n{ sizeof n };
    n.hWnd = g_main; n.uID = 1; n.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
    n.uCallbackMessage = WM_APP_TRAY;
    static HICON icon = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    n.hIcon = icon;
    wstring names;
    for (auto& m : g_mons) if (m.mode) names += (names.empty() ? L"" : L", ") + m.name;
    wstring tip = Paused() ? L"LumaGuard Desktop: paused" : names.empty() ? L"LumaGuard Desktop: no screens set up" : L"LumaGuard Desktop: on for " + names;
    wcsncpy_s(n.szTip, tip.c_str(), _TRUNCATE);
    if (!Shell_NotifyIconW(msg, &n) && msg == NIM_MODIFY) Shell_NotifyIconW(NIM_ADD, &n);
}

// ---------------------------------------------------------------- core logic

static const wchar_t* StateName(State s) { return s == Lit ? L"lit" : s == Dim ? L"dimmed" : L"black"; }

static bool KeepLit(Mon& m, ULONGLONG now, ULONGLONG idle) {
    if (!m.keepLit) return false;
    auto because = [&](const wchar_t* what, HWND w) {
        DWORD pid = 0; GetWindowThreadProcessId(w, &pid);
        wstring e = ExeOf(pid), t = wstring(what) + e.substr(e.find_last_of(L'\\') + 1);
        if (t != m.why) { m.why = t; Log(L"%s: staying lit, %s", m.name.c_str(), t.c_str()); }
    };
    if (HWND w = FullscreenOn(m)) {
        because(L"fullscreen: ", w);
        if (PadActive(now)) g_lastInput = now;
        if (g_lastInput == now || DisplayRequired()) { m.lastActive = now; return true; }
        return idle < 30 * 60000ull;       // a game left on a static screen shouldn't be protected forever
    }
    if (!DisplayRequired()) return false;
    if (HWND w = VideoOn(m)) { because(L"video or audio playing in: ", w); m.lastActive = now; return true; }
    return false;
}

static void StartNight(const wchar_t* why) {
    if (g_night) return;
    Log(L"Good night (%s)", why);
    g_night = true; g_nightSince = GetTickCount64(); g_offAt = g_nightSince + 20000;
}
static void EndNight(const wchar_t* why) {
    if (!g_night) return;
    Log(L"Good morning (%s)", why);
    g_night = false; g_offAt = 0; g_lastInput = GetTickCount64();
    for (auto& m : g_mons) { m.lastActive = g_lastInput; m.manual = false; }
}

static void Tick() {
    static DWORD lastInput = 0; static POINT lastPt{ LONG_MIN, 0 }; static ULONGLONG lastMove = 0; static LONGLONG sig = 0;
    if (g_refreshPending) return;
    ULONGLONG now = GetTickCount64();

    // Safety net in case a display change message never arrived.
    LONGLONG s = GetSystemMetrics(SM_CMONITORS) + 31ll * GetSystemMetrics(SM_CXVIRTUALSCREEN) + 131071ll * GetSystemMetrics(SM_CYVIRTUALSCREEN)
        + 7919ll * GetSystemMetrics(SM_XVIRTUALSCREEN) + 104729ll * GetSystemMetrics(SM_YVIRTUALSCREEN);
    if (sig && s != sig) { sig = s; PostMessageW(g_main, WM_DISPLAYCHANGE, 0, 0); return; }
    sig = s;

    if (g_pauseUntil && now >= g_pauseUntil) {
        g_pauseUntil = 0;
        for (auto& m : g_mons) m.lastActive = now;
        Tray(NIM_MODIFY);
    }

    // Which monitor is the user actually on? Mouse movement counts for the monitor under the cursor,
    // everything else (typing, clicking, games that grab the mouse) for the monitor of the active window.
    POINT pt{}; bool havePt = GetCursorPos(&pt), moved = false;
    HMONITOR under = havePt ? MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST) : nullptr;
    if (havePt) {
        moved = lastPt.x != LONG_MIN && (pt.x != lastPt.x || pt.y != lastPt.y);
        if (moved) lastMove = now;
        lastPt = pt;
    }
    LASTINPUTINFO li{ sizeof li };
    HMONITOR used = nullptr;
    bool input = GetLastInputInfo(&li) && li.dwTime != lastInput;
    if (input) {
        g_lastInput = now;
        if (moved) used = under;
        else if (HWND fg = GetForegroundWindow(); fg && lastInput && fg != GetShellWindow()) used = MonitorFromWindow(fg, MONITOR_DEFAULTTONULL);
        lastInput = li.dwTime;
    }

    if (g_sleepAt && now >= g_sleepAt) { g_sleepAt = 0; StartNight(L"timer"); }
    if (g_night) {
        // A key, a click or a real mouse movement ends it; a bumped desk or the hotkey being released doesn't.
        if (now - g_nightSince < 2000) g_nightPt = pt;
        else if (havePt && input && (!moved || abs(pt.x - g_nightPt.x) + abs(pt.y - g_nightPt.y) > 80)) EndNight(L"input");
        else if (g_offAt && now >= g_offAt) {
            g_offAt = 0;
            bool all = true;                    // Windows can only power off every display together
            for (auto& m : g_mons) all &= m.night;
            if (all && !g_displaysOff) { Log(L"Good night: switching displays off"); PostMessageW(g_main, WM_SYSCOMMAND, SC_MONITORPOWER, 2); }
        }
    } else if (g_awayMin && !Paused()) {
        ULONGLONG away = now - g_lastInput, limit = g_awayMin * 60000ull;
        if (away + 60000 >= limit && PadActive(now)) g_lastInput = now;
        else if (away >= limit && (away >= std::max(limit, 60 * 60000ull) || !DisplayRequired())) StartNight(L"nobody at the PC");   // a playing video gets an hour
    }

    bool fade = false;
    for (auto& m : g_mons) {
        if (used && used == m.h) m.lastActive = now;
        ULONGLONG idle = now - m.lastActive;
        State want = Lit;
        if (g_night && m.night) want = Black;
        else if (m.manual) {
            // Moving the mouse away right after pressing the hotkey must not wake it; coming back must.
            if (!m.armed) m.armed = under != m.h || now - lastMove > 1000;
            else if (moved && under == m.h) { m.manual = false; m.lastActive = now; }
            if (m.manual) want = Black;
        } else if (m.mode && !Paused()) {
            if (idle >= m.idleMin * 60000ull) want = (State)m.mode;
            if (want != Lit && KeepLit(m, now, idle)) want = Lit;
        }
        int base = !m.hdr && m.soft < 100 && !FullscreenOn(m) ? 255 * (100 - m.soft) / 100 : 0;   // off in fullscreen so games keep their fast present path
        int target = want == Black ? 255 : want == Dim ? std::max(base, 255 * (100 - m.dimTo) / 100) : base;
        if (want != m.state) { Log(L"%s: %s -> %s%s", m.name.c_str(), StateName(m.state), StateName(want), m.manual ? L" (manual)" : g_night ? L" (good night)" : L""); m.state = want; m.why.clear(); }
        if (target != m.target) {
            m.target = target;
            if (m.ov && m.state != Black) MakeSolid(m, false);
        }
        UpdateBar(m, havePt ? &pt : nullptr, now);
        if (m.alpha != m.target || (m.bar && m.barStyle == BarFade && m.barAlpha < 255)) fade = true;
        if (m.alpha == m.target && m.ov) SetWindowPos(m.ov, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);  // stay above the taskbar
    }
    if (fade) { g_lastFade = GetTickCount64(); SetTimer(g_main, T_FADE, 15, nullptr); }
    SetTick();
}

static void SetTick() {
    UINT ms = 5000;
    for (auto& m : g_mons) {
        if (g_night) { ms = 250; break; }
        if (m.state != Lit) { ms = 100; break; }
        if (m.mode || m.barStyle || g_awayMin || g_sleepAt || m.soft < 100) ms = 1000;
    }
    if (ms == g_tickMs) return;
    g_tickMs = ms;
    SetCoalescableTimer(g_main, T_TICK, ms, nullptr, ms >= 1000 ? 250 : TIMERV_DEFAULT_COALESCING);
}

static void ToggleBlackout() {
    ULONGLONG now = GetTickCount64();
    bool any = false;
    for (auto& m : g_mons) any |= m.manual;
    for (auto& m : g_mons) {
        if (any) { m.manual = false; m.lastActive = now; }
        else if (m.mode == Black) { m.manual = true; m.armed = false; }
    }
    Tick();
}

static void BuildSettings();

static void OnDisplayChange() {
    // Windows drags windows from a vanished monitor onto the remaining one, so take misplaced overlays down right away.
    for (auto& m : g_mons) {
        DropBar(m);
        if (!m.ov) continue;
        MONITORINFOEXW mi{}; mi.cbSize = sizeof mi;
        if (!GetMonitorInfoW(m.h, &mi) || m.gdi != mi.szDevice || !EqualRect(&mi.rcMonitor, &m.rc)) DropOverlay(m);
    }
    g_refreshPending = true; g_refreshTries = 0;
    SetTimer(g_main, T_REFRESH, 700, nullptr);        // changes come in bursts, act once it settles
}

static void Refresh() {
    KillTimer(g_main, T_REFRESH);
    vector<Mon> now;
    bool ok = ReadLayout(now);
    if (!ok && ++g_refreshTries < 8) { SetTimer(g_main, T_REFRESH, 1000, nullptr); return; }
    ULONGLONG t = GetTickCount64();
    bool changed = now.size() != g_mons.size();
    for (auto& n : now) {
        n.lastActive = t;
        bool known = false;
        for (auto& o : g_mons) {
            if (o.key != n.key) continue;
            known = true;
            n.lastActive = o.lastActive; n.state = o.state; n.manual = o.manual && n.mode == Black; n.armed = o.armed;
            n.ov = o.ov; n.alpha = o.alpha; n.target = o.target; o.ov = nullptr;
            if (!EqualRect(&n.rc, &o.rc)) {
                changed = true;
                if (n.ov) SetWindowPos(n.ov, HWND_TOPMOST, n.rc.left, n.rc.top, n.rc.right - n.rc.left, n.rc.bottom - n.rc.top, SWP_NOACTIVATE);
            }
            n.note = o.note; n.why = o.why; n.pairing = o.pairing;
            if (n.name != o.name || n.hdr != o.hdr) changed = true;
        }
        if (!known) changed = true;
    }
    for (auto& o : g_mons) DropBar(o), DropOverlay(o);            // whatever wasn't carried over belongs to a monitor that is gone
    g_mons = std::move(now);
    g_refreshPending = false;
    g_gen++;
    if (changed) {
        Log(L"Displays: %d%s", (int)g_mons.size(), ok ? L"" : L" (Windows gave an incomplete answer)");
        for (auto& m : g_mons) Log(L"   %s [%s] %s %dx%d at %d,%d%s%s%s", m.name.c_str(), m.key.c_str(), m.gdi.c_str(), m.rc.right - m.rc.left, m.rc.bottom - m.rc.top,
            m.rc.left, m.rc.top, m.mode == Black ? L", black when unused" : m.mode == Dim ? L", dim when unused" : L"", m.hdr ? L", HDR" : L"", m.clone ? L", duplicated" : L"");
    }
    Tray(NIM_MODIFY);
    if (g_settings) BuildSettings();
    Tick();
    SetTick();
}

// ---------------------------------------------------------------- settings window

static bool g_dark; static HBRUSH g_bg; static HFONT g_font, g_bold, g_title;
static COLORREF g_text, g_sub, g_back;
static int g_dpi = 96;
static int S(int v) { return MulDiv(v, g_dpi, 96); }

static const int kIdle[] = { 1, 2, 3, 5, 10, 15, 20, 30, 60 };
static const int kTo[] = { 10, 20, 30, 40, 50, 60, 70 };
static const int kDelay[] = { 1, 2, 5, 10, 30, 60, 300 };
static const int kFade[] = { 250, 500, 1000, 2000, 5000 };
static bool g_advanced = false;
static const int kAway[] = { 0, 5, 10, 15, 20, 30, 45, 60, 120 };

static HWND Ctl(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, HFONT font = nullptr) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g_settings, (HMENU)(INT_PTR)id, g_inst, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)(font ? font : g_font), 0);
    if (g_dark) SetWindowTheme(c, !wcscmp(cls, WC_COMBOBOXW) ? L"DarkMode_CFD" : L"DarkMode_Explorer", nullptr);
    return c;
}
enum { SUBTEXT = 9000 };
static void Label(const wchar_t* t, int x, int y, int w, int h = 20, HFONT f = nullptr, int id = -1, DWORD st = 0) { Ctl(WC_STATICW, t, SS_NOPREFIX | st, x, y, w, h, id, f); }
// Themed checkboxes can't draw light text, so the caption is a clickable label next to the box.
static void Check(const wchar_t* t, bool on, int x, int y, int w, int id) {
    HWND c = Ctl(WC_BUTTONW, t, BS_AUTOCHECKBOX | WS_TABSTOP, x, y + 3, 14, 14, id);
    SendMessageW(c, BM_SETCHECK, on, 0);
    Label(t, x + 24, y + 1, w, 20, nullptr, id + 20000, SS_NOTIFY);
}
template <int N> static void Combo(const int (&vals)[N], int cur, const wchar_t* unit, int x, int y, int id, int w = 130) {
    HWND c = Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, x, y, w, 300, id);
    int best = 0;
    for (int i = 0; i < N; i++) {
        wstring t = unit ? std::to_wstring(vals[i]) + unit : !vals[i] ? L"Never" : vals[i] == 1 ? L"1 minute" : std::to_wstring(vals[i]) + L" minutes";
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)t.c_str());
        if (abs(vals[i] - cur) < abs(vals[best] - cur)) best = i;
    }
    SendMessageW(c, CB_SETCURSEL, best, 0);
}

static void Slider(const wchar_t* name, int value, bool on, const wstring& sub, int& y, int id, int subId) {
    const int X = 24;
    Label(name, X, y + 4, 92);
    HWND s = Ctl(TRACKBAR_CLASSW, name, TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, X + 92, y, 268, 28, id);
    SendMessageW(s, TBM_SETRANGE, FALSE, MAKELPARAM(0, 100));
    SendMessageW(s, TBM_SETPOS, TRUE, value);
    EnableWindow(s, on);
    Label(on ? (std::to_wstring(value) + L"%").c_str() : L"", X + 364, y + 4, 48, 20, nullptr, id + 1, SS_RIGHT);
    if (sub.empty()) { y += 42; return; }
    Label(sub.c_str(), X + 98, y + 27, 332, 20, nullptr, subId);
    y += 54;
}
enum Method { ByMonitor, ByHdr, ByOverlay };
static Method Best(const Mon& m) { return m.hw >= HwDdc && !(m.hdr && m.hdrLocked) ? ByMonitor : m.hdr ? ByHdr : ByOverlay; }

static void PanelRow(size_t i, int& y) {
    Mon& m = g_mons[i];
    int id = C_MON + 10 * (int)i, sub = SUBTEXT + 2 * (int)i;
    if (m.clone) { Slider(L"Brightness", 0, false, L"Not available while displays are duplicated", y, id + 1, sub); return; }
    if (m.hw == HwUnknown) { Slider(L"Brightness", 0, false, L"Checking the monitor...", y, id + 1, sub); return; }
    Method b = Best(m);
    Slider(L"Brightness", b == ByMonitor ? m.hwPct : b == ByHdr ? HdrLevel(m) : m.soft, true,
        b == ByMonitor ? L"Using the monitor's own brightness" : b == ByHdr ? L"Using Windows' HDR level, not in HDR games" : L"Using software dimming. Off in fullscreen.", y, id + 1, sub);
    if (b == ByMonitor && m.hdr) Slider(L"HDR desktop", HdrLevel(m), true, L"For normal apps. HDR games keep their own.", y, id + 3, sub + 1);
    if (m.hw == HwNo && IsSamsung(m)) {
        HWND c = Ctl(WC_BUTTONW, m.pairing ? L"Connecting..." : L"Connect to monitor", BS_PUSHBUTTON | WS_TABSTOP, 122, y, 160, 28, id + 5);
        EnableWindow(c, !m.pairing);
        wstring t = m.pairing ? L"When the monitor asks for permission, choose Allow." : !m.note.empty() ? m.note :
            L"For its real brightness. Turn on IP Remote in the monitor's network settings first.";
        Label(t.c_str(), 122, y + 33, 314, 42, nullptr, sub + 1);
        y += 78;
    }
}

static void BuildSettings() {
    HWND w = g_settings;
    SendMessageW(w, WM_SETREDRAW, FALSE, 0);
    while (HWND c = GetWindow(w, GW_CHILD)) DestroyWindow(c);
    for (HFONT* f : { &g_font, &g_bold, &g_title }) if (*f) DeleteObject(*f);
    auto mk = [](int px, int wt) { return CreateFontW(-S(px), 0, 0, 0, wt, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI"); };
    g_font = mk(14, FW_NORMAL); g_bold = mk(15, FW_SEMIBOLD); g_title = mk(15, FW_SEMIBOLD);

    const int W = 460, X = 24;
    int y = 18;
    size_t i = 0;
    for (size_t k = 0; k < g_mons.size(); k++) if (g_mons[k].key == g_shown) i = k;
    if (!g_mons.empty()) {
        bool all = true;
        for (auto& q : g_mons) all &= q.automatic;
        Check(L"Automatic for every screen (recommended)", all, X, y, 380, C_ALLAUTO); y += 36;
        Label(L"Screen", X, y + 4, 92, 20, g_bold);
        HWND pick = Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, X + 98, y, 314, 300, C_SCREEN);
        for (auto& q : g_mons) SendMessageW(pick, CB_ADDSTRING, 0, (LPARAM)(q.name + (q.primary ? L"  (main)" : L"")).c_str());
        SendMessageW(pick, CB_SETCURSEL, i, 0); y += 38;

        Mon& m = g_mons[i];
        int id = C_MON + 10 * (int)i;
        g_shown = m.key;
        Label(L"Mode", X, y + 4, 92);
        HWND mo = Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, X + 98, y, 190, 200, id + 503);
        for (auto t : { L"Automatic", L"Custom" }) SendMessageW(mo, CB_ADDSTRING, 0, (LPARAM)t);
        SendMessageW(mo, CB_SETCURSEL, !m.automatic, 0); y += 42;
        PanelRow(i, y); y += 4;
        if (m.automatic) {
            Check(L"This is an OLED", m.oled, X, y, 380, id + 504); y += 28;
            Label(m.oled ? L"Turns black after 5 minutes unused and fades the taskbar.\nStays on during fullscreen games and videos." :
                L"Dims to 30% after 5 minutes unused.\nStays on during fullscreen games and videos.", X, y, W - 2 * X, 42, nullptr, SUBTEXT + 103);
            y += 54;
        } else {
        Label(L"When unused", X, y + 4, 92);
        HWND c = Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, X + 98, y, 190, 200, id);
        for (auto t : { L"Leave it on", L"Dim it", L"Turn it black (for OLED)" }) SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)t);
        SendMessageW(c, CB_SETCURSEL, m.mode, 0);
        if (m.mode) Combo(kIdle, m.idleMin, nullptr, X + 298, y, id + 6, 114);
        y += 36;
        if (m.mode == Dim) { Label(L"Dim to", X, y + 4, 92); Combo(kTo, m.dimTo, L"%", X + 98, y, id + 7); y += 38; }
        Label(L"Taskbar", X, y + 4, 92);
        HWND b = Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, X + 98, y, 314, 200, id + 8);
        for (auto t : { L"Always show it", L"Fade to black when not in use", L"Go black at once when not in use" }) SendMessageW(b, CB_ADDSTRING, 0, (LPARAM)t);
        SendMessageW(b, CB_SETCURSEL, m.barStyle, 0); y += 38;
        Check(L"Show advanced options", g_advanced, X, y, 380, C_ADVANCED); y += 32;
        if (g_advanced) {
            if (m.barStyle) { Label(L"Hide taskbar after", X, y + 4, 200); Combo(kDelay, m.barDelay, L" seconds", X + 210, y, id + 501); y += 34; }
            if (m.barStyle == BarFade) { Label(L"Fade it over", X, y + 4, 200); Combo(kFade, m.barFade, L" ms", X + 210, y, id + 502); y += 34; }
            if (m.mode) { Check(L"Keep the screen on during fullscreen games and videos", m.keepLit, X, y, 380, id + 500); y += 28; }
            Check(L"Turn this screen off at Good night", m.night, X, y, 380, id + 9); y += 28;
        }
        y += 14;
        }
        if (m.hw == HwUnknown && !m.clone) PanelPost(m, -1);
    }
    if (g_mons.empty()) { Label(L"No displays found.", X, y, 300); y += 36; }

    bool nlOn; int kelvin;
    Label(L"Warm colours", X, y, W - 2 * X, 22, g_title); y += 28;
    if (NlGet(nlOn, kelvin)) {
        Check(L"Windows Night light (all screens)", nlOn, X, y, 260, C_NL);
        Ctl(WC_BUTTONW, L"Schedule...", BS_PUSHBUTTON | WS_TABSTOP, W - X - 110, y - 4, 110, 28, C_NLOPEN); y += 30;
        Slider(L"Warmth", (6500 - kelvin) * 100 / 5300, true, L"", y, C_NLK, 0);
    } else { Ctl(WC_BUTTONW, L"Open Windows Night light", BS_PUSHBUTTON | WS_TABSTOP, X, y, 200, 28, C_NLOPEN); y += 42; }

    Label(L"All screens", X, y, W - 2 * X, 22, g_title); y += 32;
    Label(L"Good night when PC is untouched for", X, y + 4, 240); Combo(kAway, g_awayMin, nullptr, X + 240, y, C_AWAY); y += 40;
    Check(L"Start with Windows", AutostartOn(), X, y, 380, C_AUTOSTART); y += 28;
    if (g_advanced && !g_mons.empty() && !g_mons[i].automatic) { Check(L"Auto-hide taskbars so windows can use the space", AutoHide(), X, y, 380, C_AUTOHIDE); y += 28; }
    y += 14;
    Ctl(WC_BUTTONW, L"Black out OLED", BS_PUSHBUTTON | WS_TABSTOP, X, y, 200, 32, C_BLACKNOW);
    Ctl(WC_BUTTONW, L"Good night (all off)", BS_PUSHBUTTON | WS_TABSTOP, X + 212, y, 200, 32, C_NIGHTNOW); y += 36;
    Label(g_hotkeyOk ? L"Ctrl+Alt+B" : L"Ctrl+Alt+B is taken", X, y, 200, 20, nullptr, SUBTEXT + 100, SS_CENTER);
    Label(g_nightKeyOk ? L"Ctrl+Alt+N" : L"Ctrl+Alt+N is taken", X + 212, y, 200, 20, nullptr, SUBTEXT + 101, SS_CENTER); y += 34;

    RECT r{ 0, 0, S(W), S(y) };
    AdjustWindowRectExForDpi(&r, GetWindowLongW(w, GWL_STYLE), FALSE, GetWindowLongW(w, GWL_EXSTYLE), g_dpi);
    SetWindowPos(w, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    SendMessageW(w, WM_SETREDRAW, TRUE, 0);
    RedrawWindow(w, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME);
}

static LRESULT CALLBACK SettingsProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CTLCOLORSTATIC: case WM_CTLCOLORBTN: {
        int id = GetDlgCtrlID((HWND)lp);
        SetTextColor((HDC)wp, id >= SUBTEXT && id < SUBTEXT + 200 ? g_sub : g_text);
        SetBkColor((HDC)wp, g_back);
        return (LRESULT)g_bg;
    }
    case WM_ERASEBKGND: { RECT r; GetClientRect(w, &r); FillRect((HDC)wp, &r, g_bg); return 1; }
    case WM_HSCROLL: {
        int id = GetDlgCtrlID((HWND)lp); size_t i = (id - C_MON) / 10;
        if (id == C_NLK) {
            int v = (int)SendMessageW((HWND)lp, TBM_GETPOS, 0, 0);
            SetDlgItemTextW(w, C_NLKVAL, (std::to_wstring(v) + L"%").c_str());
            if (LOWORD(wp) == TB_ENDTRACK) NlSetKelvin(6500 - v * 53);
            return 0;
        }
        if (id < C_MON || i >= g_mons.size()) return 0;
        Mon& m = g_mons[i];
        int v = (int)SendMessageW((HWND)lp, TBM_GETPOS, 0, 0);
        SetDlgItemTextW(w, id + 1, (std::to_wstring(v) + L"%").c_str());
        Method b = (id - C_MON) % 10 == 3 ? ByHdr : Best(m);
        if (b == ByHdr) SetHdrLevel(m, v, LOWORD(wp) == TB_ENDTRACK);
        else if (b == ByMonitor) { if (v != m.hwPct) { m.hwPct = v; PanelPost(m, v); } }
        else {
            m.soft = std::max(v, 20);
            Tick();
            if (LOWORD(wp) == TB_ENDTRACK) SaveMon(m);
        }
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (id >= 20000 && code == STN_CLICKED) { SendDlgItemMessageW(w, id - 20000, BM_CLICK, 0, 0); return 0; }
        if (code == CBN_SELCHANGE) {
            int s = (int)SendMessageW((HWND)lp, CB_GETCURSEL, 0, 0);
            size_t i = (size_t)(id - C_MON) % 500 / 10;
            if (s < 0) return 0;
            if (id == C_SCREEN) { if ((size_t)s < g_mons.size()) g_shown = g_mons[s].key; PostMessageW(w, WM_APP_REBUILD, 0, 0); return 0; }
            if (id == C_AWAY) g_awayMin = kAway[s];
            else if (id >= C_MON && i < g_mons.size()) {
                Mon& m = g_mons[i];
                int what = id - C_MON >= 500 ? 100 + (id - C_MON) % 10 : (id - C_MON) % 10;
                if (what == 8) { m.barStyle = s; m.barUsed = 0; PostMessageW(w, WM_APP_REBUILD, 0, 0); }
                else if (what == 103) { SetAutomatic(m, s == 0); PostMessageW(w, WM_APP_REBUILD, 0, 0); }
                else if (what == 101) m.barDelay = kDelay[s];
                else if (what == 102) m.barFade = kFade[s];
                else if (what == 6) m.idleMin = kIdle[s];
                else if (what == 7) m.dimTo = kTo[s];
                else { m.mode = s; m.manual = false; PostMessageW(w, WM_APP_REBUILD, 0, 0); }
                m.lastActive = GetTickCount64();
                SaveMon(m); Tray(NIM_MODIFY);
            }
            SaveGlobals(); Tick();
            return 0;
        }
        if (code != BN_CLICKED) return 0;
        bool on = SendDlgItemMessageW(w, id, BM_GETCHECK, 0, 0) == BST_CHECKED;
        if (id == C_AUTOSTART) SetAutostart(on);
        else if (id == C_ALLAUTO) { for (auto& m : g_mons) SetAutomatic(m, on); Tray(NIM_MODIFY); Tick(); PostMessageW(w, WM_APP_REBUILD, 0, 0); }
        else if (id == C_AUTOHIDE) SetAutoHide(on);
        else if (id == C_ADVANCED) { g_advanced = on; PostMessageW(w, WM_APP_REBUILD, 0, 0); }
        else if (id == C_NL) NlSetOn(on);
        else if (id == C_NLOPEN) ShellExecuteW(nullptr, L"open", L"ms-settings:nightlight", nullptr, nullptr, SW_SHOWNORMAL);
        else if (id == C_BLACKNOW) ToggleBlackout();
        else if (id == C_NIGHTNOW) { StartNight(L"button"); Tick(); }
        else if (id == IDCANCEL) DestroyWindow(w);
        else if (id >= C_MON && id < C_MON + 1000 && (size_t)(id - C_MON) % 500 / 10 < g_mons.size()) {
            Mon& m = g_mons[(id - C_MON) % 500 / 10];
            if ((id - C_MON) % 10 == 5) {
                m.pairing = true; m.note.clear();
                if (HANDLE t = CreateThread(nullptr, 0, PairThread, new PairResult{ m.key, false, L"", {} }, 0, nullptr)) CloseHandle(t);
                BuildSettings();
                return 0;
            }
            int what = id - C_MON >= 500 ? 10 + (id - C_MON) % 10 : (id - C_MON) % 10;
            if (what == 14) { m.oled = on; SaveMon(m); LoadMon(m); m.lastActive = GetTickCount64(); Tray(NIM_MODIFY); Tick(); PostMessageW(w, WM_APP_REBUILD, 0, 0); return 0; }
            if (what == 9) m.night = on; else if (what == 10) m.keepLit = on; else return 0;
            SaveMon(m); Tick();
        }
        return 0;
    }
    case WM_APP_REBUILD: BuildSettings(); return 0;     // posted, so a control isn't destroyed inside its own notification
    case WM_DPICHANGED: {
        g_dpi = HIWORD(wp);
        RECT* r = (RECT*)lp;
        SetWindowPos(w, nullptr, r->left, r->top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        BuildSettings();
        return 0;
    }
    case WM_DESTROY:
        g_settings = nullptr;
        for (auto& m : g_mons) m.hw = HwUnknown;
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static void ShowSettings() {
    if (g_settings) { ShowWindow(g_settings, SW_RESTORE); SetForegroundWindow(g_settings); return; }
    DWORD light = 1, cb = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &cb);
    g_dark = !light;
    g_back = g_dark ? RGB(24, 24, 24) : RGB(250, 250, 250); g_text = g_dark ? RGB(235, 235, 235) : RGB(25, 25, 25); g_sub = g_dark ? RGB(150, 150, 150) : RGB(105, 105, 105);
    if (g_bg) DeleteObject(g_bg);
    g_bg = CreateSolidBrush(g_back);

    POINT p; GetCursorPos(&p);
    MONITORINFO mi{ sizeof mi }; GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTOPRIMARY), &mi);
    g_settings = CreateWindowExW(WS_EX_CONTROLPARENT, kSettingsClass, kApp, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
        mi.rcWork.left + 50, mi.rcWork.top + 50, 400, 400, nullptr, nullptr, g_inst, nullptr);
    BOOL d = g_dark; DwmSetWindowAttribute(g_settings, DWMWA_USE_IMMERSIVE_DARK_MODE, &d, sizeof d);
    g_dpi = GetDpiForWindow(g_settings);
    BuildSettings();
    RECT r; GetWindowRect(g_settings, &r);
    int ww = r.right - r.left, hh = r.bottom - r.top;
    SetWindowPos(g_settings, nullptr, (mi.rcWork.left + mi.rcWork.right - ww) / 2, std::max<int>(mi.rcWork.top, (mi.rcWork.top + mi.rcWork.bottom - hh) / 2), 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    ShowWindow(g_settings, SW_SHOW);
    SetForegroundWindow(g_settings);
}

// ---------------------------------------------------------------- main window

static void TrayMenu() {
    bool any = false, haveOled = false;
    for (auto& m : g_mons) { any |= m.manual; haveOled |= m.mode == Black; }
    HMENU menu = CreatePopupMenu(), pause = CreatePopupMenu();
    AppendMenuW(menu, haveOled ? 0 : MF_GRAYED, M_BLACKOUT, any ? L"Bring OLED back\tCtrl+Alt+B" : L"Black out OLED now\tCtrl+Alt+B");
    AppendMenuW(menu, 0, M_NIGHT, L"Good night (all screens off)\tCtrl+Alt+N");
    if (g_sleepAt) AppendMenuW(menu, 0, M_INCANCEL, (L"Cancel timer (" + std::to_wstring((g_sleepAt - std::min(g_sleepAt, GetTickCount64())) / 60000 + 1) + L" min left)").c_str());
    else {
        HMENU in = CreatePopupMenu();
        AppendMenuW(in, 0, M_IN30, L"30 minutes"); AppendMenuW(in, 0, M_IN60, L"1 hour"); AppendMenuW(in, 0, M_IN120, L"2 hours");
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)in, L"Good night in");
    }
    if (Paused()) AppendMenuW(menu, 0, M_RESUME, L"Resume protection");
    else {
        AppendMenuW(pause, 0, M_PAUSE30, L"30 minutes"); AppendMenuW(pause, 0, M_PAUSE60, L"1 hour");
        AppendMenuW(pause, 0, M_PAUSE120, L"2 hours"); AppendMenuW(pause, 0, M_PAUSEINF, L"Until I resume");
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)pause, L"Pause protection");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, 0, M_SETTINGS, L"Settings");
    AppendMenuW(menu, 0, M_EXIT, L"Exit");
    SetMenuDefaultItem(menu, M_SETTINGS, FALSE);
    POINT p; GetCursorPos(&p);
    SetForegroundWindow(g_main);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, p.x, p.y, 0, g_main, nullptr);
    PostMessageW(g_main, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

static LRESULT CALLBACK OverlayProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SETCURSOR: SetCursor(nullptr); return TRUE;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_CLOSE: return 0;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_MOUSEWHEEL:
        for (auto& m : g_mons) if (m.ov == w) { m.manual = false; m.lastActive = GetTickCount64(); }
        PostMessageW(g_main, WM_TIMER, T_TICK, 0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static LRESULT CALLBACK BarProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) {
        for (auto& m : g_mons) if (m.bar == w) {
            m.barUsed = GetTickCount64(); DropBar(m);
            break;
        }
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static LRESULT CALLBACK MainProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_taskbarCreated && msg) { Tray(NIM_ADD); return 0; }
    switch (msg) {
    case WM_TIMER:
        if (wp == T_TICK) Tick(); else if (wp == T_FADE) Fade(); else if (wp == T_REFRESH) Refresh();
        return 0;
    case WM_DISPLAYCHANGE: OnDisplayChange(); return 0;
    case WM_DEVICECHANGE:                       // a monitor was plugged in or removed
        if (wp == DBT_DEVICEARRIVAL || wp == DBT_DEVICEREMOVECOMPLETE) { Log(L"Monitor %s", wp == DBT_DEVICEARRIVAL ? L"connected" : L"disconnected"); OnDisplayChange(); }
        return TRUE;
    case WM_POWERBROADCAST:
        if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) {   // time asleep isn't idle time
            g_lastInput = GetTickCount64();
            for (auto& m : g_mons) m.lastActive = GetTickCount64();
            OnDisplayChange();
        }
        if (wp == PBT_POWERSETTINGCHANGE && lp) {
            auto* b = (POWERBROADCAST_SETTING*)lp;
            if (b->PowerSetting == GUID_CONSOLE_DISPLAY_STATE && b->DataLength >= 4) {
                bool off = *(DWORD*)b->Data == 0;
                if (off != g_displaysOff) Log(off ? L"Displays are off" : L"Displays are on");
                g_displaysOff = off;
                if (!off && g_night) g_offAt = GetTickCount64() + 60000;    // something lit them up; if it wasn't the user, switch them off again
            }
        }
        return TRUE;
    case WM_APP_TEST_IDLE:
        for (auto& m : g_mons) m.lastActive -= std::min<ULONGLONG>(m.lastActive, wp);
        g_lastInput -= std::min<ULONGLONG>(g_lastInput, wp);
        Tick();
        return 0;
    case WM_HOTKEY:
        if (wp == HK_NIGHT) { StartNight(L"hotkey"); Tick(); } else ToggleBlackout();
        return 0;
    case WM_APP_SHOW: ShowSettings(); return 0;
    case WM_APP_PANEL: {
        auto* r = (PanelResult*)lp;
        for (auto& m : g_mons) {
            if (m.key != r->key || r->gen != g_gen) continue;
            m.hw = r->hw; m.hwPct = r->pct; m.note = r->note;
            if (r->ignored >= 0) {                      // fall back to the next best control and apply what was asked for
                Log(L"%s ignores its brightness control%s, falling back", m.name.c_str(), m.hdr ? L" while HDR is on" : L"");
                if (m.hdr) { m.hdrLocked = true; SetHdrLevel(m, r->ignored, true); }
                else { m.hw = HwNo; m.soft = std::max(r->ignored, 20); }
                SaveMon(m);
            } else if (m.hw >= HwDdc && m.soft < 100) { m.soft = 100; SaveMon(m); }
            if (g_settings) BuildSettings();
        }
        delete r;
        return 0;
    }
    case WM_APP_PAIR: {
        auto* r = (PairResult*)lp;
        if (r->ok) SaveLink(r->key, r->link);
        Log(L"Connect to monitor: %s", r->ok ? L"ok" : r->note.c_str());
        for (auto& m : g_mons) if (m.key == r->key) { m.pairing = false; m.note = r->note; if (r->ok) m.hw = HwUnknown; if (g_settings) BuildSettings(); }
        delete r;
        return 0;
    }
    case WM_APP_TRAY:
        if (lp == WM_LBUTTONUP) ShowSettings(); else if (lp == WM_RBUTTONUP) TrayMenu();
        return 0;
    case WM_COMMAND: {
        ULONGLONG now = GetTickCount64();
        switch (LOWORD(wp)) {
        case M_BLACKOUT: ToggleBlackout(); break;
        case M_NIGHT: StartNight(L"menu"); Tick(); break;
        case M_SETTINGS: ShowSettings(); break;
        case M_EXIT: DestroyWindow(w); break;
        case M_RESUME: g_pauseUntil = 0; for (auto& m : g_mons) m.lastActive = now; Tray(NIM_MODIFY); break;
        case M_IN30: g_sleepAt = now + 30 * 60000ull; SetTick(); break;
        case M_IN60: g_sleepAt = now + 60 * 60000ull; SetTick(); break;
        case M_IN120: g_sleepAt = now + 120 * 60000ull; SetTick(); break;
        case M_INCANCEL: g_sleepAt = 0; break;
        case M_PAUSE30: g_pauseUntil = now + 30 * 60000ull; Tray(NIM_MODIFY); break;
        case M_PAUSE60: g_pauseUntil = now + 60 * 60000ull; Tray(NIM_MODIFY); break;
        case M_PAUSE120: g_pauseUntil = now + 120 * 60000ull; Tray(NIM_MODIFY); break;
        case M_PAUSEINF: g_pauseUntil = ~0ull; Tray(NIM_MODIFY); break;
        }
        return 0;
    }
    case WM_DESTROY:
        for (auto& m : g_mons) DropBar(m), DropOverlay(m);
        Tray(NIM_DELETE);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    CreateMutexW(nullptr, FALSE, L"Local\\LumaGuardSingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND o = FindWindowW(kMainClass, nullptr);
        DWORD pid; if (o) { GetWindowThreadProcessId(o, &pid); AllowSetForegroundWindow(pid); PostMessageW(o, WM_APP_SHOW, 0, 0); }
        return 0;
    }
    g_inst = inst;
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_dir = exe; g_dir.resize(g_dir.find_last_of(L'\\') + 1);
    g_ini = g_dir + L"LumaGuard Desktop.ini"; g_logPath = g_dir + L"LumaGuard Desktop.log";
    bool firstRun = GetFileAttributesW(g_ini.c_str()) == INVALID_FILE_ATTRIBUTES;
    g_awayMin = IniInt(L"General", L"GoodNightAfterMinutes", 15);

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX ic{ sizeof ic, ICC_BAR_CLASSES | ICC_STANDARD_CLASSES }; InitCommonControlsEx(&ic);
    if (HMODULE ux = GetModuleHandleW(L"uxtheme.dll"))      // lets menus and combo boxes follow Windows' dark mode
        if (auto f = (int(WINAPI*)(int))GetProcAddress(ux, MAKEINTRESOURCEA(135))) f(1);

    WNDCLASSW c{}; c.hInstance = inst;
    c.lpfnWndProc = MainProc; c.lpszClassName = kMainClass; RegisterClassW(&c);
    c.lpfnWndProc = OverlayProc; c.lpszClassName = kOverlayClass; c.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH); RegisterClassW(&c);
    c.lpfnWndProc = BarProc; c.lpszClassName = kBarClass; c.hCursor = LoadCursorW(nullptr, IDC_ARROW); RegisterClassW(&c);
    c.lpfnWndProc = SettingsProc; c.lpszClassName = kSettingsClass; c.hbrBackground = nullptr; c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    c.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP)); RegisterClassW(&c);

    // A normal hidden top-level window: message-only windows don't receive WM_DISPLAYCHANGE.
    g_main = CreateWindowExW(WS_EX_TOOLWINDOW, kMainClass, kApp, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    if (!g_main) return 1;
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_hotkeyOk = RegisterHotKey(g_main, HK_BLACKOUT, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'B');
    g_nightKeyOk = RegisterHotKey(g_main, HK_NIGHT, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'N');
    g_lastInput = GetTickCount64();
    RegisterPowerSettingNotification(g_main, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    DEV_BROADCAST_DEVICEINTERFACE_W db{ sizeof db, DBT_DEVTYP_DEVICEINTERFACE };
    db.dbcc_classguid = { 0xe6f07b5f, 0xee97, 0x4a90, { 0xb0, 0x76, 0x33, 0xf5, 0x7b, 0xf4, 0xea, 0xa7 } };   // GUID_DEVINTERFACE_MONITOR
    RegisterDeviceNotificationW(g_main, &db, DEVICE_NOTIFY_WINDOW_HANDLE);
    Log(L"Started%s", g_hotkeyOk ? L"" : L" (Ctrl+Alt+B is taken by another app)");
    Tray(NIM_ADD);
    Refresh();
    if (firstRun) { SaveGlobals(); for (auto& m : g_mons) SaveMon(m); ShowSettings(); }
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (g_settings && IsDialogMessageW(g_settings, &m)) continue;
        TranslateMessage(&m); DispatchMessageW(&m);
    }
    return 0;
}
