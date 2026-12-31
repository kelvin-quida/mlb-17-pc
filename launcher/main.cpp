// MLB 17 PC Launcher
//
// Standalone Win32/GDI+ front-end for mlb17-run.exe (MLB The Show 17, CUSA06387).
// It never links against the runtime or bundles proprietary game files: it only
// validates the user's extracted PS4 game folder, configures environment variables
// and CLI arguments understood by mlb17-run.exe / bbgpu, and launches the process.
//
// Runtime contract (see ../tools/mlb17_run.c and bbgpu/shim/bbport_settings.cpp):
//   <game_dir>          extracted CUSA06387 folder containing eboot.bin
//   --user-dir <dir>    save data, caches, and diagnostics directory
//   --stage eboot       boot through eboot.bin
//   --window            open a Vulkan 1.3 window
//   --timeout-ms 0      run without timeout
//   --renderer          bbgpu (default) or native (built-in VideoCore)
//   --unlock-fps        unlock gameplay FPS (8192 Hz dt grid; menus/FMV at 60 FPS)
//   BB_PRESENT_MODE     Immediate when VSync is Off (default Mailbox)
//   BB_FULLSCREEN       1 or 0
//   BB_NEO_MODE         1 or 0 (Auto sets 1 only for native 1440p/4K with Upscaler Off)
//   BB_NEO_DISPLAY_HEIGHT 1080 | 1440 | 2160 (locks PS4 Pro internal display mode in eboot.bin)
//   BB_OUTPUT_RES       WxH (e.g. 1920x1080)
//   BB_WINDOW_SIZE      WxH (e.g. 1920x1080)
//   BB_UPSCALER         off | fsr3 | fsr4 | fsr4_lite | fsr1 | taa (unset = respect bbport.ini)
//   BB_UPSCALE_PRESET   0..4 (Native AA, Quality, Balanced, Performance, Ultra Performance)

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <algorithm>
using std::max;
using std::min;
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <gdiplus.h>

#include "fsr4_installer.h"

using namespace Gdiplus;

static const wchar_t* kLauncherVersion = L"1.1.1";
static const wchar_t* kTitleId = L"CUSA06387";

// ---------------------------------------------------------------------------
// Palette
// ---------------------------------------------------------------------------
static const Color cBg(255, 11, 13, 20);
static const Color cBar(255, 15, 18, 28);
static const Color cCard(255, 21, 25, 38);
static const Color cBorder(255, 36, 42, 62);
static const Color cField(255, 18, 21, 32);
static const Color cText(255, 243, 245, 249);
static const Color cMuted(255, 156, 165, 185);
static const Color cAccent(255, 59, 100, 246);
static const Color cAccentHi(255, 96, 140, 250);
static const Color cOk(255, 34, 197, 94);
static const Color cWarn(255, 251, 191, 36);
static const Color cFail(255, 248, 113, 113);
static const Color cBtn(255, 30, 35, 52);
static const Color cBtnHi(255, 40, 47, 70);

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
enum Level { L_OK, L_WARN, L_FAIL };
struct Check {
    Level level;
    std::wstring text;
};

enum HitId {
    ID_NONE = 0,
    ID_DIR,
    ID_OPEN_DATA,
    ID_VSYNC,
    ID_UNLOCK_FPS,
    ID_FULLSCREEN,
    ID_RES0,                 // ..ID_RES0+3
    ID_UP0 = ID_RES0 + 8,    // ..ID_UP0+6
    ID_PRESET0 = ID_UP0 + 8, // ..ID_PRESET0+4
    ID_NEO0 = ID_PRESET0 + 8,// ..ID_NEO0+2
    ID_LAUNCH = ID_NEO0 + 8,
    ID_LOG,
    ID_TAB_PLAY,
    ID_TAB_SET,
    ID_DL_FSR4_LITE,
    ID_DL_FSR4,
    ID_CANCEL_DL,
};

static const int kResCount = 4;
static const int kResW[kResCount] = {1280, 1920, 2560, 3840};
static const int kResH[kResCount] = {720, 1080, 1440, 2160};
static const wchar_t* kResLabel[kResCount] = {L"720p", L"1080p", L"1440p", L"4K"};
static const wchar_t* kResDesc[kResCount] = {L"1280\u00d7720", L"1920\u00d71080", L"2560\u00d71440", L"3840\u00d72160"};

static const int kUpscalerCount = 7;
static const wchar_t* kUpscalerKey[kUpscalerCount] = {L"auto", L"off", L"fsr3", L"fsr4", L"fsr4_lite", L"fsr1", L"taa"};
static const wchar_t* kUpscalerLabel[kUpscalerCount] = {L"Auto", L"Off", L"FSR 3.1", L"FSR 4", L"FSR 4 Lite", L"FSR 1", L"TAA"};

static const int kPresetCount = 5;
static const double kPresetScale[kPresetCount] = {1.0, 1.5, 1.7, 2.0, 3.0};
static const wchar_t* kPresetKey[kPresetCount] = {L"native", L"quality", L"balanced", L"performance", L"ultra"};
static const wchar_t* kPresetPill[kPresetCount] = {L"Native", L"Quality", L"Bal.", L"Perf.", L"Ultra"};

static const int kNeoCount = 3;
static const wchar_t* kNeoKey[kNeoCount] = {L"auto", L"0", L"1"};
static const wchar_t* kNeoLabel[kNeoCount] = {L"Auto", L"Off", L"On"};

struct Hit {
    RectF r;
    int id;
};

struct State {
    // persisted
    std::wstring gameDir;
    bool vsync = true;
    bool unlockFps = false;
    bool fullscreen = false;
    int neoModeIdx = 0;     // 0 = Auto, 1 = Off, 2 = On
    int resIdx = 1;         // 1920x1080 (output / window)
    int upscalerIdx = 0;    // auto (respects bbport.ini)
    int presetIdx = 1;      // 1 = Quality (0..4)

    // derived by Validate()
    std::wstring runtimeExe;
    std::wstring runtimeDir;
    std::wstring repoRoot;
    std::wstring userDataDir;
    std::wstring runtimeVersion;
    bool hasSdl3 = false;
    bool hasBbgpu = false;
    bool hasFsr4 = false;
    bool hasFsr4Lite = false;
    std::wstring resolvedFsr4Dir;
    std::wstring resolvedFsr4LiteDir;
    std::wstring normalizedGameDir;
    std::vector<Check> checks;
    bool ready = false;

    // FSR 4 on-demand installer
    bool installingFsr4 = false;
    int installTarget = 0; // 0 = none, 1 = lite, 2 = v07
    float installProgress = 0.0f;
    std::wstring installStatus;
    std::atomic<bool> installCancel{false};
    bool launchAfterInstall = false;
    std::mutex installMtx;

    // runtime
    bool running = false;
    DWORD startTick = 0;
    std::wstring message;
    Level messageLevel = L_OK;
    bool messageInSettings = false;
    bool haveLog = false;

    // ui
    std::vector<Hit> hits;
    int hover = ID_NONE;
    float scale = 1.0f;
    int tab = 0;
    HWND hwnd = nullptr;
} g;

static const int kW = 1040;
static const int kH = 660;
static const float kBar = 56.0f;
static const UINT WM_GAME_EXIT = WM_APP + 1;
static const UINT WM_FSR4_PROGRESS = WM_APP + 2;
static const UINT WM_FSR4_DONE = WM_APP + 3;

// ---------------------------------------------------------------------------
// Small file helpers
// ---------------------------------------------------------------------------
static bool FileExists(const std::wstring& p) {
    if (p.empty()) return false;
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static bool DirExists(const std::wstring& p) {
    if (p.empty()) return false;
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static std::wstring Join(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    wchar_t c = a.back();
    return (c == L'\\' || c == L'/') ? a + b : a + L"\\" + b;
}
static std::wstring DirOf(const std::wstring& p) {
    size_t i = p.find_last_of(L"\\/");
    return i == std::wstring::npos ? L"" : p.substr(0, i);
}
static std::wstring BaseOf(const std::wstring& p) {
    size_t i = p.find_last_of(L"\\/");
    return i == std::wstring::npos ? p : p.substr(i + 1);
}
static std::wstring TrimTrailingSlashes(std::wstring p) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}
static std::wstring Absolute(const std::wstring& p) {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(p.c_str(), (DWORD)_countof(buf), buf, nullptr);
    return (n && n < _countof(buf)) ? std::wstring(buf) : p;
}
static bool EqualsNoCase(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(), (int)b.size(), TRUE) == CSTR_EQUAL;
}
static std::wstring Lower(std::wstring s) {
    for (auto& ch : s) ch = (wchar_t)std::towlower(ch);
    return s;
}
static bool ReadBytes(const std::wstring& path, ULONGLONG offset, void* out, DWORD len, DWORD* got = nullptr) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)offset;
    DWORD n = 0;
    bool ok = SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && ReadFile(h, out, len, &n, nullptr);
    CloseHandle(h);
    if (got) *got = n;
    return ok;
}
static std::wstring FromUtf8(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring SysError(DWORD e) {
    wchar_t* buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, e, 0, (LPWSTR)&buf, 0, nullptr);
    std::wstring s = buf ? buf : L"Unknown error";
    if (buf) LocalFree(buf);
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n' || s.back() == L' ')) s.pop_back();
    return s + L" (error " + std::to_wstring(e) + L")";
}
static std::wstring SelfDir() {
    wchar_t self[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, self, (DWORD)_countof(self));
    if (n == 0 || n >= _countof(self)) return L"";
    return DirOf(self);
}

static std::wstring SettingsDir() {
    wchar_t buf[MAX_PATH];
    std::wstring base;
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, buf))) base = buf;
    std::wstring dir = Join(base, L"MLB17Launcher");
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}
static std::wstring SettingsFile() { return Join(SettingsDir(), L"launcher.ini"); }
static std::wstring LogFile() { return Join(SettingsDir(), L"last_run.log"); }

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------
static std::wstring IniGet(const wchar_t* key, const wchar_t* def = L"") {
    wchar_t buf[2048];
    GetPrivateProfileStringW(L"launcher", key, def, buf, _countof(buf), SettingsFile().c_str());
    return buf;
}
static void IniSet(const wchar_t* key, const std::wstring& v) {
    WritePrivateProfileStringW(L"launcher", key, v.c_str(), SettingsFile().c_str());
}
static bool PresetEditable() {
    return g.upscalerIdx == 2 || g.upscalerIdx == 3 || g.upscalerIdx == 4 || g.upscalerIdx == 5;
}

static bool IsTemporalFsr() {
    return g.upscalerIdx == 2 || g.upscalerIdx == 3 || g.upscalerIdx == 4;
}

static bool EffectiveNeoMode() {
    if (g.neoModeIdx == 1) return false;
    if (g.neoModeIdx == 2) return true;
    // Auto: enable PS4 Pro only for native 1440p/4K (Upscaler Off).
    // With upscaling active, PS4 Base (1080p) lets Option 2 reconstruct directly to
    // output resolution with native high-res UI and zero in-game setup or 4K VRAM pressure.
    return g.upscalerIdx == 1 && g.resIdx >= 2;
}

static void RenderDimsForCurrent(int& rw, int& rh) {
    double s = kPresetScale[g.presetIdx];
    rw = max(2, (int)std::llround(kResW[g.resIdx] / s / 2.0) * 2);
    rh = max(2, (int)std::llround(kResH[g.resIdx] / s / 2.0) * 2);
}

static int EffectiveNeoDisplayHeight() {
    if (!EffectiveNeoMode() || g.upscalerIdx == 0) return 0;
    if (PresetEditable()) {
        int rw = 0, rh = 0;
        RenderDimsForCurrent(rw, rh);
        if (rh <= 1080) return 1080;
        if (rh <= 1440) return 1440;
        return 2160;
    }
    if (kResH[g.resIdx] <= 1080) return 1080;
    if (kResH[g.resIdx] <= 1440) return 1440;
    return 2160;
}

static void BuildGraphicsSummary(std::wstring& headline, std::wstring& detail) {
    const bool neo = EffectiveNeoMode();
    const std::wstring outStr = std::to_wstring(kResW[g.resIdx]) + L"\u00d7" + std::to_wstring(kResH[g.resIdx]);
    if (g.upscalerIdx == 0) {
        headline = L"Output " + outStr;
        detail = neo ? L"PS4 Pro \u2022 uses saved upscaler settings"
                     : L"Uses saved upscaler settings";
    } else if (g.upscalerIdx == 1) {
        if (g.resIdx >= 2 && neo) {
            headline = L"Native " + outStr + L"  \u2022  PS4 Pro";
            detail = L"Full native resolution, no upscaling";
        } else {
            headline = L"Native " + outStr;
            detail = (g.resIdx >= 2) ? (L"1080p rendered, scaled to " + outStr)
                                     : L"Full native resolution, lowest VRAM";
        }
    } else if (g.upscalerIdx == 6) {
        headline = L"TAA Anti-Aliasing  \u2022  " + outStr;
        detail = neo ? L"PS4 Pro native temporal anti-aliasing"
                     : L"1080p native temporal anti-aliasing";
    } else {
        int rw = 0, rh = 0;
        RenderDimsForCurrent(rw, rh);
        std::wstring rStr = std::to_wstring(rw) + L"\u00d7" + std::to_wstring(rh);
        int neoH = EffectiveNeoDisplayHeight();
        bool nativeHighUi = (IsTemporalFsr() && !neo && g.resIdx >= 2) ||
                            (IsTemporalFsr() && neo && neoH > 0 && kResH[g.resIdx] > neoH);
        headline = L"3D: " + rStr + L" \u2192 " + kUpscalerLabel[g.upscalerIdx] + L" \u2192 " + outStr +
                   (nativeHighUi ? (L"  \u2022  Native " + std::wstring(kResLabel[g.resIdx]) + L" UI") : L"");
        if (g.upscalerIdx == 3 || g.upscalerIdx == 4) {
            detail = nativeHighUi ? L"AI HDR upscale + native high-res UI"
                                  : L"AI HDR temporal reconstruction";
        } else if (nativeHighUi) {
            detail = (rw == 1920 && rh == 1080)
                         ? L"HDR temporal upscale + native high-res UI (optimal)"
                         : L"HDR temporal upscale + native high-res UI";
        } else if (g.upscalerIdx == 5) {
            detail = L"Fast spatial upscaling";
        } else {
            detail = L"HDR temporal reconstruction";
        }
    }
}

static void LoadSettings() {
    g.gameDir = IniGet(L"game_dir");
    g.vsync = IniGet(L"vsync", L"1") != L"0";
    g.unlockFps = IniGet(L"unlock_fps", L"0") == L"1";
    g.fullscreen = IniGet(L"fullscreen", L"0") == L"1";

    std::wstring neo = Lower(IniGet(L"neo_mode", L"auto"));
    if (neo == L"0" || neo == L"off") g.neoModeIdx = 1;
    else if (neo == L"1" || neo == L"on") g.neoModeIdx = 2;
    else g.neoModeIdx = 0;

    std::wstring res = IniGet(L"resolution", L"1920x1080");
    g.resIdx = 1;
    for (int i = 0; i < kResCount; i++) {
        std::wstring wh = std::to_wstring(kResW[i]) + L"x" + std::to_wstring(kResH[i]);
        if (EqualsNoCase(res, wh) || EqualsNoCase(res, kResLabel[i])) {
            g.resIdx = i;
            break;
        }
    }

    std::wstring up = Lower(IniGet(L"upscaler", L"auto"));
    g.upscalerIdx = 0;
    for (int i = 0; i < kUpscalerCount; i++) {
        if (up == kUpscalerKey[i]) {
            g.upscalerIdx = i;
            break;
        }
    }

    std::wstring preset = Lower(IniGet(L"preset", L"quality"));
    g.presetIdx = 1;
    for (int i = 0; i < kPresetCount; i++) {
        if (preset == kPresetKey[i] || preset == std::to_wstring(i)) {
            g.presetIdx = i;
            break;
        }
    }
    g.haveLog = FileExists(LogFile());
}
static void SaveSettings() {
    IniSet(L"game_dir", g.gameDir);
    IniSet(L"vsync", g.vsync ? L"1" : L"0");
    IniSet(L"unlock_fps", g.unlockFps ? L"1" : L"0");
    IniSet(L"fullscreen", g.fullscreen ? L"1" : L"0");
    IniSet(L"neo_mode", kNeoKey[g.neoModeIdx]);
    IniSet(L"resolution", std::to_wstring(kResW[g.resIdx]) + L"x" + std::to_wstring(kResH[g.resIdx]));
    IniSet(L"upscaler", kUpscalerKey[g.upscalerIdx]);
    IniSet(L"preset", kPresetKey[g.presetIdx]);
}

// ---------------------------------------------------------------------------
// Runtime discovery
// ---------------------------------------------------------------------------
static std::wstring ExtractVersionFromReleaseNotes(const std::wstring& path) {
    char buf[512] = {};
    DWORD n = 0;
    if (!FileExists(path) || !ReadBytes(path, 0, buf, sizeof(buf) - 1, &n) || n == 0) return L"";
    std::string line(buf, n);
    size_t nl = line.find('\n');
    if (nl != std::string::npos) line.resize(nl);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    // Search for vX.Y.Z or X.Y.Z token in the first heading.
    for (size_t i = 0; i < line.size(); i++) {
        char ch = line[i];
        size_t start = i;
        if ((ch == 'v' || ch == 'V') && i + 1 < line.size() && std::isdigit((unsigned char)line[i + 1])) {
            start = i + 1;
        } else if (!std::isdigit((unsigned char)ch)) {
            continue;
        }
        size_t j = start;
        int dots = 0;
        while (j < line.size() && (std::isdigit((unsigned char)line[j]) || line[j] == '.')) {
            if (line[j] == '.') dots++;
            j++;
        }
        if (dots >= 2 && j > start && line[j - 1] != '.') {
            return FromUtf8(line.substr(start, j - start));
        }
    }
    return L"";
}

static std::wstring ExtractVersionFromCMake(const std::wstring& path) {
    char buf[1024] = {};
    DWORD n = 0;
    if (!FileExists(path) || !ReadBytes(path, 0, buf, sizeof(buf) - 1, &n) || n == 0) return L"";
    std::string text(buf, n);
    const std::string needle = "project(mlb17_compat VERSION ";
    size_t pos = text.find(needle);
    if (pos == std::string::npos) return L"";
    pos += needle.size();
    size_t end = pos;
    while (end < text.size() && (std::isdigit((unsigned char)text[end]) || text[end] == '.')) end++;
    if (end > pos) return FromUtf8(text.substr(pos, end - pos));
    return L"";
}

static void FindRuntime() {
    std::wstring dir = SelfDir();
    std::wstring parent1 = DirOf(dir);
    std::wstring parent2 = DirOf(parent1);
    const std::wstring cands[] = {
        dir,
        Join(dir, L"build\\windows-prod"),
        Join(dir, L"build\\windows-diag"),
        Join(parent1, L"build\\windows-prod"),
        Join(parent1, L"build\\windows-diag"),
        Join(parent2, L"build\\windows-prod"),
        Join(parent2, L"build\\windows-diag"),
        parent1,
    };

    g.runtimeExe.clear();
    g.runtimeDir.clear();
    g.repoRoot.clear();
    g.userDataDir.clear();
    g.runtimeVersion.clear();
    g.hasSdl3 = false;
    g.hasBbgpu = false;

    for (const auto& cand : cands) {
        if (cand.empty()) continue;
        std::wstring exe = Join(cand, L"mlb17-run.exe");
        if (FileExists(exe)) {
            g.runtimeExe = Absolute(exe);
            g.runtimeDir = DirOf(g.runtimeExe);
            break;
        }
    }

    if (g.runtimeDir.empty()) return;

    std::wstring base = BaseOf(g.runtimeDir);
    std::wstring buildDir = DirOf(g.runtimeDir);
    if ((EqualsNoCase(base, L"windows-prod") || EqualsNoCase(base, L"windows-diag")) &&
        EqualsNoCase(BaseOf(buildDir), L"build")) {
        g.repoRoot = DirOf(buildDir);
    }

    if (!g.repoRoot.empty()) {
        g.userDataDir = Join(g.repoRoot, L"mlb17_userdata");
    } else {
        g.userDataDir = Join(g.runtimeDir, L"mlb17_userdata");
    }

    g.hasSdl3 = FileExists(Join(g.runtimeDir, L"SDL3.dll"));
    g.hasBbgpu = FileExists(Join(g.runtimeDir, L"bbgpu\\bbgpu.dll")) ||
                 FileExists(Join(g.runtimeDir, L"bbgpu.dll")) ||
                 (!g.repoRoot.empty() && FileExists(Join(g.repoRoot, L"build\\bbgpu\\runtime\\bbgpu.dll")));

    g.runtimeVersion = ExtractVersionFromReleaseNotes(Join(g.runtimeDir, L"RELEASE_NOTES.md"));
    if (g.runtimeVersion.empty() && !g.repoRoot.empty()) {
        g.runtimeVersion = ExtractVersionFromCMake(Join(g.repoRoot, L"CMakeLists.txt"));
    }
}

// ---------------------------------------------------------------------------
// Hero artwork (external override -> embedded RCDATA 101 -> game pic -> fallback)
// ---------------------------------------------------------------------------
static Bitmap* g_bgSrc = nullptr;
static Bitmap* g_bgCache = nullptr;
static IStream* g_bgStream = nullptr;
static std::wstring g_bgPath;
static int g_bgW = 0;
static int g_bgH = 0;

static void FreeBackground() {
    delete g_bgCache;
    g_bgCache = nullptr;
    delete g_bgSrc;
    g_bgSrc = nullptr;
    if (g_bgStream) {
        g_bgStream->Release();
        g_bgStream = nullptr;
    }
    g_bgW = 0;
    g_bgH = 0;
}

static bool LoadEmbeddedBackground() {
    HRSRC rs = FindResourceW(nullptr, MAKEINTRESOURCEW(101), RT_RCDATA);
    if (!rs) return false;
    HGLOBAL res = LoadResource(nullptr, rs);
    DWORD sz = SizeofResource(nullptr, rs);
    const void* data = res ? LockResource(res) : nullptr;
    if (!data || !sz) return false;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, sz);
    if (!mem) return false;
    void* dst = GlobalLock(mem);
    if (!dst) {
        GlobalFree(mem);
        return false;
    }
    memcpy(dst, data, sz);
    GlobalUnlock(mem);
    IStream* st = nullptr;
    if (FAILED(CreateStreamOnHGlobal(mem, TRUE, &st))) {
        GlobalFree(mem);
        return false;
    }
    Bitmap* bmp = Bitmap::FromStream(st);
    if (bmp && bmp->GetLastStatus() == Ok) {
        g_bgStream = st;
        g_bgSrc = bmp;
        return true;
    }
    delete bmp;
    st->Release();
    return false;
}

static void RefreshBackground() {
    std::wstring winner;
    std::wstring self = SelfDir();
    if (!self.empty()) {
        std::wstring extJpg = Join(self, L"assets\\background.jpg");
        std::wstring extPng = Join(self, L"assets\\background.png");
        if (FileExists(extJpg)) winner = Absolute(extJpg);
        else if (FileExists(extPng)) winner = Absolute(extPng);
    }

    if (winner.empty() && FindResourceW(nullptr, MAKEINTRESOURCEW(101), RT_RCDATA)) {
        winner = L":embedded:";
    }

    if (winner.empty() && !g.normalizedGameDir.empty()) {
        std::wstring pic0 = Join(g.normalizedGameDir, L"sce_sys\\pic0.png");
        std::wstring pic1 = Join(g.normalizedGameDir, L"sce_sys\\pic1.png");
        if (FileExists(pic0)) winner = Absolute(pic0);
        else if (FileExists(pic1)) winner = Absolute(pic1);
    }

    if (EqualsNoCase(winner, g_bgPath)) return;

    FreeBackground();
    g_bgPath = winner;

    if (winner == L":embedded:") {
        LoadEmbeddedBackground();
    } else if (!winner.empty()) {
        Bitmap* bmp = Bitmap::FromFile(winner.c_str());
        if (bmp && bmp->GetLastStatus() == Ok) {
            g_bgSrc = bmp;
        } else {
            delete bmp;
        }
    }
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------
static std::wstring NormalizeGameDir(std::wstring p) {
    p = TrimTrailingSlashes(p);
    if (FileExists(Join(p, L"eboot.bin"))) return p;
    std::wstring base = BaseOf(p);
    if (EqualsNoCase(base, L"sce_sys") || EqualsNoCase(base, L"sce_module") || EqualsNoCase(base, L"PS4")) {
        std::wstring parent = DirOf(p);
        if (FileExists(Join(parent, L"eboot.bin"))) return parent;
    }
    return p;
}

static bool FileContains(const std::wstring& path, const char* needle) {
    std::vector<char> buf(256 * 1024);
    DWORD n = 0;
    if (!ReadBytes(path, 0, buf.data(), (DWORD)buf.size(), &n)) return false;
    std::string text(buf.data(), n);
    return text.find(needle) != std::string::npos;
}

// Accepts plain ELF64 (0x7F 'E' 'L' 'F') or PS4 FSELF (0x4F 0x15 0x3D 0x1D).
static bool IsValidPs4Eboot(const std::wstring& path) {
    unsigned char h[4] = {};
    DWORD n = 0;
    if (!ReadBytes(path, 0, h, sizeof(h), &n) || n < 4) return false;
    bool isElf = (h[0] == 0x7F && h[1] == 'E' && h[2] == 'L' && h[3] == 'F');
    bool isFself = (h[0] == 0x4F && h[1] == 0x15 && h[2] == 0x3D && h[3] == 0x1D);
    return isElf || isFself;
}

static std::wstring Fsr4InstallDir() { return Join(SettingsDir(), L"fsr4_shaders"); }
static std::wstring Fsr4LiteInstallDir() { return Join(SettingsDir(), L"fsr4_lite_shaders"); }

static std::wstring ResolveFsr4Dir() {
    std::vector<std::wstring> cands;
    if (!g.runtimeDir.empty()) {
        cands.push_back(Join(g.runtimeDir, L"bbgpu\\fsr4_shaders"));
        cands.push_back(Join(g.runtimeDir, L"fsr4_shaders"));
    }
    if (!g.userDataDir.empty()) {
        cands.push_back(Join(g.userDataDir, L"fsr4_shaders"));
    }
    cands.push_back(Fsr4InstallDir());
    for (const auto& c : cands) {
        if (fsr4::IsFsr4Installed(c)) return Absolute(c);
    }
    return L"";
}

static std::wstring ResolveFsr4LiteDir() {
    std::vector<std::wstring> cands;
    if (!g.runtimeDir.empty()) {
        cands.push_back(Join(g.runtimeDir, L"bbgpu\\fsr4_lite_shaders"));
        cands.push_back(Join(g.runtimeDir, L"fsr4_lite_shaders"));
    }
    if (!g.userDataDir.empty()) {
        cands.push_back(Join(g.userDataDir, L"fsr4_lite_shaders"));
    }
    cands.push_back(Fsr4LiteInstallDir());
    for (const auto& c : cands) {
        if (fsr4::IsFsr4LiteInstalled(c)) return Absolute(c);
    }
    return L"";
}

static bool UpscalerAvailable(int idx) {
    if (idx == 3) return g.hasFsr4;
    if (idx == 4) return g.hasFsr4Lite;
    return true;
}

static void RefreshFsr4Status() {
    g.resolvedFsr4Dir = ResolveFsr4Dir();
    g.resolvedFsr4LiteDir = ResolveFsr4LiteDir();
    g.hasFsr4 = !g.resolvedFsr4Dir.empty();
    g.hasFsr4Lite = !g.resolvedFsr4LiteDir.empty();
    if (!UpscalerAvailable(g.upscalerIdx)) {
        g.upscalerIdx = 2; // fall back to FSR 3.1 in memory without clobbering launcher.ini
    }
}

static void Validate() {
    g.checks.clear();
    g.normalizedGameDir.clear();
    auto add = [](Level lv, std::wstring text) { g.checks.push_back({lv, std::move(text)}); };

    FindRuntime();
    RefreshFsr4Status();
    if (g.runtimeExe.empty()) {
        add(L_FAIL, L"mlb17-run.exe not found. Place the launcher next to it.");
    } else {
        add(L_OK, L"Runtime found: " + BaseOf(g.runtimeExe));
        if (!g.hasSdl3) {
            add(L_FAIL, L"SDL3.dll not found next to mlb17-run.exe.");
        }
    }

    if (g.hasBbgpu) {
        add(L_OK, L"Renderer: bbgpu (Vulkan 1.3)");
    } else {
        add(L_WARN, L"bbgpu.dll not found \u2014 runtime will fall back to Native renderer.");
    }

    if (g.gameDir.empty()) {
        add(L_FAIL, L"No game folder selected. Choose your extracted CUSA06387 folder.");
    } else if (!DirExists(g.gameDir)) {
        add(L_FAIL, L"Path no longer exists: " + g.gameDir);
    } else {
        g.normalizedGameDir = NormalizeGameDir(g.gameDir);
        std::wstring eboot = Join(g.normalizedGameDir, L"eboot.bin");
        if (!FileExists(eboot)) {
            add(L_FAIL, L"eboot.bin not found. Select your extracted CUSA06387 folder.");
        } else if (!IsValidPs4Eboot(eboot)) {
            add(L_FAIL, L"eboot.bin is not a valid PS4 FSELF or ELF executable.");
        } else {
            add(L_OK, L"Game folder & eboot.bin verified.");
        }

        std::wstring sfo = Join(g.normalizedGameDir, L"sce_sys\\param.sfo");
        if (!FileExists(sfo)) {
            add(L_WARN, L"sce_sys\\param.sfo not found (optional check skipped).");
        } else if (!FileContains(sfo, "CUSA06387")) {
            add(L_FAIL, L"sce_sys\\param.sfo is not MLB 17 (expected CUSA06387).");
        } else {
            add(L_OK, L"param.sfo matches MLB The Show 17 (CUSA06387).");
        }

        std::vector<std::wstring> missingMods;
        if (!FileExists(Join(g.normalizedGameDir, L"sce_module\\libc.prx"))) missingMods.push_back(L"libc.prx");
        if (!FileExists(Join(g.normalizedGameDir, L"sce_module\\libSceFios2.prx"))) missingMods.push_back(L"libSceFios2.prx");
        if (!FileExists(Join(g.normalizedGameDir, L"PS4\\ffmpeg.prx"))) missingMods.push_back(L"ffmpeg.prx");
        if (missingMods.empty()) {
            add(L_OK, L"Required modules present (libc, libSceFios2, ffmpeg).");
        } else {
            std::wstring list;
            for (size_t i = 0; i < missingMods.size(); i++) {
                if (i > 0) list += L", ";
                list += missingMods[i];
            }
            add(L_FAIL, L"Missing required module(s): " + list);
        }
    }

    g.ready = true;
    for (const auto& ck : g.checks) {
        if (ck.level == L_FAIL) {
            g.ready = false;
            break;
        }
    }

    RefreshBackground();
}

// ---------------------------------------------------------------------------
// Native folder dialog
// ---------------------------------------------------------------------------
static bool PickFolder(HWND owner, const wchar_t* title, std::wstring& out) {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return false;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    opts |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_PICKFOLDERS;
    dlg->SetOptions(opts);
    dlg->SetTitle(title);
    bool ok = false;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                out = p;
                CoTaskMemFree(p);
                ok = true;
            }
            item->Release();
        }
    }
    dlg->Release();
    return ok;
}

static void SetGameDir(const std::wstring& p) {
    g.gameDir = NormalizeGameDir(p);
    g.message.clear();
    SaveSettings();
    Validate();
}

// ---------------------------------------------------------------------------
// Launching
// ---------------------------------------------------------------------------
static std::wstring ReadLogTail() {
    HANDLE h = CreateFileW(LogFile().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return L"";
    LARGE_INTEGER sz;
    GetFileSizeEx(h, &sz);
    LONGLONG want = min<LONGLONG>(sz.QuadPart, 4096);
    LARGE_INTEGER pos;
    pos.QuadPart = sz.QuadPart - want;
    SetFilePointerEx(h, pos, nullptr, FILE_BEGIN);
    std::string buf((size_t)want, 0);
    DWORD n = 0;
    ReadFile(h, &buf[0], (DWORD)want, &n, nullptr);
    CloseHandle(h);
    buf.resize(n);

    std::vector<std::string> lines;
    size_t start = 0;
    while (start < buf.size()) {
        size_t end = buf.find('\n', start);
        if (end == std::string::npos) end = buf.size();
        std::string line = buf.substr(start, end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) lines.push_back(std::move(line));
        start = end + 1;
    }
    std::wstring out;
    size_t from = lines.size() > 2 ? lines.size() - 2 : 0;
    for (size_t i = from; i < lines.size(); i++) {
        out += (out.empty() ? L"" : L"\n") + FromUtf8(lines[i].substr(0, 160));
    }
    return out;
}

static DWORD WINAPI WaitThread(LPVOID p) {
    HANDLE proc = (HANDLE)p;
    WaitForSingleObject(proc, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(proc, &code);
    CloseHandle(proc);
    PostMessageW(g.hwnd, WM_GAME_EXIT, (WPARAM)code, 0);
    return 0;
}

static void SetMessage(Level lv, const std::wstring& msg, bool inSettings = false) {
    g.messageInSettings = inSettings;
    g.messageLevel = lv;
    g.message = msg;
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

static std::wstring QuoteArg(std::wstring a) {
    if (!a.empty() && a.back() == L'\\') a.push_back(L'\\');
    return L"\"" + a + L"\"";
}

static void EnsureDirTree(const std::wstring& dir) {
    if (dir.empty() || DirExists(dir)) return;
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
}

struct Fsr4DonePayload {
    bool ok = false;
    int target = 0;
    std::wstring error;
};

static void StartFsr4Install(int target, bool launchAfter) {
    if (g.installingFsr4) return;
    g.installingFsr4 = true;
    g.installTarget = target;
    g.installProgress = 0.0f;
    g.installCancel.store(false, std::memory_order_relaxed);
    g.launchAfterInstall = launchAfter;
    {
        std::lock_guard<std::mutex> lk(g.installMtx);
        g.installStatus = (target == 1) ? L"Starting FSR 4.1.2 Lite download..."
                                        : L"Starting FSR 4 (v07) download...";
    }
    g.message.clear();
    InvalidateRect(g.hwnd, nullptr, FALSE);

    std::wstring dest = (target == 1) ? Fsr4LiteInstallDir() : Fsr4InstallDir();
    HWND hwnd = g.hwnd;
    std::thread([target, dest, hwnd]() {
        auto onProg = [&](float p, const std::wstring& status) {
            {
                std::lock_guard<std::mutex> lk(g.installMtx);
                g.installProgress = p;
                g.installStatus = status;
            }
            if (hwnd) PostMessageW(hwnd, WM_FSR4_PROGRESS, 0, 0);
        };
        fsr4::InstallResult r = (target == 1)
                                    ? fsr4::InstallFsr4Lite(dest, onProg, &g.installCancel)
                                    : fsr4::InstallFsr4V07(dest, onProg, &g.installCancel);
        auto* payload = new Fsr4DonePayload{r.ok, target, r.error};
        if (hwnd) {
            PostMessageW(hwnd, WM_FSR4_DONE, 0, reinterpret_cast<LPARAM>(payload));
        } else {
            delete payload;
        }
    }).detach();
}

static void Launch() {
    if (g.running || g.installingFsr4) return;
    Validate();
    if (!g.ready) {
        SetMessage(L_FAIL, L"Cannot launch: the installation is not valid. Check Settings for details.");
        return;
    }

    if (g.hasBbgpu && g.upscalerIdx == 3 && !g.hasFsr4) {
        int ans = MessageBoxW(
            g.hwnd,
            L"FSR 4 (v07) shaders are not installed yet (~29 MB).\n\n"
            L"Download them now before launching?\n"
            L"(Choose No to launch anyway and fall back to FSR 3.1.)",
            L"MLB 17 PC Launcher — FSR 4",
            MB_YESNOCANCEL | MB_ICONQUESTION);
        if (ans == IDCANCEL) return;
        if (ans == IDYES) {
            g.tab = 1;
            StartFsr4Install(2, true);
            return;
        }
    } else if (g.hasBbgpu && g.upscalerIdx == 4 && !g.hasFsr4Lite) {
        int ans = MessageBoxW(
            g.hwnd,
            L"FSR 4.1.2 Lite shaders are not installed yet (~35 MB).\n\n"
            L"Download them directly from AMD FidelityFX SDK v2.4.0 now?\n"
            L"(Choose No to launch anyway and fall back to FSR 3.1.)",
            L"MLB 17 PC Launcher — FSR 4.1.2 Lite",
            MB_YESNOCANCEL | MB_ICONQUESTION);
        if (ans == IDCANCEL) return;
        if (ans == IDYES) {
            g.tab = 1;
            StartFsr4Install(1, true);
            return;
        }
    }

    // Build inherited environment block with case-insensitive overrides.
    std::map<std::wstring, std::wstring> env;
    std::map<std::wstring, std::wstring> names;
    if (LPWCH block = GetEnvironmentStringsW()) {
        for (LPWCH q = block; *q; q += wcslen(q) + 1) {
            std::wstring kv = q;
            size_t eq = kv.find(L'=', 1);
            if (eq == std::wstring::npos) continue;
            std::wstring key = kv.substr(0, eq);
            std::wstring low = Lower(key);
            env[low] = kv.substr(eq + 1);
            names[low] = key;
        }
        FreeEnvironmentStringsW(block);
    }
    auto setv = [&](const wchar_t* k, const std::wstring& v) {
        std::wstring low = Lower(k);
        env[low] = v;
        names[low] = k;
    };
    auto delv = [&](const wchar_t* k) {
        std::wstring low = Lower(k);
        env.erase(low);
        names.erase(low);
    };

    // Clear stale frame-pacing / renderer overrides from the parent environment.
    delv(L"MLB17_UNLOCK_FPS");
    delv(L"BB_UNLOCK_FPS");
    delv(L"BB_VBLANK_HZ");
    delv(L"BB_FPS_LIMIT");
    delv(L"BB_PRESENT_MODE");
    delv(L"BB_INTERNAL_RES");
    delv(L"BB_OUTPUT_RES");
    delv(L"BB_WINDOW_SIZE");
    delv(L"BB_NEO_MODE");
    delv(L"BB_NEO_DISPLAY_HEIGHT");
    delv(L"BB_UPSCALE_PRESET");
    delv(L"BB_INTERNAL_WIDTH");
    delv(L"BB_INTERNAL_HEIGHT");
    delv(L"MLB17_RENDERER");

    if (!g.unlockFps && !g.vsync) {
        setv(L"BB_PRESENT_MODE", L"Immediate");
    }
    setv(L"BB_FULLSCREEN", g.fullscreen ? L"1" : L"0");
    setv(L"BB_NEO_MODE", EffectiveNeoMode() ? L"1" : L"0");
    int neoH = EffectiveNeoDisplayHeight();
    if (neoH > 0) {
        setv(L"BB_NEO_DISPLAY_HEIGHT", std::to_wstring(neoH));
    }
    std::wstring outWh = std::to_wstring(kResW[g.resIdx]) + L"x" + std::to_wstring(kResH[g.resIdx]);
    setv(L"BB_OUTPUT_RES", outWh);
    setv(L"BB_WINDOW_SIZE", outWh);
    if (g.upscalerIdx == 0) {
        delv(L"BB_UPSCALER");
        delv(L"BB_UPSCALE_PRESET");
    } else {
        setv(L"BB_UPSCALER", kUpscalerKey[g.upscalerIdx]);
        if (PresetEditable()) {
            setv(L"BB_UPSCALE_PRESET", std::to_wstring(g.presetIdx));
        }
    }
    if (g.hasFsr4) {
        setv(L"BB_FSR4_DIR", g.resolvedFsr4Dir);
    }
    if (g.hasFsr4Lite) {
        setv(L"BB_FSR4_LITE_DIR", g.resolvedFsr4LiteDir);
    }

    std::wstring envBlock;
    for (const auto& kv : env) {
        envBlock += names[kv.first] + L"=" + kv.second;
        envBlock.push_back(L'\0');
    }
    envBlock.push_back(L'\0');

    EnsureDirTree(g.userDataDir);

    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE log = CreateFileW(LogFile().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = log;
    si.hStdError = log;
    PROCESS_INFORMATION pi = {};

    std::wstring cmd = QuoteArg(g.runtimeExe) + L" " + QuoteArg(Absolute(g.normalizedGameDir)) +
                       L" --user-dir " + QuoteArg(Absolute(g.userDataDir)) +
                       L" --stage eboot --window --timeout-ms 0";
    if (g.hasBbgpu) {
        cmd += L" --renderer bbgpu";
    }
    if (g.unlockFps) {
        cmd += L" --unlock-fps";
    }

    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);

    BOOL ok = CreateProcessW(g.runtimeExe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE,
                             CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, (LPVOID)envBlock.data(),
                             g.runtimeDir.c_str(), &si, &pi);
    DWORD err = GetLastError();
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        SetMessage(L_FAIL, L"Failed to start the game: " + SysError(err));
        return;
    }

    CloseHandle(pi.hThread);
    g.running = true;
    g.haveLog = true;
    g.startTick = GetTickCount();
    SetMessage(L_OK, g.hasBbgpu ? L"Game is running. You can close this launcher."
                                : L"Game is running (Native fallback). You can close this launcher.");
    HANDLE t = CreateThread(nullptr, 0, WaitThread, pi.hProcess, 0, nullptr);
    if (t) CloseHandle(t);
}

static void OnGameExit(DWORD code) {
    g.running = false;
    DWORD secs = (GetTickCount() - g.startTick) / 1000;
    if (code == 0) {
        SetMessage(L_OK, L"Game closed.");
        return;
    }
    wchar_t hex[32];
    swprintf_s(hex, L"0x%08lX", (unsigned long)code);
    std::wstring msg = L"The game exited with code " + std::wstring(hex) + L" after " + std::to_wstring(secs) + L"s.";
    std::wstring tail = ReadLogTail();
    if (!tail.empty()) msg += L"\n" + tail;
    SetMessage(L_FAIL, msg);
}

// ---------------------------------------------------------------------------
// Painting helpers
// ---------------------------------------------------------------------------
static void RoundPath(GraphicsPath& path, RectF r, float rad) {
    float d = rad * 2.0f;
    path.AddArc(r.X, r.Y, d, d, 180.0f, 90.0f);
    path.AddArc(r.GetRight() - d, r.Y, d, d, 270.0f, 90.0f);
    path.AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0.0f, 90.0f);
    path.AddArc(r.X, r.GetBottom() - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}
static void FillRR(Graphics& gr, RectF r, float rad, Color c) {
    GraphicsPath path;
    RoundPath(path, r, rad);
    SolidBrush b(c);
    gr.FillPath(&b, &path);
}
static void StrokeRR(Graphics& gr, RectF r, float rad, Color c, float w = 1.0f) {
    r.X += 0.5f;
    r.Y += 0.5f;
    r.Width -= 1.0f;
    r.Height -= 1.0f;
    GraphicsPath path;
    RoundPath(path, r, rad);
    Pen pen(c, w);
    gr.DrawPath(&pen, &path);
}
static void Text(Graphics& gr, const std::wstring& s, RectF r, float size, Color c, bool bold = false,
                 StringAlignment h = StringAlignmentNear, bool pathEllipsis = false,
                 bool wrap = false, StringAlignment v = StringAlignmentNear) {
    FontFamily ff(L"Segoe UI");
    Font f(&ff, size, bold ? FontStyleBold : FontStyleRegular, UnitPixel);
    StringFormat sf;
    sf.SetAlignment(h);
    sf.SetLineAlignment(v);
    if (!wrap) sf.SetFormatFlags(StringFormatFlagsNoWrap);
    sf.SetTrimming(pathEllipsis ? StringTrimmingEllipsisPath : StringTrimmingEllipsisCharacter);
    SolidBrush b(c);
    gr.DrawString(s.c_str(), -1, &f, r, &sf, &b);
}
static void AddHit(RectF r, int id) { g.hits.push_back({r, id}); }

static void Card(Graphics& gr, RectF r, const wchar_t* title) {
    FillRR(gr, r, 12.0f, cCard);
    StrokeRR(gr, r, 12.0f, cBorder);
    Text(gr, title, RectF(r.X + 18.0f, r.Y + 12.0f, r.Width - 36.0f, 20.0f), 12.0f, cMuted, true);
}

static void Button(Graphics& gr, RectF r, const wchar_t* label, int id, bool enabled = true) {
    bool hot = g.hover == id && enabled;
    FillRR(gr, r, 8.0f, hot ? cBtnHi : cBtn);
    StrokeRR(gr, r, 8.0f, cBorder);
    Text(gr, label, r, 13.0f, enabled ? cText : cMuted, false, StringAlignmentCenter, false, false,
         StringAlignmentCenter);
    if (enabled) AddHit(r, id);
}

static void PathField(Graphics& gr, RectF r, const std::wstring& value, const wchar_t* placeholder) {
    FillRR(gr, r, 8.0f, cField);
    StrokeRR(gr, r, 8.0f, cBorder);
    RectF t(r.X + 12.0f, r.Y, r.Width - 24.0f, r.Height);
    if (value.empty()) {
        Text(gr, placeholder, t, 13.0f, cMuted, false, StringAlignmentNear, false, false, StringAlignmentCenter);
    } else {
        Text(gr, value, t, 13.0f, cText, false, StringAlignmentNear, true, false, StringAlignmentCenter);
    }
}

static void Toggle(Graphics& gr, RectF r, const wchar_t* label, const wchar_t* sub, bool on, int id) {
    bool hot = g.hover == id;
    RectF sw(r.GetRight() - 44.0f, r.Y + (r.Height - 22.0f) / 2.0f, 44.0f, 22.0f);
    FillRR(gr, sw, 11.0f, on ? cAccent : cBtn);
    StrokeRR(gr, sw, 11.0f, on ? cAccentHi : cBorder);
    float kx = on ? sw.GetRight() - 20.0f : sw.X + 2.0f;
    SolidBrush kb(Color(255, 255, 255, 255));
    gr.FillEllipse(&kb, kx, sw.Y + 2.0f, 18.0f, 18.0f);
    Text(gr, label, RectF(r.X, r.Y, r.Width - 56.0f, 20.0f), 13.0f, hot ? cAccentHi : cText);
    Text(gr, sub, RectF(r.X, r.Y + 18.0f, r.Width - 56.0f, 16.0f), 11.0f, cMuted);
    AddHit(r, id);
}

static void DrawFallbackHero(Graphics& gr, int x, int y, int pw, int ph) {
    GraphicsState st = gr.Save();
    gr.ResetTransform();
    gr.SetSmoothingMode(SmoothingModeAntiAlias);

    RectF area((REAL)x, (REAL)y, (REAL)pw, (REAL)ph);
    LinearGradientBrush bgGrad(area, Color(255, 13, 27, 54), Color(255, 8, 12, 24), LinearGradientModeVertical);
    gr.FillRectangle(&bgGrad, area);

    // Subtle stadium floodlight glow.
    auto drawGlow = [&](float cx, float cy, float rx, float ry, Color inner) {
        GraphicsPath gp;
        gp.AddEllipse(cx - rx, cy - ry, rx * 2.0f, ry * 2.0f);
        PathGradientBrush pgb(&gp);
        pgb.SetCenterColor(inner);
        Color edge(0, inner.GetR(), inner.GetG(), inner.GetB());
        int count = 1;
        pgb.SetSurroundColors(&edge, &count);
        gr.FillPath(&pgb, &gp);
    };
    drawGlow((float)x + pw * 0.50f, (float)y + ph * 0.22f, pw * 0.48f, ph * 0.42f, Color(95, 36, 98, 210));
    drawGlow((float)x + pw * 0.16f, (float)y + ph * 0.30f, pw * 0.22f, ph * 0.24f, Color(65, 56, 152, 255));
    drawGlow((float)x + pw * 0.84f, (float)y + ph * 0.30f, pw * 0.22f, ph * 0.24f, Color(65, 56, 152, 255));

    // Subtle stadium-bowl arcs.
    Pen arcPen(Color(28, 120, 175, 255), 1.5f);
    gr.DrawArc(&arcPen, (REAL)x - pw * 0.10f, (REAL)y + ph * 0.42f, pw * 1.20f, ph * 0.72f, 180.0f, 180.0f);
    Pen arcPen2(Color(18, 96, 150, 240), 1.0f);
    gr.DrawArc(&arcPen2, (REAL)x - pw * 0.04f, (REAL)y + ph * 0.48f, pw * 1.08f, ph * 0.60f, 180.0f, 180.0f);

    // Subtle center wordmark hint when no game artwork is loaded.
    FontFamily ff(L"Segoe UI");
    Font f(&ff, max(28.0f, ph * 0.10f), FontStyleBold, UnitPixel);
    StringFormat sf;
    sf.SetAlignment(StringAlignmentCenter);
    sf.SetLineAlignment(StringAlignmentCenter);
    SolidBrush wm(Color(24, 210, 228, 255));
    gr.DrawString(L"THE SHOW 17", -1, &f, RectF((REAL)x, (REAL)y + ph * 0.12f, (REAL)pw, ph * 0.42f), &sf, &wm);

    gr.Restore(st);
}

static void DrawHero(Graphics& gr, int x, int y, int pw, int ph) {
    if (pw <= 0 || ph <= 0) return;
    if (!g_bgSrc) {
        DrawFallbackHero(gr, x, y, pw, ph);
        return;
    }
    if (!g_bgCache || g_bgW != pw || g_bgH != ph) {
        delete g_bgCache;
        g_bgCache = new Bitmap(pw, ph, PixelFormat32bppPARGB);
        Graphics bg(g_bgCache);
        bg.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        float sw = (float)g_bgSrc->GetWidth();
        float sh = (float)g_bgSrc->GetHeight();
        float sc = max((float)pw / sw, (float)ph / sh);
        float dw = sw * sc;
        float dh = sh * sc;
        bg.DrawImage(g_bgSrc, RectF((pw - dw) / 2.0f, (ph - dh) / 2.0f, dw, dh), 0.0f, 0.0f, sw, sh, UnitPixel);
        g_bgW = pw;
        g_bgH = ph;
    }
    GraphicsState st = gr.Save();
    gr.ResetTransform();
    gr.DrawImage(g_bgCache, x, y, pw, ph);
    gr.Restore(st);
}

static void PlayButton(Graphics& gr, RectF r, const wchar_t* label, bool enabled) {
    bool hot = enabled && g.hover == ID_LAUNCH;
    Color c = !enabled ? Color(255, 38, 70, 52) : hot ? Color(255, 45, 212, 108) : Color(255, 34, 197, 94);
    FillRR(gr, r, 9.0f, c);
    Text(gr, label, r, 14.0f, enabled ? Color(255, 11, 13, 20) : cMuted, true, StringAlignmentCenter, false, false,
         StringAlignmentCenter);
    if (enabled) AddHit(r, ID_LAUNCH);
}

static std::wstring FirstProblem() {
    for (const auto& ck : g.checks) {
        if (ck.level == L_FAIL) return ck.text;
    }
    return L"";
}

static void PaintPlay(Graphics& gr, int pw, int ph) {
    DrawHero(gr, 0, (int)(kBar * g.scale), pw, ph - (int)(kBar * g.scale));
    gr.ResetTransform();
    gr.ScaleTransform(g.scale, g.scale);

    float fadeTop = kH - 320.0f;
    float fadeBot = kH - 150.0f;
    gr.SetSmoothingMode(SmoothingModeNone);
    LinearGradientBrush fade(RectF(0.0f, fadeTop, (REAL)kW, fadeBot - fadeTop),
                             Color(0, 11, 13, 20), Color(255, 11, 13, 20), LinearGradientModeVertical);
    fade.SetWrapMode(WrapModeTileFlipXY);
    gr.FillRectangle(&fade, 0.0f, fadeTop + 1.0f, (REAL)kW, fadeBot - fadeTop);
    SolidBrush solid(cBg);
    gr.FillRectangle(&solid, 0.0f, fadeBot, (REAL)kW, kH - fadeBot + 1.0f);
    gr.SetSmoothingMode(SmoothingModeAntiAlias);

    const float m = 32.0f;
    Text(gr, L"MLB 17", RectF(m, kH - 140.0f, 500.0f, 56.0f), 44.0f, Color(255, 255, 255, 255), true);

    bool effNeo = EffectiveNeoMode();
    std::wstring resSub = std::wstring(kResDesc[g.resIdx]);
    std::wstring sub = L"The Show \u2022 " + std::wstring(kTitleId) +
                       L" \u2022 Vulkan 1.3" +
                       L" \u2022 " + resSub + (g.fullscreen ? L" Fullscreen" : L"") +
                       L" \u2022 VSync " + ((g.vsync && !g.unlockFps) ? L"On" : L"Off") +
                       (g.unlockFps ? L" \u2022 Unlocked FPS" : L"") +
                       (effNeo ? L" \u2022 PS4 Pro" : L"");
    if (g.upscalerIdx > 0) {
        sub += L" \u2022 " + std::wstring(kUpscalerLabel[g.upscalerIdx]);
        if (PresetEditable()) {
            sub += L" " + std::wstring(kPresetPill[g.presetIdx]);
        }
        if (IsTemporalFsr() && !effNeo && g.resIdx >= 2) {
            sub += L" \u2022 Native " + std::wstring(kResLabel[g.resIdx]) + L" UI";
        }
    }
    Text(gr, sub, RectF(m, kH - 80.0f, 640.0f, 20.0f), 12.5f, cMuted);

    Level lv = g.ready ? L_OK : L_FAIL;
    std::wstring st = g.ready ? L"Ready to play \u2014 installation verified." : FirstProblem();
    if (g.installingFsr4) {
        std::lock_guard<std::mutex> lk(g.installMtx);
        st = g.installStatus;
        lv = L_WARN;
    } else if (!g.message.empty() && !g.messageInSettings) {
        st = g.message;
        lv = g.messageLevel;
    }
    Color col = lv == L_FAIL ? cFail : lv == L_WARN ? cWarn : cOk;
    Text(gr, st, RectF(m, kH - 58.0f, 620.0f, 46.0f), 12.0f, col, true, StringAlignmentNear, false, true);

    float by = kH - 86.0f;
    const wchar_t* playLbl = g.installingFsr4 ? L"DOWNLOADING..." : g.running ? L"RUNNING..." : L"PLAY";
    PlayButton(gr, RectF(kW - m - 196.0f, by, 196.0f, 46.0f), playLbl,
               g.ready && !g.running && !g.installingFsr4);
    Button(gr, RectF(kW - m - 196.0f - 148.0f, by, 138.0f, 46.0f), L"Game Folder...", ID_DIR);
    if (g.haveLog && !g.running) {
        RectF lr(kW - m - 196.0f, by - 26.0f, 196.0f, 20.0f);
        Text(gr, L"View log", lr, 12.0f, g.hover == ID_LOG ? cAccentHi : cAccent, true, StringAlignmentFar);
        AddHit(lr, ID_LOG);
    }
}

static void PaintSettings(Graphics& gr) {
    const float m = 32.0f;
    const float top = kBar + 24.0f;
    const float lw = 540.0f;
    const float rx = m + lw + 20.0f;
    const float rw = kW - m - rx;

    // Game installation
    RectF c1(m, top, lw, 148.0f);
    Card(gr, c1, L"GAME INSTALLATION");
    float cy = c1.Y + 40.0f;
    PathField(gr, RectF(m + 18.0f, cy, lw - 36.0f, 36.0f), g.gameDir, L"No CUSA06387 game folder selected");
    cy += 46.0f;
    float bw = (lw - 36.0f - 10.0f) / 2.0f;
    Button(gr, RectF(m + 18.0f, cy, bw, 34.0f), L"Select Game Folder\u2026", ID_DIR);
    Button(gr, RectF(m + 28.0f + bw, cy, bw, 34.0f), L"Open User Data", ID_OPEN_DATA, !g.userDataDir.empty());
    Text(gr, L"Drag and drop your CUSA06387 folder anywhere on this window.",
         RectF(m + 18.0f, c1.GetBottom() - 22.0f, lw - 36.0f, 16.0f), 11.0f, cMuted);

    // Status
    RectF c2(m, c1.GetBottom() + 12.0f, lw, 212.0f);
    Card(gr, c2, L"INSTALLATION STATUS");
    {
        const wchar_t* label = g.ready ? L"Ready" : L"Not ready";
        Color col = g.ready ? cOk : cFail;
        RectF badge(c2.GetRight() - 18.0f - 82.0f, c2.Y + 10.0f, 82.0f, 22.0f);
        FillRR(gr, badge, 11.0f, Color(40, col.GetR(), col.GetG(), col.GetB()));
        StrokeRR(gr, badge, 11.0f, Color(120, col.GetR(), col.GetG(), col.GetB()));
        Text(gr, label, badge, 12.0f, col, true, StringAlignmentCenter, false, false, StringAlignmentCenter);
    }
    float ly = c2.Y + 46.0f;
    int shown = (int)min<size_t>(g.checks.size(), 6);
    for (int i = 0; i < shown; i++) {
        const Check& ck = g.checks[i];
        Color col = ck.level == L_OK ? cOk : ck.level == L_WARN ? cWarn : cFail;
        SolidBrush db(col);
        gr.FillEllipse(&db, m + 20.0f, ly + 6.5f, 9.0f, 9.0f);
        Text(gr, ck.text, RectF(m + 38.0f, ly, lw - 56.0f, 22.0f), 12.5f,
             ck.level == L_FAIL ? cText : cMuted, false, StringAlignmentNear,
             ck.level != L_FAIL && ck.text.size() > 60, false, StringAlignmentCenter);
        ly += 25.0f;
    }

    // FSR 4 Neural Upscalers (on-demand download, zero Python/SDK required)
    RectF cFsr4(m, c2.GetBottom() + 12.0f, lw, 144.0f);
    Card(gr, cFsr4, L"FSR 4 NEURAL UPSCALERS");
    {
        auto drawRow = [&](float ry, const wchar_t* title, const wchar_t* sub,
                           bool installed, int targetId, int dlHitId) {
            Text(gr, title, RectF(m + 18.0f, ry, 260.0f, 18.0f), 12.5f, cText, true);
            Text(gr, sub, RectF(m + 18.0f, ry + 17.0f, 300.0f, 15.0f), 10.5f, cMuted);

            const wchar_t* badgeText = installed ? L"Installed" : L"Not installed";
            Color badgeCol = installed ? cOk : cMuted;
            RectF badge(cFsr4.GetRight() - 18.0f - 98.0f - 96.0f, ry + 6.0f, 88.0f, 22.0f);
            FillRR(gr, badge, 11.0f, Color(installed ? 40 : 28, badgeCol.GetR(), badgeCol.GetG(), badgeCol.GetB()));
            StrokeRR(gr, badge, 11.0f, Color(installed ? 120 : 80, badgeCol.GetR(), badgeCol.GetG(), badgeCol.GetB()));
            Text(gr, badgeText, badge, 10.5f, badgeCol, true, StringAlignmentCenter, false, false, StringAlignmentCenter);

            RectF btnR(cFsr4.GetRight() - 18.0f - 98.0f, ry + 3.0f, 98.0f, 28.0f);
            if (g.installingFsr4 && g.installTarget == targetId) {
                Button(gr, btnR, L"Cancel", ID_CANCEL_DL, true);
            } else {
                Button(gr, btnR, installed ? L"Reinstall" : L"Download", dlHitId, !g.installingFsr4);
            }
        };

        drawRow(cFsr4.Y + 36.0f, L"FSR 4.1.2 Lite",
                L"~35 MB \u2022 12-pass INT8 (AMD FidelityFX v2.4.0)", g.hasFsr4Lite, 1, ID_DL_FSR4_LITE);
        drawRow(cFsr4.Y + 75.0f, L"FSR 4 (v07)",
                L"~29 MB \u2022 Full INT8 model (via FireBurn/Q2RTX)", g.hasFsr4, 2, ID_DL_FSR4);

        float py = cFsr4.Y + 114.0f;
        if (g.installingFsr4) {
            float prog = 0.0f;
            std::wstring pStatus;
            {
                std::lock_guard<std::mutex> lk(g.installMtx);
                prog = std::clamp(g.installProgress, 0.0f, 1.0f);
                pStatus = g.installStatus;
            }
            RectF track(m + 18.0f, py + 1.0f, 190.0f, 10.0f);
            FillRR(gr, track, 5.0f, cField);
            StrokeRR(gr, track, 5.0f, cBorder);
            if (prog > 0.01f) {
                RectF fill(track.X + 1.0f, track.Y + 1.0f, (track.Width - 2.0f) * prog, track.Height - 2.0f);
                FillRR(gr, fill, 4.0f, cAccent);
            }
            Text(gr, pStatus, RectF(track.GetRight() + 10.0f, py - 3.0f, lw - 236.0f, 18.0f),
                 10.5f, cText, false, StringAlignmentNear, true, false, StringAlignmentCenter);
        } else if (!g.message.empty() && g.messageInSettings) {
            Color mc = g.messageLevel == L_FAIL ? cFail : g.messageLevel == L_WARN ? cWarn : cOk;
            Text(gr, g.message, RectF(m + 18.0f, py - 3.0f, lw - 36.0f, 20.0f),
                 10.5f, mc, true, StringAlignmentNear, true, false, StringAlignmentCenter);
        } else {
            Text(gr, L"Download to unlock FSR 4 / FSR 4 Lite above. Saved in %APPDATA%\\MLB17Launcher.",
                 RectF(m + 18.0f, py - 2.0f, lw - 36.0f, 18.0f), 10.5f, cMuted);
        }
    }

    // Graphics
    RectF c3(rx, top, rw, 380.0f);
    Card(gr, c3, L"GRAPHICS");
    Text(gr, L"Vulkan 1.3", RectF(rx + 18.0f, c3.Y + 12.0f, rw - 36.0f, 20.0f), 12.0f, cMuted, false, StringAlignmentFar);
    float gy = c3.Y + 38.0f;

    Toggle(gr, RectF(rx + 18.0f, gy, rw - 36.0f, 36.0f), L"VSync",
           L"Off uses Immediate present (no display wait)", g.vsync, ID_VSYNC);
    gy += 38.0f;
    Toggle(gr, RectF(rx + 18.0f, gy, rw - 36.0f, 36.0f), L"Unlock FPS",
           L"Unlocks gameplay FPS; menus & FMV stay at 60 FPS", g.unlockFps, ID_UNLOCK_FPS);
    gy += 38.0f;
    Toggle(gr, RectF(rx + 18.0f, gy, rw - 36.0f, 36.0f), L"Fullscreen",
           L"Start in fullscreen (Alt+Enter toggles in-game)", g.fullscreen, ID_FULLSCREEN);
    gy += 42.0f;

    // Resolution row
    Text(gr, L"Resolution", RectF(rx + 18.0f, gy, 140.0f, 20.0f), 13.0f, cText);
    Text(gr, kResDesc[g.resIdx], RectF(rx + 18.0f, gy + 18.0f, 130.0f, 16.0f), 11.0f, cMuted);
    {
        float pillW = 50.0f;
        float gap = 5.0f;
        float total = kResCount * pillW + (kResCount - 1) * gap;
        float px = rx + rw - 18.0f - total;
        for (int i = 0; i < kResCount; i++) {
            RectF pr(px + i * (pillW + gap), gy + 4.0f, pillW, 28.0f);
            bool sel = g.resIdx == i;
            bool hot = g.hover == ID_RES0 + i;
            FillRR(gr, pr, 7.0f, sel ? cAccent : hot ? cBtnHi : cBtn);
            StrokeRR(gr, pr, 7.0f, sel ? cAccentHi : cBorder);
            Text(gr, kResLabel[i], pr, 12.0f, cText, sel, StringAlignmentCenter, false, false, StringAlignmentCenter);
            AddHit(pr, ID_RES0 + i);
        }
    }
    gy += 42.0f;

    // Upscaler row
    Text(gr, L"Upscaler", RectF(rx + 18.0f, gy, 125.0f, 20.0f), 13.0f, cText);
    Text(gr, L"Scaling & AA", RectF(rx + 18.0f, gy + 18.0f, 125.0f, 16.0f), 11.0f, cMuted);
    {
        static const float kUpW[kUpscalerCount] = {34.0f, 28.0f, 44.0f, 38.0f, 56.0f, 36.0f, 30.0f};
        float gap = 3.0f;
        float total = 0.0f;
        for (int i = 0; i < kUpscalerCount; i++) total += kUpW[i];
        total += (kUpscalerCount - 1) * gap;
        float px = rx + rw - 18.0f - total;
        for (int i = 0; i < kUpscalerCount; i++) {
            RectF pr(px, gy + 4.0f, kUpW[i], 28.0f);
            bool avail = UpscalerAvailable(i);
            bool sel = avail && g.upscalerIdx == i;
            bool hot = avail && g.hover == ID_UP0 + i;
            FillRR(gr, pr, 7.0f, !avail ? cField : sel ? cAccent : hot ? cBtnHi : cBtn);
            StrokeRR(gr, pr, 7.0f, sel ? cAccentHi : cBorder);
            Text(gr, kUpscalerLabel[i], pr, 11.0f, avail ? cText : cMuted, sel,
                 StringAlignmentCenter, false, false, StringAlignmentCenter);
            if (avail) AddHit(pr, ID_UP0 + i);
            px += kUpW[i] + gap;
        }
    }
    gy += 42.0f;

    // Quality preset row
    {
        bool editable = PresetEditable();
        int rw3d = 0, rh3d = 0;
        RenderDimsForCurrent(rw3d, rh3d);
        std::wstring pSub = editable
                                ? (std::to_wstring(rw3d) + L"\u00d7" + std::to_wstring(rh3d) + L" 3D")
                                : L"Select FSR to enable";
        Text(gr, L"Quality", RectF(rx + 18.0f, gy, 130.0f, 20.0f), 13.0f, editable ? cText : cMuted);
        Text(gr, pSub, RectF(rx + 18.0f, gy + 18.0f, 135.0f, 16.0f), 11.0f, cMuted);

        static const float kPresetW[kPresetCount] = {48.0f, 50.0f, 36.0f, 40.0f, 42.0f};
        float gap = 4.0f;
        float total = 0.0f;
        for (int i = 0; i < kPresetCount; i++) total += kPresetW[i];
        total += (kPresetCount - 1) * gap;
        float px = rx + rw - 18.0f - total;
        for (int i = 0; i < kPresetCount; i++) {
            RectF pr(px, gy + 4.0f, kPresetW[i], 28.0f);
            bool sel = editable && g.presetIdx == i;
            bool hot = editable && g.hover == ID_PRESET0 + i;
            FillRR(gr, pr, 7.0f, sel ? cAccent : hot ? cBtnHi : cBtn);
            StrokeRR(gr, pr, 7.0f, sel ? cAccentHi : cBorder);
            Text(gr, kPresetPill[i], pr, 11.0f, editable ? cText : cMuted, sel,
                 StringAlignmentCenter, false, false, StringAlignmentCenter);
            if (editable) AddHit(pr, ID_PRESET0 + i);
            px += kPresetW[i] + gap;
        }
    }
    gy += 42.0f;

    // PS4 Pro row (Auto / Off / On)
    {
        bool effNeo = EffectiveNeoMode();
        const wchar_t* nSub = (g.neoModeIdx == 0)
                                  ? (effNeo ? L"Auto \u2192 On" : L"Auto \u2192 Off")
                              : (g.neoModeIdx == 2) ? L"On (5 GiB direct mem)"
                                                    : L"Off (1080p base)";
        Text(gr, L"PS4 Pro", RectF(rx + 18.0f, gy, 180.0f, 20.0f), 13.0f, cText);
        Text(gr, nSub, RectF(rx + 18.0f, gy + 18.0f, 220.0f, 16.0f), 11.0f, cMuted);

        float pillW = 48.0f;
        float gap = 5.0f;
        float total = kNeoCount * pillW + (kNeoCount - 1) * gap;
        float px = rx + rw - 18.0f - total;
        for (int i = 0; i < kNeoCount; i++) {
            RectF pr(px + i * (pillW + gap), gy + 4.0f, pillW, 28.0f);
            bool sel = g.neoModeIdx == i;
            bool hot = g.hover == ID_NEO0 + i;
            FillRR(gr, pr, 7.0f, sel ? cAccent : hot ? cBtnHi : cBtn);
            StrokeRR(gr, pr, 7.0f, sel ? cAccentHi : cBorder);
            Text(gr, kNeoLabel[i], pr, 11.5f, cText, sel, StringAlignmentCenter, false, false, StringAlignmentCenter);
            AddHit(pr, ID_NEO0 + i);
        }
    }
    gy += 42.0f;

    // Live summary box
    {
        std::wstring headline, detail;
        BuildGraphicsSummary(headline, detail);
        RectF sumBox(rx + 18.0f, gy + 4.0f, rw - 36.0f, 44.0f);
        FillRR(gr, sumBox, 8.0f, cField);
        StrokeRR(gr, sumBox, 8.0f, cBorder);
        Text(gr, headline, RectF(sumBox.X + 12.0f, sumBox.Y + 6.0f, sumBox.Width - 24.0f, 17.0f), 12.0f, cText, true);
        Text(gr, detail, RectF(sumBox.X + 12.0f, sumBox.Y + 23.0f, sumBox.Width - 24.0f, 16.0f), 10.5f, cMuted);
    }

    // Build information
    RectF c4(rx, c3.GetBottom() + 12.0f, rw, 136.0f);
    Card(gr, c4, L"BUILD INFORMATION");
    std::wstring rt = L"Not found";
    if (!g.runtimeExe.empty()) {
        rt = L"mlb17-run.exe";
        if (!g.runtimeVersion.empty()) rt += L" \u2022 v" + g.runtimeVersion;
        WIN32_FILE_ATTRIBUTE_DATA fad;
        SYSTEMTIME s0, lt;
        if (GetFileAttributesExW(g.runtimeExe.c_str(), GetFileExInfoStandard, &fad) &&
            FileTimeToSystemTime(&fad.ftLastWriteTime, &s0) && SystemTimeToTzSpecificLocalTime(nullptr, &s0, &lt)) {
            wchar_t dateBuf[40];
            swprintf_s(dateBuf, L" \u2022 built %04d-%02d-%02d", lt.wYear, lt.wMonth, lt.wDay);
            rt += dateBuf;
        }
    }
    float iy = c4.Y + 38.0f;
    Text(gr, L"Launcher", RectF(rx + 18.0f, iy, 84.0f, 18.0f), 12.0f, cMuted);
    Text(gr, kLauncherVersion, RectF(rx + 102.0f, iy, rw - 120.0f, 18.0f), 12.0f, cText);
    iy += 22.0f;
    Text(gr, L"Runtime", RectF(rx + 18.0f, iy, 84.0f, 18.0f), 12.0f, cMuted);
    Text(gr, rt, RectF(rx + 102.0f, iy, rw - 120.0f, 18.0f), 12.0f, cText, false, StringAlignmentNear, false, false);
    iy += 22.0f;
    Text(gr, L"Settings", RectF(rx + 18.0f, iy, 84.0f, 18.0f), 12.0f, cMuted);
    Text(gr, L"%APPDATA%\\MLB17Launcher", RectF(rx + 102.0f, iy, rw - 120.0f, 18.0f), 12.0f, cText);
    iy += 22.0f;
    Text(gr, L"User Data", RectF(rx + 18.0f, iy, 84.0f, 18.0f), 12.0f, cMuted);
    Text(gr, g.userDataDir.empty() ? L"N/A" : g.userDataDir, RectF(rx + 102.0f, iy, rw - 120.0f, 18.0f), 12.0f, cText,
         false, StringAlignmentNear, true, false);
}

static void Paint(HDC dc, int pw, int ph) {
    Graphics gr(dc);
    gr.SetSmoothingMode(SmoothingModeAntiAlias);
    gr.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
    gr.SetPageUnit(UnitPixel);
    SolidBrush bg(cBg);
    gr.FillRectangle(&bg, 0, 0, pw, ph);
    gr.ScaleTransform(g.scale, g.scale);
    g.hits.clear();

    if (g.tab == 0) PaintPlay(gr, pw, ph);
    else PaintSettings(gr);

    // Top bar
    SolidBrush bar(cBar);
    gr.FillRectangle(&bar, 0.0f, 0.0f, (REAL)kW, kBar);
    Pen sep(cBorder, 1.0f);
    gr.DrawLine(&sep, 0.0f, kBar - 0.5f, (REAL)kW, kBar - 0.5f);
    Text(gr, L"MLB 17", RectF(32.0f, 9.0f, 200.0f, 22.0f), 16.0f, cText, true);
    Text(gr, L"PC LAUNCHER", RectF(32.0f, 30.0f, 200.0f, 16.0f), 11.0f, Color(255, 245, 158, 11), false);

    static const wchar_t* kTabs[2] = {L"Play", L"Settings"};
    float tx = 248.0f;
    for (int i = 0; i < 2; i++) {
        RectF tr(tx, 0.0f, 96.0f, kBar);
        bool act = g.tab == i;
        bool hot = g.hover == ID_TAB_PLAY + i;
        Text(gr, kTabs[i], tr, 13.0f, act || hot ? cText : cMuted, true, StringAlignmentCenter, false, false,
             StringAlignmentCenter);
        if (act) {
            SolidBrush ul(cAccent);
            gr.FillRectangle(&ul, tr.X + 12.0f, kBar - 3.0f, tr.Width - 24.0f, 3.0f);
        }
        AddHit(tr, ID_TAB_PLAY + i);
        tx += 110.0f;
    }
}

// ---------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------
static int HitTest(int px, int py) {
    float x = px / g.scale;
    float y = py / g.scale;
    for (const auto& h : g.hits) {
        if (h.r.Contains(x, y)) return h.id;
    }
    return ID_NONE;
}

static void OnClick(int id) {
    std::wstring picked;
    switch (id) {
        case ID_DIR:
            if (PickFolder(g.hwnd, L"Select your extracted MLB The Show 17 folder (CUSA06387)", picked)) {
                SetGameDir(picked);
            }
            break;
        case ID_OPEN_DATA:
            if (!g.userDataDir.empty()) {
                EnsureDirTree(g.userDataDir);
                ShellExecuteW(g.hwnd, L"open", g.userDataDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        case ID_VSYNC:
            g.vsync = !g.vsync;
            SaveSettings();
            break;
        case ID_UNLOCK_FPS:
            g.unlockFps = !g.unlockFps;
            SaveSettings();
            break;
        case ID_FULLSCREEN:
            g.fullscreen = !g.fullscreen;
            SaveSettings();
            break;
        case ID_TAB_PLAY:
        case ID_TAB_SET:
            g.tab = id - ID_TAB_PLAY;
            break;
        case ID_LAUNCH:
            Launch();
            break;
        case ID_LOG:
            if (FileExists(LogFile())) {
                ShellExecuteW(g.hwnd, L"open", LogFile().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        case ID_DL_FSR4_LITE:
            StartFsr4Install(1, false);
            break;
        case ID_DL_FSR4:
            StartFsr4Install(2, false);
            break;
        case ID_CANCEL_DL:
            g.installCancel.store(true, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lk(g.installMtx);
                g.installStatus = L"Cancelling...";
            }
            break;
        default:
            if (id >= ID_RES0 && id < ID_RES0 + kResCount) {
                g.resIdx = id - ID_RES0;
                SaveSettings();
            } else if (id >= ID_UP0 && id < ID_UP0 + kUpscalerCount) {
                int idx = id - ID_UP0;
                if (UpscalerAvailable(idx)) {
                    g.upscalerIdx = idx;
                    SaveSettings();
                }
            } else if (id >= ID_PRESET0 && id < ID_PRESET0 + kPresetCount) {
                g.presetIdx = id - ID_PRESET0;
                SaveSettings();
            } else if (id >= ID_NEO0 && id < ID_NEO0 + kNeoCount) {
                g.neoModeIdx = id - ID_NEO0;
                SaveSettings();
            }
            break;
    }
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void ApplyDpi(HWND hwnd) {
    UINT dpi = GetDpiForWindow(hwnd);
    g.scale = dpi / 96.0f;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            int w = rc.right;
            int h = rc.bottom;
            HDC mem = CreateCompatibleDC(dc);
            HBITMAP bmp = CreateCompatibleBitmap(dc, w, h);
            HGDIOBJ old = SelectObject(mem, bmp);
            Paint(mem, w, h);
            BitBlt(dc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE: {
            int id = HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (id != g.hover) {
                g.hover = id;
                InvalidateRect(hwnd, nullptr, FALSE);
                TRACKMOUSEEVENT t = {sizeof(t), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&t);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            g.hover = ID_NONE;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursor(nullptr, g.hover != ID_NONE ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_LBUTTONUP: {
            int id = HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (id != ID_NONE) OnClick(id);
            return 0;
        }
        case WM_KEYDOWN:
            if (wp == VK_RETURN && g.ready && !g.running) Launch();
            return 0;
        case WM_DROPFILES: {
            wchar_t dropped[MAX_PATH * 2];
            if (DragQueryFileW((HDROP)wp, 0, dropped, (UINT)_countof(dropped))) {
                std::wstring target = dropped;
                if (FileExists(target)) target = DirOf(target);
                SetGameDir(target);
            }
            DragFinish((HDROP)wp);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_ACTIVATEAPP:
            if (wp && !g.running) {
                Validate();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_GAME_EXIT:
            OnGameExit((DWORD)wp);
            return 0;
        case WM_FSR4_PROGRESS:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_FSR4_DONE: {
            auto* payload = reinterpret_cast<Fsr4DonePayload*>(lp);
            bool launchNow = false;
            if (payload) {
                g.installingFsr4 = false;
                g.installTarget = 0;
                RefreshFsr4Status();
                if (payload->ok) {
                    const wchar_t* label = (payload->target == 1) ? L"FSR 4.1.2 Lite" : L"FSR 4 (v07)";
                    SetMessage(L_OK, std::wstring(label) + L" installed and ready.", true);
                    launchNow = g.launchAfterInstall;
                } else {
                    SetMessage(L_FAIL, payload->error.empty() ? L"Download failed." : payload->error, true);
                }
                g.launchAfterInstall = false;
                delete payload;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            if (launchNow) {
                g.tab = 0;
                Launch();
            }
            return 0;
        }
        case WM_DPICHANGED: {
            g.scale = HIWORD(wp) / 96.0f;
            RECT* wr = (RECT*)lp;
            SetWindowPos(hwnd, nullptr, wr->left, wr->top, wr->right - wr->left, wr->bottom - wr->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_DESTROY:
            g.installCancel.store(true, std::memory_order_relaxed);
            SaveSettings();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void WriteStdoutLine(const std::string& line) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!hOut || hOut == INVALID_HANDLE_VALUE) return;
    std::string buf = line + "\n";
    DWORD written = 0;
    WriteFile(hOut, buf.data(), static_cast<DWORD>(buf.size()), &written, nullptr);
}

static void WriteDoneMarker(const std::wstring& outDir) {
    std::wstring marker = Join(outDir, L"fsr4_setup.done");
    HANDLE h = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        const char msg[] = "ok\n";
        DWORD w = 0;
        WriteFile(h, msg, sizeof(msg) - 1, &w, nullptr);
        CloseHandle(h);
    }
}

static int RunPrepareCli(bool isPrepare, bool doLite, bool doV07, bool force, const std::wstring& outDirArg) {
    std::wstring baseDir = outDirArg;
    if (baseDir.empty()) {
        baseDir = SettingsDir();
    }
    baseDir = Absolute(baseDir);
    EnsureDirTree(baseDir);

    auto emitProg = [](float p, const std::wstring& msg) {
        char pbuf[32];
        snprintf(pbuf, sizeof(pbuf), "%.2f", std::clamp(p, 0.0f, 1.0f));
        WriteStdoutLine(std::string("progress ") + pbuf + " " + ToUtf8(msg));
    };

    if (!doLite && !doV07) {
        emitProg(1.0f, L"Ready (built-in FSR 3.1 / FSR 1 / TAA)");
        if (isPrepare) WriteDoneMarker(baseDir);
        return 0;
    }

    const int steps = (doLite ? 1 : 0) + (doV07 ? 1 : 0);
    int curStep = 0;

    if (doLite) {
        float base = static_cast<float>(curStep) / static_cast<float>(steps);
        float span = 1.0f / static_cast<float>(steps);
        std::wstring liteDir = Join(baseDir, L"fsr4_lite_shaders");
        if (!force && fsr4::IsFsr4LiteInstalled(liteDir)) {
            emitProg(base + span, L"FSR 4.1.2 Lite shaders already installed.");
        } else {
            fsr4::InstallResult r = fsr4::InstallFsr4Lite(
                liteDir,
                [&](float p, const std::wstring& msg) { emitProg(base + p * span, msg); });
            if (!r.ok) {
                WriteStdoutLine("Error installing FSR 4.1.2 Lite: " + ToUtf8(r.error));
                return 1;
            }
        }
        ++curStep;
    }

    if (doV07) {
        float base = static_cast<float>(curStep) / static_cast<float>(steps);
        float span = 1.0f / static_cast<float>(steps);
        std::wstring v07Dir = Join(baseDir, L"fsr4_shaders");
        if (!force && fsr4::IsFsr4Installed(v07Dir)) {
            emitProg(base + span, L"FSR 4 (v07) shaders already installed.");
        } else {
            fsr4::InstallResult r = fsr4::InstallFsr4V07(
                v07Dir,
                [&](float p, const std::wstring& msg) { emitProg(base + p * span, msg); });
            if (!r.ok) {
                WriteStdoutLine("Error installing FSR 4 (v07): " + ToUtf8(r.error));
                return 1;
            }
        }
        ++curStep;
    }

    if (isPrepare) WriteDoneMarker(baseDir);
    emitProg(1.0f, L"FSR 4 setup complete.");
    return 0;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int show) {
    {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv) {
            bool isPrepare = false;
            bool doLite = false;
            bool doV07 = false;
            bool force = false;
            std::wstring outDir;
            for (int i = 1; i < argc; ++i) {
                std::wstring arg = argv[i];
                if (arg == L"--prepare") {
                    isPrepare = true;
                } else if (arg == L"--install-fsr4-lite") {
                    doLite = true;
                } else if (arg == L"--install-fsr4") {
                    doV07 = true;
                } else if (arg == L"--force") {
                    force = true;
                } else if (arg == L"--out-dir" && i + 1 < argc) {
                    outDir = argv[++i];
                } else if (arg.rfind(L"--out-dir=", 0) == 0) {
                    outDir = arg.substr(10);
                }
            }
            LocalFree(argv);
            if (isPrepare || doLite || doV07) {
                return RunPrepareCli(isPrepare, doLite, doV07, force, outDir);
            }
        }
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    GdiplusStartupInput gsi;
    ULONG_PTR token = 0;
    GdiplusStartup(&token, &gsi, nullptr);

    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"MLB17PCLauncher.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(L"MLB17PCLauncher", nullptr)) SetForegroundWindow(other);
        if (mutex) CloseHandle(mutex);
        GdiplusShutdown(token);
        CoUninitialize();
        return 0;
    }

    LoadSettings();
    Validate();

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = L"MLB17PCLauncher";
    wc.hIcon = LoadIcon(hInst, MAKEINTRESOURCE(1));
    wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(WS_EX_ACCEPTFILES, wc.lpszClassName, L"MLB 17 PC Launcher",
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                                CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, nullptr, nullptr, hInst, nullptr);
    g.hwnd = hwnd;
    ApplyDpi(hwnd);
    {
        RECT wa0;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa0, 0);
        float fit = (float)(wa0.bottom - wa0.top - 60) / kH;
        if (g.scale > fit) g.scale = fit;
    }
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    COLORREF cap = RGB(15, 18, 28);
    DwmSetWindowAttribute(hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &cap, sizeof(cap));

    RECT rc = {0, 0, (LONG)(kW * g.scale), (LONG)(kH * g.scale)};
    AdjustWindowRectExForDpi(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE,
                             WS_EX_ACCEPTFILES, GetDpiForWindow(hwnd));
    int ww = rc.right - rc.left;
    int wh = rc.bottom - rc.top;
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    SetWindowPos(hwnd, nullptr, wa.left + ((wa.right - wa.left) - ww) / 2,
                 max<LONG>(wa.top, wa.top + ((wa.bottom - wa.top) - wh) / 2), ww, wh, SWP_NOZORDER);
    ShowWindow(hwnd, show);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    FreeBackground();

    GdiplusShutdown(token);
    CoUninitialize();
    if (mutex) CloseHandle(mutex);
    return (int)msg.wParam;
}
