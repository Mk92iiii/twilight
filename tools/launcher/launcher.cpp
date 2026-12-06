// launcher.cpp - native launcher for the SSBU static recompilation.
//
// Dear ImGui on Direct3D 11 in a borderless DWM window (rounded corners, shadow, custom title bar). It drives
// tools/install.sh (the user's own NSP + keys -> recompiled work/build/ssbu.exe), shows the build state, keeps
// the settings in launcher.ini at the project root and starts the game. Faces come from tools/launcher/fonts
// (Archivo, JetBrains Mono, both OFL), with Segoe UI / Segoe Fluent Icons from Windows; nothing of the game is embedded.
//
// Command line: --shot <file.png> [--page <n>] [--demo]   render a few frames, save a screenshot, exit.
//
// macOS test build (mac/main_mac.mm includes this file): same interface on Metal, but nothing is started -
// "Jouer" does nothing and the installation is a simulation (LAUNCHER_TEST_ONLY).
// LAUNCHER_FAKE_MAC compiles the macOS path on Windows, only to check it builds.
#if defined(_WIN32) && !defined(LAUNCHER_FAKE_MAC)
#define LWIN 1
#else
#define LWIN 0
#endif
#if LWIN
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define UNICODE
#define _UNICODE
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dwmapi.h>
#include <shobjidl.h>
#include <shellapi.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "imgui.h"
#include "imgui_internal.h"
#if LWIN
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#endif

namespace fs = std::filesystem;
#if LWIN
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
#else
#include <unistd.h>
typedef void *HANDLE;
#define LAUNCHER_TEST_ONLY 1
// defined in mac/main_mac.mm (Cocoa)
static std::string MacPickFile(const char *title);
static void MacOpenFolder(const std::string &path);
#endif

// ------------------------------------------------------------------------------------------------ palette
static ImVec4 Hex(uint32_t rgb, float a = 1.f) {
    return ImVec4(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a);
}
// "Workbench" direction: one warm-graphite ramp for every surface, three text roles, one ember accent kept for
// the primary action, the selection and the figure that matters. Depth comes from hairlines, never from shadows.
static const ImVec4 C_BG = Hex(0x141518),        // page and sidebar
                    C_RAISED = Hex(0x1E2024),    // active nav row, inputs, hover
                    C_CONSOLE = Hex(0x0E0F11),   // log panels
                    C_LINE = Hex(0x2A2C31),      // hairlines
                    C_EDGE = Hex(0x3A3D44),      // control borders
                    C_TEXT = Hex(0xECE8E1),      // primary text
                    C_TEXT2 = Hex(0xB9B4AB),     // secondary text
                    C_MUTED = Hex(0x9A968E),     // meta, captions, step numbers
                    C_ACC = Hex(0xFF7A1A),       // ember: primary action, selection, key figure
                    C_ACC_HI = Hex(0xFF9447),    // accent hover
                    C_ON_ACC = Hex(0x141518),    // text on the accent (7:1)
                    C_GOOD = Hex(0x4CC38A),      // semantic: positive
                    C_BAD = Hex(0xE5484D);       // semantic: errors
static ImU32 U(const ImVec4 &c, float a = 1.f) { return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, c.w * a)); }
static ImVec4 Mix(const ImVec4 &a, const ImVec4 &b, float t) {
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
}

// window-button glyphs (Segoe Fluent Icons / MDL2 code points)
#define IC_CLOSE u8""
#define IC_MIN u8""

// ------------------------------------------------------------------------------------------------ globals
static float S = 1.f;  // DPI scale
#if !LWIN
static float g_mac_density = 2.f;  // backing scale factor, set by mac/main_mac.mm
#endif
static inline float px(float v) { return v * S; }
#if LWIN
static HWND g_hwnd;
static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static IDXGISwapChain *g_swap;
static ID3D11RenderTargetView *g_rtv;
#endif
// Archivo (interface) + JetBrains Mono (figures, paths, logs), both OFL, in tools/launcher/fonts
static ImFont *F_BODY, *F_SEMI, *F_BRAND, *F_SMALL, *F_H1, *F_H2, *F_BUTTON, *F_MONO, *F_MONO_S;
static fs::path g_root;
static std::string g_gpu = "GPU inconnu";
static const float TITLE_H = 40.f, SIDE_W = 208.f;   /* drag strip over the content; sidebar runs full height */

#if !LWIN
// UTF-32 wstring <-> UTF-8 (wchar_t is 32 bits on macOS)
static std::string Narrow(const std::wstring &w) {
    std::string s;
    for (wchar_t wc : w) {
        uint32_t c = (uint32_t)wc;
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) { s += (char)(0xC0 | (c >> 6)); s += (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { s += (char)(0xE0 | (c >> 12)); s += (char)(0x80 | ((c >> 6) & 63)); s += (char)(0x80 | (c & 63)); }
        else { s += (char)(0xF0 | (c >> 18)); s += (char)(0x80 | ((c >> 12) & 63)); s += (char)(0x80 | ((c >> 6) & 63)); s += (char)(0x80 | (c & 63)); }
    }
    return s;
}
static std::wstring Wide(const std::string &s) {
    std::wstring w;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        int n = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
        uint32_t v = n == 0 ? c : n == 1 ? (c & 31) : n == 2 ? (c & 15) : (c & 7);
        for (int k = 1; k <= n && i + k < s.size(); k++) v = (v << 6) | (s[i + k] & 63);
        w += (wchar_t)v;
        i += n + 1;
    }
    return w;
}
static FILE *OpenPath(const fs::path &p, const char *mode) { return fopen(p.string().c_str(), mode); }
#define _fseeki64 fseeko
#define _ftelli64 ftello
#else
static FILE *OpenPath(const fs::path &p, const char *mode) { return _wfopen(p.c_str(), mode[1] ? (mode[0] == 'w' ? L"wb" : L"rb") : (mode[0] == 'w' ? L"w" : L"r")); }
static std::string Narrow(const std::wstring &w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
static std::wstring Wide(const std::string &s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}
#endif
static std::string Fwd(std::string s) { for (char &c : s) if (c == '\\') c = '/'; return s; }

// ------------------------------------------------------------------------------------------------ settings
struct Settings {
    std::string nsp, keys;
    int scale = 1;          // 1..4 (x1080p)
    bool fullscreen = false, vsync = true, debug_log = false, cinema = false;
    int fps = 0;            // 0: 60, 1: 120, 2: 144
    int lang = 0;           // index in k_lang_codes (game language, sent as SSBU_LANG)
    int font = 0;           // index in k_font_values (game font, sent as SSBU_GAME_FONT)
    int version = 0;        // 0: game 1.0.0 (work/build), 1: update 13.0.5 (v13/work/build)
    std::string room, nick; // online play: room server "host[:port]" (SSBU_ROOM) and player name (SSBU_NICK)
    std::string room_name;  // name of the room this PC opens, shown in the public list
    bool room_public = true;// announce the room this PC opens in the public list
    std::string lobby;      // address of the public list of rooms (tools/lobby); empty = k_lobby_default
    std::vector<std::pair<std::string, bool>> mods;
} g_set;

static const char *const k_lang_names[] = {"Français", "Français (CA)", "English (US)", "English (UK)", "Español"};
static const wchar_t *const k_lang_codes[] = {L"fr", L"fr-CA", L"en-US", L"en-GB", L"es"};
static const int k_nlangs = 5;
// game font: Rajdhani + Montserrat (tools/third_party/fonts, the runtime default) or the game's own fonts
// (Dongle was removed on 2026-12-02 at the user's request; an old saved "font=2" falls back to the default)
static const char *const k_font_names[] = {"Rajdhani + Montserrat", "Police d'origine"};
static const wchar_t *const k_font_values[] = {L"", L"none"};
static const int k_nfonts = 2;
static fs::path IniPath() { return g_root / "launcher.ini"; }
static void SaveSettings() {
    FILE *f = OpenPath(IniPath(), "wb");
    if (!f) return;
    fprintf(f, "nsp=%s\nkeys=%s\nscale=%d\nfullscreen=%d\nvsync=%d\nfps=%d\ndebug_log=%d\nlang=%d\nfont=%d\nversion=%d\ncinema=%d\n", g_set.nsp.c_str(),
            g_set.keys.c_str(), g_set.scale, g_set.fullscreen, g_set.vsync, g_set.fps, g_set.debug_log, g_set.lang, g_set.font,
            g_set.version, g_set.cinema);
    fprintf(f, "room=%s\nnick=%s\nroom_name=%s\nroom_public=%d\n", g_set.room.c_str(), g_set.nick.c_str(),
            g_set.room_name.c_str(), g_set.room_public);
    if (!g_set.lobby.empty()) fprintf(f, "lobby=%s\n", g_set.lobby.c_str());
    for (auto &m : g_set.mods) fprintf(f, "mod.%s=%d\n", m.first.c_str(), m.second);
    fclose(f);
}
static void LoadSettings() {
    FILE *f = OpenPath(IniPath(), "rb");
    if (!f) return;
    char line[2048];
    while (fgets(line, sizeof line, f)) {
        std::string l(line);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string k = l.substr(0, eq), v = l.substr(eq + 1);
        if (k == "nsp") g_set.nsp = v;
        else if (k == "keys") g_set.keys = v;
        else if (k == "scale") g_set.scale = std::clamp(atoi(v.c_str()), 1, 4);
        else if (k == "fullscreen") g_set.fullscreen = atoi(v.c_str());
        else if (k == "vsync") g_set.vsync = atoi(v.c_str());
        else if (k == "cinema") g_set.cinema = atoi(v.c_str());
        else if (k == "fps") g_set.fps = std::clamp(atoi(v.c_str()), 0, 2);
        else if (k == "debug_log") g_set.debug_log = atoi(v.c_str());
        else if (k == "lang") g_set.lang = std::clamp(atoi(v.c_str()), 0, k_nlangs - 1);
        else if (k == "font") { int fi = atoi(v.c_str()); g_set.font = fi >= 0 && fi < k_nfonts ? fi : 0; }
        else if (k == "version") g_set.version = std::clamp(atoi(v.c_str()), 0, 1);
        else if (k == "room") g_set.room = v;
        else if (k == "nick") g_set.nick = v;
        else if (k == "room_name") g_set.room_name = v;
        else if (k == "room_public") g_set.room_public = atoi(v.c_str()) != 0;
        else if (k == "lobby") g_set.lobby = v;
        else if (k.rfind("mod.", 0) == 0) g_set.mods.push_back({k.substr(4), atoi(v.c_str()) != 0});
    }
    fclose(f);
}

// public list of rooms (tools/lobby/worker.js, a Cloudflare Worker)
static const char *const k_lobby_default = "https://twilight-lobby.twillight-rooms.workers.dev";
static std::string LobbyUrl() { return g_set.lobby.empty() ? k_lobby_default : g_set.lobby; }

// ------------------------------------------------------------------------------------------------ build state
// build of the chosen game version: 13.0.5 lives in v13/work/build (falls back to 1.0.0 when it is not built)
static bool V13Built() { std::error_code ec; return fs::exists(g_root / "v13" / "work" / "build" / "ssbu.exe", ec); }
static fs::path BuildDir() {
    return g_set.version == 1 && V13Built() ? g_root / "v13" / "work" / "build" : g_root / "work" / "build";
}
struct Status {
    bool exefs = false, exe = false;
    int nro_extracted = 0, modules_total = 0, modules_built = 0, shaders = 0;
    double last = -100;
} g_st;

static int CountGlob(const fs::path &dir, const char *prefix, const char *ext, bool dirs) {
    int n = 0;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return 0;
    for (auto &e : fs::directory_iterator(dir, ec)) {
        std::string name = Narrow(e.path().filename().wstring());
        if (prefix && name.rfind(prefix, 0) != 0) continue;
        if (dirs ? !e.is_directory(ec) : (ext && Narrow(e.path().extension().wstring()) != ext)) continue;
        n++;
    }
    return n;
}
#if !LWIN
static std::atomic<bool> g_sim_built{false};
#endif
static void RefreshStatus(bool force = false) {
    double now = ImGui::GetTime();
    if (!force && now - g_st.last < 2.0) return;
    g_st.last = now;
    std::error_code ec;
    fs::path w = g_root / "work";
    g_st.exefs = fs::exists(w / "exefs" / "main", ec);
    g_st.exe = fs::exists(w / "build" / "ssbu.exe", ec);
#if !LWIN
    if (g_sim_built) g_st.exefs = g_st.exe = true;  // test build: a finished simulation counts as installed
#endif
    g_st.nro_extracted = CountGlob(w / "nro_aot", nullptr, ".nro", false);
    int nro = CountGlob(w / "nro", nullptr, ".nro", false);
    g_st.modules_total = 1 + std::max(nro, 83);
    int built = CountGlob(w / "build", "nro_", nullptr, true);
    g_st.modules_built = std::min(built, g_st.modules_total - 1) + (fs::is_directory(w / "build" / "main", ec) ? 1 : 0);
    g_st.shaders = CountGlob(w / "shader_out", nullptr, ".spv", false);
}

// ------------------------------------------------------------------------------------------------ install job
enum { ST_PENDING, ST_ACTIVE, ST_DONE, ST_FAILED };
struct Job {
    std::mutex mu;
    std::vector<std::string> log;
    int step_state[4] = {0, 0, 0, 0};
    int step = -1;
    float progress = 0.f;
    std::string fail;
    std::atomic<bool> running{false};
    bool finished = false, ok = false;
    HANDLE proc = nullptr, job = nullptr;
    std::thread reader;
} g_job;
static const char *STEP_TITLE[4] = {"Extraction du programme", "Extraction des modules", "Recompilation", "Construction du jeu"};
static const char *STEP_DESC[4] = {
    "Déchiffre le code principal du jeu avec tes clés",
    "Retrouve les 83 modules de code dans data.arc, sans rien extraire d'autre",
    "Traduit chaque fonction ARM64 en C, puis en code natif x64",
    "Assemble le runtime, le moteur Vulkan et les modules en un exécutable",
};

static void JobLine(const std::string &l) {
    std::lock_guard<std::mutex> g(g_job.mu);
    if (l.rfind("@step ", 0) == 0) {
        int n = atoi(l.c_str() + 6) - 1;
        if (g_job.step >= 0 && g_job.step_state[g_job.step] == ST_ACTIVE) g_job.step_state[g_job.step] = ST_DONE;
        if (n >= 0 && n < 4) { g_job.step = n; g_job.step_state[n] = ST_ACTIVE; g_job.progress = 0.f; }
        g_job.log.push_back("── " + l.substr(l.find(' ', 6) + 1));
    } else if (l.rfind("@progress ", 0) == 0) {
        g_job.progress = std::clamp(atoi(l.c_str() + 10) / 100.f, 0.f, 1.f);
    } else if (l == "@done") {
        for (int &s : g_job.step_state) s = ST_DONE;
        g_job.ok = true;
    } else if (l.rfind("@fail ", 0) == 0) {
        g_job.fail = l.substr(6);
        if (g_job.step >= 0) g_job.step_state[g_job.step] = ST_FAILED;
        g_job.log.push_back("Échec : " + g_job.fail);
    } else {
        g_job.log.push_back(l);
        if (g_job.log.size() > 4000) g_job.log.erase(g_job.log.begin(), g_job.log.begin() + 1000);
    }
}

#if LWIN
static std::wstring FindBash() {
    const wchar_t *cands[] = {L"C:\\Program Files\\Git\\bin\\bash.exe", L"C:\\Program Files (x86)\\Git\\bin\\bash.exe"};
    for (auto c : cands) if (GetFileAttributesW(c) != INVALID_FILE_ATTRIBUTES) return c;
    return L"bash.exe";
}

static void StartInstall() {
    if (g_job.running) return;
    if (g_job.reader.joinable()) g_job.reader.join();
    {
        std::lock_guard<std::mutex> g(g_job.mu);
        g_job.log.clear(); g_job.step = -1; g_job.progress = 0; g_job.fail.clear();
        g_job.finished = g_job.ok = false;
        for (int &s : g_job.step_state) s = ST_PENDING;
    }
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd, wr;
    CreatePipe(&rd, &wr, &sa, 0);
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.hStdOutput = si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.wShowWindow = SW_HIDE;
    std::wstring cmd = L"\"" + FindBash() + L"\" \"" + Wide(Fwd(Narrow((g_root / "tools" / "install.sh").wstring()))) +
                       L"\" \"" + Wide(Fwd(g_set.nsp)) + L"\" \"" + Wide(Fwd(g_set.keys)) + L"\"";
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                        g_root.c_str(), &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr);
        JobLine("@fail impossible de lancer bash (Git for Windows est nécessaire)");
        g_job.finished = true;
        return;
    }
    // every process of the pipeline (bash, python, clang) belongs to one job object: Annuler stops them all
    g_job.job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(g_job.job, JobObjectExtendedLimitInformation, &li, sizeof li);
    AssignProcessToJobObject(g_job.job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(wr);
    g_job.proc = pi.hProcess;
    g_job.running = true;
    g_job.reader = std::thread([rd] {
        std::string acc;
        char buf[4096];
        DWORD n;
        while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) {
            acc.append(buf, n);
            size_t p;
            while ((p = acc.find('\n')) != std::string::npos) {
                std::string l = acc.substr(0, p);
                if (!l.empty() && l.back() == '\r') l.pop_back();
                JobLine(l);
                acc.erase(0, p + 1);
            }
        }
        if (!acc.empty()) JobLine(acc);
        CloseHandle(rd);
        WaitForSingleObject(g_job.proc, INFINITE);
        {
            std::lock_guard<std::mutex> g(g_job.mu);
            if (!g_job.ok && g_job.fail.empty()) {
                g_job.fail = "interrompu";
                if (g_job.step >= 0) g_job.step_state[g_job.step] = ST_FAILED;
            }
            g_job.finished = true;
        }
        CloseHandle(g_job.proc); g_job.proc = nullptr;
        g_job.running = false;
    });
}
static void CancelInstall() {
    if (g_job.running && g_job.job) TerminateJobObject(g_job.job, 1);
}

// ------------------------------------------------------------------------------------------------ updates
// The project folder is a git clone of the private GitHub repository. At start the launcher runs git fetch in the
// background; when commits are waiting, the home page offers "Mettre à jour", which starts tools/update.sh (pull,
// rebuild the launcher, reopen it with --after-update, which then runs the installation again) and closes the launcher.
struct Update {
    std::atomic<int> state{0};      // 0 checking, 1 update available, 2 up to date, -1 no git clone or no network
    int count = 0;
    std::vector<std::string> titles;
    bool failed = false;            // --update-failed: tools/update.sh could not finish (work/update.log)
    bool after = false;             // --after-update: run the installation once the window is up
    std::thread th;
} g_upd;
static std::string RunCapture(std::wstring cmd) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return "";
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr; si.hStdError = nullptr; si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::string out;
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, g_root.c_str(), &si, &pi)) {
        CloseHandle(wr);
        char buf[4096]; DWORD n;
        while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) out.append(buf, n);
        WaitForSingleObject(pi.hProcess, 60000);
        DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        if (code) out = "\x01";     // failure marker
    } else CloseHandle(wr);
    CloseHandle(rd);
    return out;
}
// git.exe of Git for Windows: right after its installation it is not on the PATH of the processes already running
static std::wstring GitCmd(const wchar_t *args) {
    const wchar_t *cands[] = {L"C:\\Program Files\\Git\\cmd\\git.exe", L"C:\\Program Files (x86)\\Git\\cmd\\git.exe"};
    for (auto c : cands) if (GetFileAttributesW(c) != INVALID_FILE_ATTRIBUTES) return L"\"" + std::wstring(c) + L"\" " + args;
    return std::wstring(L"git ") + args;
}
static void CheckUpdate() {
    std::error_code ec;
    if (!fs::exists(g_root / ".git", ec)) { g_upd.state = -1; return; }
    g_upd.th = std::thread([] {
        if (RunCapture(GitCmd(L"fetch -q")) == "\x01") { g_upd.state = -1; return; }
        std::string n = RunCapture(GitCmd(L"rev-list --count HEAD..@{u}"));
        int count = n == "\x01" ? 0 : atoi(n.c_str());
        if (count > 0) {
            std::string log = RunCapture(GitCmd(L"log --format=%s -n 4 HEAD..@{u}"));
            size_t a = 0, b;
            while ((b = log.find('\n', a)) != std::string::npos) { g_upd.titles.push_back(log.substr(a, b - a)); a = b + 1; }
            g_upd.count = count;
        }
        g_upd.state = count > 0 ? 1 : 2;
    });
}
static void StartUpdate() {
    std::wstring cmd = L"\"" + FindBash() + L"\" \"" + Wide(Fwd(Narrow((g_root / "tools" / "update.sh").wstring()))) +
                       L"\" " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    // not in a job object: it must outlive the launcher, which closes right after
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB, nullptr,
                       g_root.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        PostQuitMessage(0);
    }
}
#else
// macOS test build: the installation is a simulation (no bash, no NSP, no keys read) and "Jouer" starts nothing
static std::atomic<bool> g_sim_cancel{false};
static void StartInstall() {
    if (g_job.running) return;
    if (g_job.reader.joinable()) g_job.reader.join();
    {
        std::lock_guard<std::mutex> g(g_job.mu);
        g_job.log.clear(); g_job.step = -1; g_job.progress = 0; g_job.fail.clear();
        g_job.finished = g_job.ok = false;
        for (int &s : g_job.step_state) s = ST_PENDING;
    }
    g_sim_cancel = false;
    g_job.running = true;
    g_job.reader = std::thread([] {
        JobLine("Mode test macOS : simulation, aucun fichier n'est lu ni écrit");
        for (int st = 0; st < 4 && !g_sim_cancel; st++) {
            JobLine("@step " + std::to_string(st + 1) + " " + STEP_TITLE[st]);
            for (int p = 0; p <= 100 && !g_sim_cancel; p += 4) {
                JobLine("@progress " + std::to_string(p));
                if (p % 20 == 0) JobLine("étape " + std::to_string(st + 1) + " : " + std::to_string(p) + " %");
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
            }
        }
        if (g_sim_cancel) JobLine("@fail annulé");
        else { JobLine("@done"); g_sim_built = true; }
        {
            std::lock_guard<std::mutex> g(g_job.mu);
            g_job.finished = true;
        }
        g_job.running = false;
    });
}
static void CancelInstall() { g_sim_cancel = true; }
#endif

// ------------------------------------------------------------------------------------------------ game process
#if LWIN
static HANDLE g_game;
// room server started from the "En ligne" page: py -3 tools/room_server.py, output in work/room.log. It runs in a job
// object that kills it (and the python.exe the py launcher starts) when the launcher closes or "Fermer la room" is used.
static HANDLE g_room_job;
static bool RoomRunning() {
    if (!g_room_job) return false;
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION ai{};
    if (QueryInformationJobObject(g_room_job, JobObjectBasicAccountingInformation, &ai, sizeof ai, nullptr) && ai.ActiveProcesses == 0) {
        CloseHandle(g_room_job); g_room_job = nullptr;
    }
    return g_room_job != nullptr;
}
static void StopRoom() { if (g_room_job) { TerminateJobObject(g_room_job, 0); CloseHandle(g_room_job); g_room_job = nullptr; } }
static bool StartRoom() {
    if (RoomRunning()) return true;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE log = CreateFileW((g_root / "work" / "room.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log == INVALID_HANDLE_VALUE) return false;
    std::wstring cmd = L"py -3 -u \"" + (g_root / "tools" / "room_server.py").wstring() + L"\"";
    if (g_set.room_public) {
        std::string name = g_set.room_name.empty() ? (g_set.nick.empty() ? "Room" : "Room de " + g_set.nick) : g_set.room_name;
        for (char &ch : name) if (ch == '"') ch = '\'';
        cmd += L" --public \"" + Wide(name) + L"\" --version " + (g_set.version == 1 && V13Built() ? L"13.0.5" : L"1.0.0") +
               L" --lobby \"" + Wide(LobbyUrl()) + L"\"";
    }
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nullptr; si.hStdOutput = si.hStdError = log;
    PROCESS_INFORMATION pi{};
    bool ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                             g_root.c_str(), &si, &pi);
    CloseHandle(log);
    if (!ok) return false;
    g_room_job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(g_room_job, JobObjectExtendedLimitInformation, &li, sizeof li);
    AssignProcessToJobObject(g_room_job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return true;
}
// ---- public rooms: GET <lobby>/rooms (WinHTTP) and a TCP connect to each room for its ping, in a background thread
struct PubRoom { std::string name, address, version; int players = 0, salons = 0, ping = -1; bool reachable = false; };
struct Lobby {
    std::mutex mu;
    std::vector<PubRoom> rooms;
    std::atomic<int> state{0};      // 0 never loaded, 1 loaded, -1 list unreachable
    std::atomic<bool> busy{false};
    double last = -100;
} g_lobby;
static std::string HttpGet(const std::string &url, bool *ok) {
    *ok = false;
    std::string out;
    std::wstring wurl = Wide(url);
    wchar_t host[256], path[2048];
    URL_COMPONENTS uc{sizeof uc};
    uc.lpszHostName = host; uc.dwHostNameLength = 256; uc.lpszUrlPath = path; uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) return out;
    HINTERNET ses = WinHttpOpen(L"Twilight-launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return out;
    WinHttpSetTimeouts(ses, 5000, 5000, 5000, 5000);
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    if (req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(req, nullptr)) {
        DWORD status = 0, sz = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                            WINHTTP_NO_HEADER_INDEX);
        char buf[4096]; DWORD n;
        while (WinHttpReadData(req, buf, sizeof buf, &n) && n && out.size() < (1u << 20)) out.append(buf, n);
        *ok = status == 200;
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return out;
}
// the list is an array of flat objects: strings (with \" \\ \uXXXX escapes), numbers and booleans
static std::vector<PubRoom> ParseRooms(const std::string &js) {
    std::vector<PubRoom> out;
    size_t i = 0, n = js.size();
    auto ws = [&] { while (i < n && isspace((unsigned char)js[i])) i++; };
    auto str = [&]() {
        std::string v;
        if (i >= n || js[i] != '"') return v;
        for (i++; i < n && js[i] != '"'; i++) {
            if (js[i] != '\\' || i + 1 >= n) { v += js[i]; continue; }
            char e = js[++i];
            if (e == 'u' && i + 4 < n) {
                unsigned cp = (unsigned)strtoul(js.substr(i + 1, 4).c_str(), nullptr, 16); i += 4;
                if (cp < 0x80) v += (char)cp;
                else if (cp < 0x800) { v += (char)(0xC0 | cp >> 6); v += (char)(0x80 | (cp & 63)); }
                else { v += (char)(0xE0 | cp >> 12); v += (char)(0x80 | (cp >> 6 & 63)); v += (char)(0x80 | (cp & 63)); }
            } else v += e == 'n' ? '\n' : e == 't' ? '\t' : e;
        }
        i++;
        return v;
    };
    ws();
    if (i >= n || js[i] != '[') return out;
    i++;
    while (i < n) {
        ws();
        if (i < n && js[i] == ',') { i++; continue; }
        if (i >= n || js[i] != '{') break;
        i++;
        PubRoom r;
        while (i < n) {
            ws();
            if (js[i] == ',') { i++; continue; }
            if (js[i] == '}') { i++; break; }
            std::string k = str();
            ws(); if (i < n && js[i] == ':') i++; ws();
            std::string v;
            if (i < n && js[i] == '"') v = str();
            else { size_t a = i; while (i < n && js[i] != ',' && js[i] != '}') i++; v = js.substr(a, i - a); while (!v.empty() && isspace((unsigned char)v.back())) v.pop_back(); }
            if (k == "name") r.name = v;
            else if (k == "address") r.address = v;
            else if (k == "version") r.version = v;
            else if (k == "players") r.players = atoi(v.c_str());
            else if (k == "salons") r.salons = atoi(v.c_str());
            else if (k == "reachable") r.reachable = v == "true";
        }
        if (!r.address.empty() && out.size() < 200) out.push_back(r);
    }
    return out;
}
// TCP connect time to "ip:port" or "[ipv6]:port", -1 when it does not answer within 1.5 s
static int TcpPing(const std::string &address) {
    static bool wsa = [] { WSADATA d; return WSAStartup(MAKEWORD(2, 2), &d) == 0; }();
    if (!wsa) return -1;
    std::string host = address, port = "41414";
    size_t c = address.rfind(':');
    if (!address.empty() && address[0] == '[') { size_t e = address.find(']'); host = address.substr(1, e - 1); if (e + 1 < address.size()) port = address.substr(e + 2); }
    else if (c != std::string::npos) { host = address.substr(0, c); port = address.substr(c + 1); }
    addrinfo hints{}, *ai = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &ai) || !ai) return -1;
    SOCKET sk = socket(ai->ai_family, SOCK_STREAM, IPPROTO_TCP);
    int ms = -1;
    if (sk != INVALID_SOCKET) {
        u_long nb = 1; ioctlsocket(sk, FIONBIO, &nb);
        auto t0 = std::chrono::steady_clock::now();
        connect(sk, ai->ai_addr, (int)ai->ai_addrlen);
        fd_set w, e; FD_ZERO(&w); FD_ZERO(&e); FD_SET(sk, &w); FD_SET(sk, &e);
        timeval tv{1, 500000};
        if (select(0, nullptr, &w, &e, &tv) == 1 && FD_ISSET(sk, &w))
            ms = (int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        closesocket(sk);
    }
    freeaddrinfo(ai);
    return ms;
}
static void RefreshLobby() {
    if (g_lobby.busy.exchange(true)) return;
    g_lobby.last = ImGui::GetTime();
    std::string url = LobbyUrl();
    std::thread([url] {
        bool ok = false;
        std::string js = HttpGet(url + "/rooms", &ok);
        std::vector<PubRoom> rooms = ok ? ParseRooms(js) : std::vector<PubRoom>();
        for (auto &r : rooms) r.ping = r.reachable ? TcpPing(r.address) : -1;
        {
            std::lock_guard<std::mutex> g(g_lobby.mu);
            if (ok) g_lobby.rooms = rooms;
        }
        g_lobby.state = ok ? 1 : -1;
        g_lobby.busy = false;
    }).detach();
}
static bool GameRunning() {
    if (g_game && WaitForSingleObject(g_game, 0) == WAIT_OBJECT_0) { CloseHandle(g_game); g_game = nullptr; }
    return g_game != nullptr;
}
static void LaunchGame() {
    if (GameRunning()) return;
    static const int fps[3] = {60, 120, 144};
    SetEnvironmentVariableW(L"SSBU_SCALE", std::to_wstring(g_set.scale).c_str());
    SetEnvironmentVariableW(L"SSBU_FULLSCREEN", g_set.fullscreen ? L"1" : L"0");
    SetEnvironmentVariableW(L"SSBU_VSYNC", g_set.vsync ? L"1" : L"0");
    SetEnvironmentVariableW(L"SSBU_CINEMA", g_set.cinema ? L"1" : L"0");
    SetEnvironmentVariableW(L"SSBU_FPS", std::to_wstring(fps[g_set.fps]).c_str());
    SetEnvironmentVariableW(L"SSBU_VERBOSE", g_set.debug_log ? L"1" : nullptr);
    SetEnvironmentVariableW(L"SSBU_LANG", k_lang_codes[g_set.lang]);
    SetEnvironmentVariableW(L"SSBU_GAME_FONT", k_font_values[g_set.font]);
    // online play: the room of this PC when it is open and no other address is typed on the "En ligne" page
    std::string room = RoomRunning() && g_set.room.empty() ? "127.0.0.1:41414" : g_set.room;
    SetEnvironmentVariableW(L"SSBU_ROOM", room.empty() ? nullptr : Wide(room).c_str());
    SetEnvironmentVariableW(L"SSBU_NICK", g_set.nick.empty() ? nullptr : Wide(g_set.nick).c_str());
    std::wstring exe = (BuildDir() / "ssbu.exe").wstring();
    std::wstring cmd = L"\"" + exe + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, g_root.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        g_game = pi.hProcess;
    }
}
#else
// test build: nothing is started; "Jouer" only shows the running state for three seconds
static double g_sim_play = -100;
static bool GameRunning() { return ImGui::GetTime() - g_sim_play < 3.0; }
static void LaunchGame() { g_sim_play = ImGui::GetTime(); }
struct Update { std::atomic<int> state{-1}; int count = 0; std::vector<std::string> titles; bool failed = false, after = false; } g_upd;
static void CheckUpdate() {}
static void StartUpdate() {}
struct PubRoom { std::string name, address, version; int players = 0, salons = 0, ping = -1; bool reachable = false; };
struct Lobby { std::mutex mu; std::vector<PubRoom> rooms; std::atomic<int> state{-1}; std::atomic<bool> busy{false}; double last = -100; } g_lobby;
static void RefreshLobby() { g_lobby.last = ImGui::GetTime(); }
static bool g_sim_room;  // test build: the room button only toggles this
static bool RoomRunning() { return g_sim_room; }
static bool StartRoom() { return g_sim_room = true; }
static void StopRoom() { g_sim_room = false; }
#endif

// ------------------------------------------------------------------------------------------------ helpers
#if !LWIN
static std::string PickFile(const wchar_t *title, const wchar_t *, const wchar_t *) { return MacPickFile(Narrow(title).c_str()); }
static void OpenFolder(const fs::path &p) {
    std::error_code ec;
    fs::create_directories(p, ec);
    MacOpenFolder(p.string());
}
#else
static std::string PickFile(const wchar_t *title, const wchar_t *filter_name, const wchar_t *filter) {
    std::string out;
    IFileOpenDialog *dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return out;
    COMDLG_FILTERSPEC spec[2] = {{filter_name, filter}, {L"Tous les fichiers", L"*.*"}};
    dlg->SetFileTypes(2, spec);
    dlg->SetTitle(title);
    if (SUCCEEDED(dlg->Show(g_hwnd))) {
        IShellItem *it = nullptr;
        if (SUCCEEDED(dlg->GetResult(&it))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) { out = Narrow(p); CoTaskMemFree(p); }
            it->Release();
        }
    }
    dlg->Release();
    return out;
}
static void OpenFolder(const fs::path &p) {
    std::error_code ec;
    fs::create_directories(p, ec);
    ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}
#endif

// smoothed value keyed by id, for hover / selection fades
static float Anim(ImGuiID id, float target, float speed = 14.f) {
    ImGuiStorage *st = ImGui::GetStateStorage();
    float v = st->GetFloat(id, target);
    v += (target - v) * (1.f - expf(-speed * ImGui::GetIO().DeltaTime));
    if (fabsf(target - v) < 0.001f) v = target;
    st->SetFloat(id, v);
    return v;
}
static void TextAt(ImDrawList *dl, ImFont *f, ImVec2 p, ImU32 col, const char *s) { dl->AddText(f, f->FontSize, p, col, s); }
static ImVec2 TextSize(ImFont *f, const char *s) { return f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, s); }
static void Hand() { ImGui::SetMouseCursor(ImGuiMouseCursor_Hand); }
// keeps the end of a path, which is the informative part: "…\Switch\SSBU v0.nsp"
static std::string FitTail(ImFont *f, const std::string &s, float maxw) {
    if (TextSize(f, s.c_str()).x <= maxw) return s;
    for (size_t i = 1; i < s.size(); i++) {
        if ((s[i] & 0xC0) == 0x80) continue;
        std::string t = "…" + s.substr(i);
        if (TextSize(f, t.c_str()).x <= maxw) return t;
    }
    return "…";
}

// press state of every control: a slight scale down around the centre
static void Pressed(ImGuiID id, ImVec2 p, ImVec2 size, bool active, ImVec2 *a, ImVec2 *b) {
    float s = 1.f - 0.02f * Anim(id + 7, active ? 1.f : 0.f, 25.f);
    ImVec2 c(p.x + size.x * 0.5f, p.y + size.y * 0.5f);
    *a = ImVec2(c.x - size.x * 0.5f * s, c.y - size.y * 0.5f * s);
    *b = ImVec2(c.x + size.x * 0.5f * s, c.y + size.y * 0.5f * s);
}
// the one ember action of a page; `play` puts the label left and a play triangle right
static bool PrimaryButton(const char *id, const char *label, ImVec2 size, bool enabled = true, bool play = false) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool pressed = ImGui::InvisibleButton(id, size) && enabled;
    ImGuiID gid = ImGui::GetItemID();
    float h = Anim(gid, enabled && ImGui::IsItemHovered() ? 1.f : 0.f);
    ImVec2 a, b;
    Pressed(gid, p, size, enabled && ImGui::IsItemActive(), &a, &b);
    dl->AddRectFilled(a, b, enabled ? U(Mix(C_ACC, C_ACC_HI, h)) : U(C_LINE), px(6));
    ImU32 tc = enabled ? U(C_ON_ACC) : U(C_MUTED);
    ImVec2 ls = TextSize(F_BUTTON, label);
    float cy = (a.y + b.y) * 0.5f;
    if (play) {
        float pad = px(20), t = px(7);
        TextAt(dl, F_BUTTON, ImVec2(a.x + pad, cy - ls.y * 0.5f), tc, label);
        float x = b.x - pad - t * 1.4f;
        dl->AddTriangleFilled(ImVec2(x, cy - t), ImVec2(x + t * 1.4f, cy), ImVec2(x, cy + t), tc);
    } else {
        TextAt(dl, F_BUTTON, ImVec2((a.x + b.x - ls.x) * 0.5f, cy - ls.y * 0.5f), tc, label);
    }
    if (enabled && ImGui::IsItemHovered()) Hand();
    return pressed;
}
// secondary action: transparent, control-border hairline, raised surface on hover
static bool GhostButton(const char *id, const char *label, ImVec2 size) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool pressed = ImGui::InvisibleButton(id, size);
    ImGuiID gid = ImGui::GetItemID();
    float h = Anim(gid, ImGui::IsItemHovered() ? 1.f : 0.f);
    ImVec2 a, b;
    Pressed(gid, p, size, ImGui::IsItemActive(), &a, &b);
    if (h > 0.f) dl->AddRectFilled(a, b, U(C_RAISED, h), px(6));
    dl->AddRect(a, b, U(Mix(C_EDGE, C_MUTED, h * 0.5f)), px(6), 0, 1.f);
    ImVec2 ls = TextSize(F_SEMI, label);
    TextAt(dl, F_SEMI, ImVec2((a.x + b.x - ls.x) * 0.5f, (a.y + b.y - ls.y) * 0.5f), U(C_TEXT), label);
    if (ImGui::IsItemHovered()) Hand();
    return pressed;
}
// checkbox with its state written next to it in mono
static bool Toggle(const char *id, bool *v, const char *on, const char *off) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float box = px(18), gap = px(12), h = px(28);
    float w = box + gap + std::max(TextSize(F_MONO, on).x, TextSize(F_MONO, off).x);
    bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (pressed) *v = !*v;
    float hov = Anim(ImGui::GetItemID(), ImGui::IsItemHovered() ? 1.f : 0.f);
    ImVec2 a(p.x, p.y + (h - box) * 0.5f), b(a.x + box, a.y + box);
    if (*v) {
        dl->AddRectFilled(a, b, U(Mix(C_ACC, C_ACC_HI, hov)), px(4));
        ImVec2 pts[3] = {ImVec2(a.x + box * 0.24f, a.y + box * 0.52f), ImVec2(a.x + box * 0.43f, a.y + box * 0.70f),
                         ImVec2(a.x + box * 0.77f, a.y + box * 0.32f)};
        dl->AddPolyline(pts, 3, U(C_ON_ACC), 0, px(2));
    } else {
        if (hov > 0.f) dl->AddRectFilled(a, b, U(C_RAISED, hov), px(4));
        dl->AddRect(a, b, U(Mix(C_EDGE, C_MUTED, hov)), px(4), 0, 1.f);
    }
    TextAt(dl, F_MONO, ImVec2(b.x + gap, p.y + (h - F_MONO->FontSize) * 0.5f), U(*v ? C_TEXT : C_TEXT2), *v ? on : off);
    if (ImGui::IsItemHovered()) Hand();
    return pressed;
}
// joined segments in mono; the selected one is filled with the accent
static float SegWidth(int n, float item_w) { return n * item_w - (n - 1) * 1.f; }
static bool Segmented(const char *id, int *v, const char *const *items, int n, float item_w) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImGui::PushID(id);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float h = px(40), r = px(6);
    bool changed = false;
    auto flags = [n](int i) {
        return n == 1 ? ImDrawFlags_RoundCornersAll : i == 0 ? ImDrawFlags_RoundCornersLeft
               : i == n - 1 ? ImDrawFlags_RoundCornersRight : ImDrawFlags_RoundCornersNone;
    };
    for (int i = 0; i < n; i++) {
        ImVec2 q(p.x + i * (item_w - 1.f), p.y), b(q.x + item_w, q.y + h);
        ImGui::SetCursorScreenPos(q);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("seg", ImVec2(item_w, h))) { *v = i; changed = true; }
        float hov = Anim(ImGui::GetItemID(), ImGui::IsItemHovered() ? 1.f : 0.f);
        if (ImGui::IsItemHovered()) Hand();
        ImGui::PopID();
        if (i == *v) continue;  // drawn last, over its neighbours' borders
        if (hov > 0.f) dl->AddRectFilled(q, b, U(C_RAISED, hov), r, flags(i));
        dl->AddRect(q, b, U(C_EDGE), r, flags(i), 1.f);
        ImVec2 ts = TextSize(F_MONO, items[i]);
        TextAt(dl, F_MONO, ImVec2((q.x + b.x - ts.x) * 0.5f, (q.y + b.y - ts.y) * 0.5f), U(C_TEXT2), items[i]);
    }
    if (*v >= 0 && *v < n) {
        ImVec2 q(p.x + *v * (item_w - 1.f), p.y), b(q.x + item_w, q.y + h);
        dl->AddRectFilled(q, b, U(C_ACC), r, flags(*v));
        ImVec2 ts = TextSize(F_MONO, items[*v]);
        TextAt(dl, F_MONO, ImVec2((q.x + b.x - ts.x) * 0.5f, (q.y + b.y - ts.y) * 0.5f), U(C_ON_ACC), items[*v]);
    }
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h));
    ImGui::Dummy(ImVec2(SegWidth(n, item_w), 0));
    ImGui::PopID();
    return changed;
}
// drop-down for long lists (languages, fonts)
static bool Select(const char *id, int *v, const char *const *items, int n, float w) {
    bool changed = false;
    ImGui::SetNextItemWidth(w);
    ImGui::PushFont(F_BODY);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(12), (px(40) - F_BODY->FontSize) * 0.5f));
    if (ImGui::BeginCombo(id, items[*v])) {
        for (int i = 0; i < n; i++) {
            bool sel = *v == i;
            if (ImGui::Selectable(items[i], sel, 0, ImVec2(0, px(32)))) { *v = i; changed = true; }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) Hand();
    ImGui::PopStyleVar();
    ImGui::PopFont();
    return changed;
}
// 3 px bar, square ends, accent fill on a hairline track
static void ProgressBar(ImVec2 size, float t, bool indeterminate = false) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos(), b(p.x + size.x, p.y + size.y);
    dl->AddRectFilled(p, b, U(C_LINE));
    if (indeterminate) {
        float x = fmodf((float)ImGui::GetTime() * 0.8f, 1.4f) - 0.4f;
        ImVec2 a(p.x + std::max(0.f, x) * size.x, p.y), e(p.x + std::min(1.f, x + 0.4f) * size.x, b.y);
        if (e.x > a.x) dl->AddRectFilled(a, e, U(C_ACC));
    } else if (t > 0.f) {
        dl->AddRectFilled(p, ImVec2(p.x + size.x * std::min(t, 1.f), b.y), U(C_ACC));
    }
    ImGui::Dummy(size);
}
static void Note(const char *text) {
    ImGui::PushFont(F_SMALL);
    ImGui::PushStyleColor(ImGuiCol_Text, C_MUTED);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}
static void Kicker(const char *text, ImVec4 col = C_MUTED) {
    ImGui::PushFont(F_MONO_S);
    ImGui::TextColored(col, "%s", text);
    ImGui::PopFont();
}
static bool TextLink(const char *id, ImFont *f, ImVec2 pos, const char *label) {
    ImVec2 ts = TextSize(f, label);
    ImGui::SetCursorScreenPos(pos);
    bool pr = ImGui::InvisibleButton(id, ts);
    bool hov = ImGui::IsItemHovered();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    TextAt(dl, f, pos, U(hov ? C_TEXT : C_TEXT2), label);
    dl->AddLine(ImVec2(pos.x, pos.y + ts.y), ImVec2(pos.x + ts.x, pos.y + ts.y), U(hov ? C_TEXT : C_EDGE), 1.f);
    if (hov) Hand();
    return pr;
}
// panels: bordered (K_PANEL), log console (K_CONSOLE) or no chrome at all (K_FLAT)
enum { K_PANEL, K_FLAT, K_CONSOLE };
static void CardBegin(const char *id, ImVec2 size, int kind = K_PANEL) {
    bool border = kind != K_FLAT;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kind == K_CONSOLE ? C_CONSOLE : ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Border, C_LINE);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, px(8));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, border ? 1.f : 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, kind == K_FLAT ? ImVec2(0, 0) : ImVec2(px(16), px(16)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, kind == K_CONSOLE ? ImVec2(px(8), px(4)) : ImVec2(px(12), px(12)));
    ImGuiChildFlags cf = ImGuiChildFlags_AlwaysUseWindowPadding | (border ? ImGuiChildFlags_Borders : 0);
    if (size.y == 0) cf |= ImGuiChildFlags_AutoResizeY;
    ImGuiWindowFlags wf = kind == K_CONSOLE ? 0 : ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    ImGui::BeginChild(id, size, cf, wf);
}
static void CardEnd() {
    ImGui::EndChild();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor(2);
}
// mono kicker, page title, optional caption; returns the bottom of the title (to align a header action)
static float PageHeader(const char *title, const char *sub, const char *kicker = nullptr, ImVec4 kcol = C_MUTED) {
    if (kicker) Kicker(kicker, kcol);
    ImGui::PushFont(F_H2);
    ImGui::TextColored(C_TEXT, "%s", title);
    ImGui::PopFont();
    float bottom = ImGui::GetItemRectMax().y;
    if (sub) Note(sub);
    ImGui::Dummy(ImVec2(0, px(8)));
    return bottom;
}
// one settings row: title + caption in a 260 px column, the control (drawn by the caller) in the next column
static const float LABEL_W = 260.f, LABEL_GAP = 32.f;
static void RowLabel(const char *title, const char *desc, float control_h = 40.f) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(12), px(4)));
    ImGui::BeginGroup();
    ImGui::PushFont(F_SEMI);
    ImGui::TextColored(C_TEXT, "%s", title);
    ImGui::PopFont();
    if (desc && *desc) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + px(LABEL_W));
        Note(desc);
        ImGui::PopTextWrapPos();
    }
    ImGui::EndGroup();
    ImGui::PopStyleVar();
    float y0 = ImGui::GetItemRectMin().y, y1 = ImGui::GetItemRectMax().y;
    ImGui::SameLine(0, 0);
    ImGui::SetCursorScreenPos(ImVec2(p.x + px(LABEL_W + LABEL_GAP), (y0 + y1) * 0.5f - px(control_h) * 0.5f));
}
// hairline with 16 px on both sides (12 of item spacing + 4)
static void Separator() {
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y + px(4)), ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y + px(4)),
                                        U(C_LINE), 1.f);
    ImGui::Dummy(ImVec2(0, px(8)));
}
static std::vector<std::string> ReadLogTail(long long max_bytes) {
    std::vector<std::string> lines;
    FILE *f = OpenPath(BuildDir() / "ssbu.log", "rb");
    if (!f) return lines;
    _fseeki64(f, 0, SEEK_END);
    long long sz = _ftelli64(f), from = std::max(0LL, sz - max_bytes);
    _fseeki64(f, from, SEEK_SET);
    std::string buf(sz - from, 0);
    buf.resize(fread(buf.data(), 1, buf.size(), f));
    fclose(f);
    size_t s = from ? buf.find('\n') + 1 : 0, e;
    while (s && s <= buf.size() && (e = buf.find('\n', s)) != std::string::npos) {
        std::string l = buf.substr(s, e - s);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        lines.push_back(l);
        s = e + 1;
    }
    if (!from) {  // whole file read: the loop above needs s != 0, so redo from the start
        lines.clear();
        s = 0;
        while ((e = buf.find('\n', s)) != std::string::npos) {
            std::string l = buf.substr(s, e - s);
            if (!l.empty() && l.back() == '\r') l.pop_back();
            lines.push_back(l);
            s = e + 1;
        }
    }
    return lines;
}
static ImVec4 LogColor(const std::string &l) {
    if (l.find("PANIC") != std::string::npos || l.find("rror") != std::string::npos || l.rfind("Échec", 0) == 0) return C_BAD;
    if (l.rfind("──", 0) == 0) return C_TEXT;
    return C_MUTED;
}

// ------------------------------------------------------------------------------------------------ pages
static int g_page = 0;
static bool g_demo = false;

static void PageHome() {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float W = ImGui::GetContentRegionAvail().x;
    bool installing = g_job.running, ready = g_st.exe && !installing, running = GameRunning();
    ImVec2 p = ImGui::GetCursorScreenPos();
    p.y += px(32);

    // status lamp: the accent marks the state only when the game can run
    const char *state = running ? "Jeu lancé" : ready ? (LWIN ? "Prêt · Windows x64" : "Prêt · test macOS") : installing ? "Installation en cours" : "Installation requise";
    ImVec4 sc = ready || running ? C_ACC : C_MUTED;
    float y = p.y;
    dl->AddRectFilled(ImVec2(p.x, y + (F_MONO->FontSize - px(8)) * 0.5f), ImVec2(p.x + px(8), y + (F_MONO->FontSize + px(8)) * 0.5f), U(sc));
    TextAt(dl, F_MONO, ImVec2(p.x + px(16), y), U(sc), state);
    y += F_MONO->FontSize + px(12);
    TextAt(dl, F_H1, ImVec2(p.x, y), U(C_TEXT), "Super Smash Bros.");
    y += F_H1->FontSize * 1.06f;
    TextAt(dl, F_H1, ImVec2(p.x, y), U(C_TEXT), "Ultimate");
    y += F_H1->FontSize * 1.06f + px(12);
    TextAt(dl, F_BODY, ImVec2(p.x, y), U(C_TEXT2), "Reconstruit sur ce PC depuis ton dump et tes clés");
    float text_bottom = y + F_BODY->FontSize;

    // the one primary action, right, its hint aligned with the last line of text
    float bw = px(220), bh = px(48);
    const char *hint = ready ? "Entrée lance le jeu" : installing ? "Suis la progression dans Installation" : "Choisis ton .nsp et tes clés";
    ImVec2 hs = TextSize(F_MONO_S, hint);
    float by = text_bottom - hs.y - px(12) - bh;
    ImGui::SetCursorScreenPos(ImVec2(p.x + W - bw, by));
    const char *label = running ? "En cours" : ready ? "Jouer" : installing ? "Installation…" : "Installer";
    bool go = PrimaryButton("##play", label, ImVec2(bw, bh), !running && !installing, ready);
    if (ready && !running && ImGui::IsKeyPressed(ImGuiKey_Enter, false) && !ImGui::GetIO().WantTextInput) go = true;
    if (go) {
        if (ready) LaunchGame();
        else g_page = 1;
    }
    TextAt(dl, F_MONO_S, ImVec2(p.x + W - hs.x, text_bottom - hs.y), U(C_MUTED), hint);

    y = text_bottom + px(32);
    dl->AddLine(ImVec2(p.x, y), ImVec2(p.x + W, y), U(C_LINE), 1.f);
    if (g_upd.state == 1 || g_upd.failed) {
        float sh = px(72);
        char head[64];
        if (g_upd.failed) snprintf(head, sizeof head, "La mise à jour a échoué");
        else snprintf(head, sizeof head, "Mise à jour disponible · %d changement%s", g_upd.count, g_upd.count > 1 ? "s" : "");
        TextAt(dl, F_SEMI, ImVec2(p.x, y + px(16)), U(g_upd.failed ? C_BAD : C_TEXT), head);
        std::string sub = g_upd.failed ? std::string("Détails dans work/update.log") : g_upd.titles.empty() ? std::string() : g_upd.titles[0];
        TextAt(dl, F_SMALL, ImVec2(p.x, y + px(16) + F_SEMI->FontSize + px(6)), U(C_MUTED), FitTail(F_SMALL, sub, W - px(220)).c_str());
        if (g_upd.state == 1) {
            float ubw = px(168), ubh = px(40);
            ImGui::SetCursorScreenPos(ImVec2(p.x + W - ubw, y + (sh - ubh) * 0.5f));
            if (GhostButton("##update", running || installing ? "Ferme le jeu d'abord" : "Mettre à jour", ImVec2(ubw, ubh)) && !running && !installing)
                StartUpdate();
        }
        y += sh;
        dl->AddLine(ImVec2(p.x, y), ImVec2(p.x + W, y), U(C_LINE), 1.f);
    }
    y += px(32);

    // two columns: the pipeline on the left, the last session on the right
    float gap = px(40), cw = (W - gap) * 0.5f, rh = px(40);
    float x0 = p.x, x1 = p.x + cw + gap;
    TextAt(dl, F_MONO_S, ImVec2(x0, y), U(C_MUTED), "Pipeline");
    TextAt(dl, F_MONO_S, ImVec2(x1, y), U(C_MUTED), "Dernière session");
    if (TextLink("##fulllog", F_SMALL, ImVec2(x1 + cw - TextSize(F_SMALL, "Journal complet").x, y - px(1)), "Journal complet")) g_page = 6;
    y += F_MONO_S->FontSize + px(12);
    float top = y;

    auto fname = [](const std::string &s, const char *none) {
        if (s.empty()) return std::string(none);
        return Narrow(fs::path(Wide(s)).filename().wstring());
    };
    char mods[32], shaders[32];
    snprintf(mods, sizeof mods, "%d / %d", g_st.modules_built, g_st.modules_total);
    snprintf(shaders, sizeof shaders, "%d", g_st.shaders);
    struct Row { const char *k; std::string v; bool key; } rows[5] = {
        {"Jeu de base", fname(g_set.nsp, "non choisi"), false},
        {"Clés", fname(g_set.keys, "non choisies"), false},
        {"Modules recompilés", mods, true},
        {"Shaders en cache", shaders, false},
        {"Rendu", "Vulkan · " + g_gpu, false},
    };
    for (int i = 0; i < 5; i++) {
        dl->AddLine(ImVec2(x0, y), ImVec2(x0 + cw, y), U(C_LINE), 1.f);
        TextAt(dl, F_BODY, ImVec2(x0, y + (rh - F_BODY->FontSize) * 0.5f), U(C_TEXT), rows[i].k);
        std::string v = FitTail(F_MONO, rows[i].v, cw * 0.55f);
        ImVec2 vs = TextSize(F_MONO, v.c_str());
        TextAt(dl, F_MONO, ImVec2(x0 + cw - vs.x, y + (rh - F_MONO->FontSize) * 0.5f), U(rows[i].key ? C_TEXT : C_TEXT2), v.c_str());
        y += rh;
        if (rows[i].key) {  // the figure that matters gets the accent bar
            float t = g_st.modules_total ? (float)g_st.modules_built / g_st.modules_total : 0.f;
            dl->AddRectFilled(ImVec2(x0, y - px(3)), ImVec2(x0 + cw, y), U(C_LINE));
            dl->AddRectFilled(ImVec2(x0, y - px(3)), ImVec2(x0 + cw * std::min(t, 1.f), y), U(C_ACC));
        }
    }
    dl->AddLine(ImVec2(x0, y), ImVec2(x0 + cw, y), U(C_LINE), 1.f);

    // last session: the tail of ssbu.log, refreshed every few seconds
    static std::vector<std::string> tail;
    static double last = -10;
    if (ImGui::GetTime() - last > 5.0) {
        last = ImGui::GetTime();
        std::vector<std::string> all = ReadLogTail(64 << 10);
        tail.clear();
        for (size_t i = all.size(); i-- > 0 && tail.size() < 9;)
            if (!all[i].empty()) tail.insert(tail.begin(), all[i]);
    }
    ImGui::SetCursorScreenPos(ImVec2(x1, top));
    CardBegin("##session", ImVec2(cw, y - top), K_CONSOLE);
    ImGui::PushFont(F_MONO);
    if (tail.empty()) ImGui::TextColored(C_MUTED, "Pas encore de session : lance le jeu une première fois");
    for (size_t i = 0; i < tail.size(); i++)
        ImGui::TextColored(i + 1 == tail.size() && LogColor(tail[i]).x == C_MUTED.x ? C_TEXT : LogColor(tail[i]), "%s", tail[i].c_str());
    ImGui::PopFont();
    CardEnd();
    ImGui::SetCursorScreenPos(ImVec2(p.x, y));
    ImGui::Dummy(ImVec2(W, 0));
}

// source file as a clickable panel: mono label, the end of the path; a click opens the file picker
static void PathField(const char *id, const char *label, std::string &value, const char *hint, const wchar_t *fname,
                      const wchar_t *filt, float w) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float h = px(64);
    bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
    float hov = Anim(ImGui::GetItemID(), ImGui::IsItemHovered() ? 1.f : 0.f);
    ImVec2 b(p.x + w, p.y + h);
    if (hov > 0.f) dl->AddRectFilled(p, b, U(C_RAISED, hov), px(6));
    dl->AddRect(p, b, U(Mix(C_LINE, C_EDGE, hov)), px(6), 0, 1.f);
    TextAt(dl, F_MONO_S, ImVec2(p.x + px(16), p.y + px(14)), U(C_MUTED), label);
    std::string shown = value.empty() ? std::string(hint) : FitTail(F_MONO, value, w - px(32));
    TextAt(dl, F_MONO, ImVec2(p.x + px(16), p.y + px(14) + F_MONO_S->FontSize + px(8)), U(value.empty() ? C_TEXT2 : C_TEXT), shown.c_str());
    if (ImGui::IsItemHovered()) Hand();
    if (pressed) {
        std::string f = PickFile(Wide(label).c_str(), fname, filt);
        if (!f.empty()) { value = f; SaveSettings(); }
    }
}

static void PageInstall() {
    float W = ImGui::GetContentRegionAvail().x;
    bool running = g_job.running;
    int states[4];
    float progress;
    int step;
    std::string fail;
    {
        std::lock_guard<std::mutex> g(g_job.mu);
        memcpy(states, g_job.step_state, sizeof states);
        progress = g_job.progress; step = g_job.step; fail = g_job.fail;
    }
    if (!running && !g_job.finished) {  // nothing run in this session: show what is already on disk
        states[0] = g_st.exefs ? ST_DONE : ST_PENDING;
        states[1] = g_st.nro_extracted >= 83 ? ST_DONE : ST_PENDING;
        states[2] = g_st.modules_built >= g_st.modules_total ? ST_DONE : ST_PENDING;
        states[3] = g_st.exe ? ST_DONE : ST_PENDING;
    }
    bool can = !g_set.nsp.empty() && !g_set.keys.empty();
    char kick[64];
    ImVec4 kcol = C_MUTED;
    if (running && step >= 0) { snprintf(kick, sizeof kick, "En cours · étape %d sur 4", step + 1); kcol = C_ACC; }
    else if (!fail.empty()) { snprintf(kick, sizeof kick, "Échec : %s", fail.c_str()); kcol = C_BAD; }
    else if (g_st.exe) snprintf(kick, sizeof kick, "Installé · relance pour reconstruire ce qui a changé");
    else if (!can) snprintf(kick, sizeof kick, "Choisis ton jeu et tes clés");
    else snprintf(kick, sizeof kick, "Prêt à installer · de quelques minutes à une heure");

    ImGui::Dummy(ImVec2(0, px(20)));
    float tb = PageHeader("Installation", nullptr, kick, kcol);
    ImVec2 after = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(after.x + W - px(160), tb - px(44)));
    if (running) {
        if (GhostButton("##cancel", "Annuler", ImVec2(px(160), px(44)))) CancelInstall();
    } else if (PrimaryButton("##install", g_st.exe ? "Mettre à jour" : "Installer", ImVec2(px(160), px(44)), can)) {
        StartInstall();
    }
    ImGui::SetCursorScreenPos(after);

    float fw = (W - px(16)) * 0.5f;
    PathField("##nsp", "Jeu de base (.nsp)", g_set.nsp, "Choisir le fichier .nsp", L"Jeu Switch (*.nsp)", L"*.nsp", fw);
    ImGui::SameLine(0, px(16));
    PathField("##keys", "Clés (prod.keys)", g_set.keys, "Choisir prod.keys", L"Clés (*.keys)", L"*.keys", fw);
    ImGui::Dummy(ImVec2(0, px(12)));

    // steps on the left, output on the right
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 s0 = ImGui::GetCursorScreenPos();
    float lw = px(300), gap = px(32), rw = W - lw - gap, num_w = px(48);
    float avail_h = ImGui::GetContentRegionAvail().y - px(24);
    float y = s0.y;
    for (int i = 0; i < 4; i++) {
        dl->AddLine(ImVec2(s0.x, y), ImVec2(s0.x + lw, y), U(C_LINE), 1.f);
        char num[16];
        ImVec4 nc = C_MUTED, tc = C_TEXT2;
        ImFont *tf = F_BODY;
        switch (states[i]) {
        case ST_DONE: snprintf(num, sizeof num, "OK"); break;
        case ST_ACTIVE:
            if (progress > 0.f) snprintf(num, sizeof num, "%d%%", (int)(progress * 100));
            else snprintf(num, sizeof num, "…");
            nc = C_ACC; tc = C_TEXT; tf = F_SEMI; break;
        case ST_FAILED: snprintf(num, sizeof num, "ERR"); nc = C_BAD; tc = C_BAD; break;
        default: snprintf(num, sizeof num, "%02d", i + 1); tc = C_MUTED; break;
        }
        float rh = px(44);
        TextAt(dl, F_MONO, ImVec2(s0.x, y + (rh - F_MONO->FontSize) * 0.5f), U(nc), num);
        TextAt(dl, tf, ImVec2(s0.x + num_w, y + (rh - tf->FontSize) * 0.5f), U(tc), STEP_TITLE[i]);
        y += rh;
        if (states[i] == ST_ACTIVE) {
            ImGui::SetCursorScreenPos(ImVec2(s0.x + num_w, y));
            ProgressBar(ImVec2(lw - num_w, px(3)), progress, progress <= 0.f);
            float wrap = lw - num_w;
            ImVec2 ds = F_SMALL->CalcTextSizeA(F_SMALL->FontSize, FLT_MAX, wrap, STEP_DESC[i]);
            dl->AddText(F_SMALL, F_SMALL->FontSize, ImVec2(s0.x + num_w, y + px(12)), U(C_MUTED), STEP_DESC[i], nullptr, wrap);
            y += px(12) + ds.y + px(16);
        }
    }
    dl->AddLine(ImVec2(s0.x, y), ImVec2(s0.x + lw, y), U(C_LINE), 1.f);

    float rx = s0.x + lw + gap;
    TextAt(dl, F_MONO_S, ImVec2(rx, s0.y), U(C_MUTED), "Sortie");
    float ctop = s0.y + F_MONO_S->FontSize + px(12);
    float note_h = F_SMALL->FontSize + px(12);
    ImGui::SetCursorScreenPos(ImVec2(rx, ctop));
    CardBegin("##log", ImVec2(rw, std::max(px(160), s0.y + avail_h - ctop - note_h)), K_CONSOLE);
    ImGui::PushFont(F_MONO);
    {
        std::lock_guard<std::mutex> g(g_job.mu);
        if (g_job.log.empty()) ImGui::TextColored(C_MUTED, "La sortie de l'installation s'affichera ici");
        ImGuiListClipper clip;
        clip.Begin((int)g_job.log.size());
        while (clip.Step())
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; i++) ImGui::TextColored(LogColor(g_job.log[i]), "%s", g_job.log[i].c_str());
        if (running && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - px(40)) ImGui::SetScrollHereY(1.f);
    }
    ImGui::PopFont();
    CardEnd();
    ImGui::SetCursorScreenPos(ImVec2(rx, ImGui::GetItemRectMax().y + px(12)));
    Note("Les étapes déjà faites sont sautées si tu relances");
}

static void PageGraphics() {
    ImGui::Dummy(ImVec2(0, px(20)));
    PageHeader("Graphismes", "Appliqué au prochain lancement", "Enregistré automatiquement");
    Separator();
    static const char *versions[2] = {"1.0.0", "13.0.5"};
    RowLabel("Version du jeu", V13Built() ? "13.0.5 : mise à jour appliquée sur le jeu de base"
                                          : "13.0.5 pas encore compilée (v13/work/build)");
    if (Segmented("version", &g_set.version, versions, 2, px(96))) SaveSettings();
    Separator();
    static const char *scales[4] = {"1080p", "1440p", "4K", "5K"};
    int sc = g_set.scale - 1;
    RowLabel("Résolution interne", "Pas encore prise en charge : le jeu rend toujours en 1080p");
    if (Segmented("scale", &sc, scales, 4, px(72))) { g_set.scale = sc + 1; SaveSettings(); }
    Separator();
    static const char *fps[3] = {"60", "120", "144"};
    RowLabel("Images par seconde", "Pas encore pris en charge : le jeu tourne à 60 images par seconde");
    if (Segmented("fps", &g_set.fps, fps, 3, px(64))) SaveSettings();
    Separator();
    RowLabel("Synchronisation verticale", "Pas encore prise en charge : l'affichage suit toujours Windows", 28.f);
    if (Toggle("##vs", &g_set.vsync, "Activée", "Désactivée")) SaveSettings();
    Separator();
    RowLabel("Plein écran", "Occupe tout l'écran au lancement, F11 ou Alt+Entrée pour basculer", 28.f);
    if (Toggle("##fs", &g_set.fullscreen, "Activé", "Désactivé")) SaveSettings();
    Separator();
    RowLabel("Mode cinéma", "Couleurs plus chaudes et plus contrastées, léger vignettage", 28.f);
    if (Toggle("##cin", &g_set.cinema, "Activé", "Désactivé")) SaveSettings();
    Separator();
    RowLabel("Langue du jeu", "Menus, textes et voix du narrateur");
    if (Select("##lang", &g_set.lang, k_lang_names, k_nlangs, px(240))) SaveSettings();
    Separator();
    RowLabel("Police du jeu", "Polices libres, licence OFL");
    if (Select("##font", &g_set.font, k_font_names, k_nfonts, px(240))) SaveSettings();
    Separator();
    Note("Résolution, plein écran et 120/144 Hz arrivent avec le moteur Vulkan. Les réglages sont déjà enregistrés.");
}

static void PageControls() {
    ImGui::Dummy(ImVec2(0, px(20)));
    PageHeader("Contrôles", "Manettes XInput (Xbox et compatibles) détectées par Windows");
#if LWIN
    typedef DWORD(WINAPI * XGetState)(DWORD, void *);
    static XGetState xget = [] {
        HMODULE m = LoadLibraryW(L"xinput1_4.dll");
        if (!m) m = LoadLibraryW(L"xinput9_1_0.dll");
        return m ? (XGetState)GetProcAddress(m, "XInputGetState") : (XGetState) nullptr;
    }();
#else
    int (*xget)(int, void *) = nullptr;  // test build: no controller detection
#endif
    float W = ImGui::GetContentRegionAvail().x, gap = px(16), cw = (W - gap * 3) / 4.f;
    for (int i = 0; i < 4; i++) {
        unsigned char state[16];
        bool on = xget && xget(i, state) == 0;
        if (i) ImGui::SameLine(0, gap);
        char id[16]; snprintf(id, sizeof id, "##pad%d", i);
        CardBegin(id, ImVec2(cw, px(112)));
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 c = ImGui::GetCursorScreenPos();
        char n[8]; snprintf(n, sizeof n, "%02d", i + 1);
        TextAt(dl, F_MONO_S, c, U(C_MUTED), n);
        char who[16]; snprintf(who, sizeof who, "Joueur %d", i + 1);
        TextAt(dl, F_SEMI, ImVec2(c.x, c.y + px(28)), U(on ? C_TEXT : C_TEXT2), who);
        float sy = c.y + px(28) + F_SEMI->FontSize + px(12);
        if (on) dl->AddRectFilled(ImVec2(c.x, sy + (F_SMALL->FontSize - px(6)) * 0.5f), ImVec2(c.x + px(6), sy + (F_SMALL->FontSize + px(6)) * 0.5f), U(C_GOOD));
        TextAt(dl, F_SMALL, ImVec2(c.x + (on ? px(14) : 0), sy), U(on ? C_TEXT2 : C_MUTED), on ? "Manette connectée" : "Aucune manette");
        CardEnd();
    }
    ImGui::Dummy(ImVec2(0, px(8)));
    Note("En jeu, le joueur 1 est la première manette (XInput, ou SDL2 si SDL2.dll est présente) et le clavier. "
         "Les joueurs 2 à 4, la configuration des touches et l'adaptateur GameCube ne sont pas encore faits.");
}

static void PageMods() {
    fs::path dir = g_root / "mods";
    static double last = -10;
    if (ImGui::GetTime() - last > 2.0) {  // sync the list with the mods folder
        last = ImGui::GetTime();
        std::error_code ec;
        std::vector<std::pair<std::string, bool>> found;
        if (fs::is_directory(dir, ec))
            for (auto &e : fs::directory_iterator(dir, ec))
                if (e.is_directory(ec)) {
                    std::string n = Narrow(e.path().filename().wstring());
                    bool en = true;
                    for (auto &m : g_set.mods) if (m.first == n) en = m.second;
                    found.push_back({n, en});
                }
        g_set.mods = found;
    }
    ImGui::Dummy(ImVec2(0, px(20)));
    float tb = PageHeader("Mods", "Chaque dossier dans « mods » est un mod : ses fichiers remplacent ceux du jeu au chargement");
    ImVec2 after = ImGui::GetCursorScreenPos();
    float W = ImGui::GetContentRegionAvail().x;
    ImGui::SetCursorScreenPos(ImVec2(after.x + W - px(240), tb - px(44)));
    if (GhostButton("##openmods", "Ouvrir le dossier des mods", ImVec2(px(240), px(44)))) OpenFolder(dir);
    ImGui::SetCursorScreenPos(after);
    Separator();
    if (g_set.mods.empty()) {
        ImGui::PushFont(F_SEMI);
        ImGui::TextColored(C_TEXT, "Aucun mod installé");
        ImGui::PopFont();
        Note("Dépose un dossier de mod dans « mods » pour le voir ici");
        return;
    }
    for (size_t i = 0; i < g_set.mods.size(); i++) {
        ImGui::PushID((int)i);
        RowLabel(g_set.mods[i].first.c_str(), nullptr, 28.f);
        if (Toggle("##on", &g_set.mods[i].second, "Activé", "Désactivé")) SaveSettings();
        ImGui::PopID();
        Separator();
    }
}

// tail of a text file, at most max_lines lines (room server output)
static std::vector<std::string> TailLines(const fs::path &path, size_t max_lines) {
    std::vector<std::string> out;
    FILE *f = OpenPath(path, "rb");
    if (!f) return out;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string l(line);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        if (l.empty()) continue;
        out.push_back(l);
        if (out.size() > max_lines) out.erase(out.begin());
    }
    fclose(f);
    return out;
}

static void TextField(const char *id, const char *hint, std::string *v, float w) {
    char buf[128];
    snprintf(buf, sizeof buf, "%s", v->c_str());
    ImGui::SetNextItemWidth(w);
    ImGui::PushFont(F_MONO);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(12), (px(40) - F_MONO->FontSize) * 0.5f));
    if (ImGui::InputTextWithHint(id, hint, buf, sizeof buf)) { *v = buf; SaveSettings(); }
    ImGui::PopStyleVar();
    ImGui::PopFont();
}

static void PageOnline() {
    ImGui::Dummy(ImVec2(0, px(20)));
    PageHeader("En ligne", "Jeu local à travers Internet, sans serveur Nintendo", "Appliqué au prochain lancement");
    Separator();
    RowLabel("Pseudo", "Nom affiché aux autres joueurs dans la liste des salons");
    TextField("##nick", "Player", &g_set.nick, px(240));
    Separator();
    bool hosting = RoomRunning();
    const char *my_version = g_set.version == 1 && V13Built() ? "13.0.5" : "1.0.0";
    RowLabel("Room publique", hosting ? "Change en fermant la room" : "La room de ce PC apparaît dans la liste des rooms publiques", 28.f);
    if (hosting) ImGui::BeginDisabled();
    if (Toggle("##pub", &g_set.room_public, "Publique", "Privée")) SaveSettings();
    if (hosting) ImGui::EndDisabled();
    Separator();
    if (g_set.room_public) {
        RowLabel("Nom de la room", "Ce que les autres voient dans la liste");
        if (hosting) ImGui::BeginDisabled();
        TextField("##roomname", g_set.nick.empty() ? "Room" : ("Room de " + g_set.nick).c_str(), &g_set.room_name, px(240));
        if (hosting) ImGui::EndDisabled();
        Separator();
    }
    RowLabel("Héberger la room", hosting ? "Room ouverte sur ce PC, port 41414 (TCP)"
                                         : "Ce PC sert de point de rendez-vous, il faut Python (py -3)");
    if (hosting) { if (GhostButton("##roomstop", "Fermer la room", ImVec2(px(168), px(40)))) StopRoom(); }
    else if (PrimaryButton("##roomstart", "Ouvrir une room", ImVec2(px(168), px(40)))) StartRoom();
    Separator();
    RowLabel("Rejoindre une room", hosting ? "Laisser vide pour jouer dans la room de ce PC"
                                           : "Adresse de l'ami qui héberge, par exemple 100.64.0.7 ou 100.64.0.7:41414");
    TextField("##room", hosting ? "127.0.0.1:41414" : "adresse[:port]", &g_set.room, px(240));
    Separator();
    if (hosting) {
        static std::vector<std::string> lines;
        static double last = -10;
        if (ImGui::GetTime() - last > 1.0) { last = ImGui::GetTime(); lines = TailLines(g_root / "work" / "room.log", 8); }
        CardBegin("##roomlog", ImVec2(ImGui::GetContentRegionAvail().x, px(180)), K_CONSOLE);
        ImGui::PushFont(F_MONO);
        if (lines.empty()) ImGui::TextColored(C_MUTED, "Démarrage de la room…");
        for (auto &l : lines) ImGui::TextColored(C_TEXT2, "%s", l.c_str());
        ImGui::PopFont();
        CardEnd();
    }
    // public rooms, refreshed every 15 s while this page is open
    if (ImGui::GetTime() - g_lobby.last > 15.0) RefreshLobby();
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 p0 = ImGui::GetCursorScreenPos();
        float W = ImGui::GetContentRegionAvail().x;
        TextAt(dl, F_SEMI, ImVec2(p0.x, p0.y + px(10)), U(C_TEXT), "Rooms publiques");
        ImGui::SetCursorScreenPos(ImVec2(p0.x + W - px(120), p0.y));
        if (GhostButton("##lobbyrefresh", g_lobby.busy ? "…" : "Actualiser", ImVec2(px(120), px(40)))) RefreshLobby();
        ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + px(52)));
        std::vector<PubRoom> rooms;
        { std::lock_guard<std::mutex> g(g_lobby.mu); rooms = g_lobby.rooms; }
        if (g_lobby.state == -1 && rooms.empty()) Note("Liste des rooms injoignable pour le moment");
        else if (rooms.empty()) Note(g_lobby.state == 0 ? "Chargement…" : "Aucune room publique ouverte pour le moment");
        int idx = 0;
        for (auto &r : rooms) {
            ImGui::PushID(idx++);
            ImVec2 q = ImGui::GetCursorScreenPos();
            float rh = px(56);
            bool same = r.version == my_version, chosen = g_set.room == r.address;
            TextAt(dl, F_BODY, ImVec2(q.x, q.y + px(8)), U(same ? C_TEXT : C_MUTED), FitTail(F_BODY, r.name, W - px(360)).c_str());
            char meta[160], ping[32];
            if (r.ping >= 0) snprintf(ping, sizeof ping, "%d ms", r.ping); else snprintf(ping, sizeof ping, "—");
            snprintf(meta, sizeof meta, "%s · %d joueur%s · %d salon%s · %s%s", r.version.c_str(), r.players, r.players > 1 ? "s" : "",
                     r.salons, r.salons > 1 ? "s" : "", ping, r.reachable ? "" : " · port fermé chez l'hôte");
            TextAt(dl, F_MONO_S, ImVec2(q.x, q.y + px(8) + F_BODY->FontSize + px(6)), U(C_MUTED), meta);
            ImGui::SetCursorScreenPos(ImVec2(q.x + W - px(168), q.y + (rh - px(40)) * 0.5f));
            const char *label = chosen ? "Choisie" : !same ? "Autre version" : !r.reachable ? "Injoignable" : "Rejoindre";
            if (PrimaryButton("##join", label, ImVec2(px(168), px(40)), same && r.reachable && !chosen)) { g_set.room = r.address; SaveSettings(); }
            dl->AddLine(ImVec2(q.x, q.y + rh + px(4)), ImVec2(q.x + W, q.y + rh + px(4)), U(C_LINE), 1.f);
            ImGui::SetCursorScreenPos(ImVec2(q.x, q.y + rh + px(12)));
            ImGui::PopID();
        }
        ImGui::Dummy(ImVec2(0, px(4)));
    }
    Note("Rejoindre choisit la room ; lance ensuite le jeu (page Jouer) puis Smash > Jeu local.");
    Note("Dans le jeu : Smash > Jeu local. L'hôte crée un salon, les autres le rejoignent dans la liste des salons.");
    Note("Chaque joueur utilise sa propre copie du jeu. Pour une room sur Internet : un VPN comme Tailscale, ou le port 41414 TCP ouvert sur la box de l'hôte.");
}

static void PageLog() {
    static std::vector<std::string> lines;
    static char filter[128];
    static double last = -10;
    bool refresh = false;
    ImGui::Dummy(ImVec2(0, px(20)));
    PageHeader("Journal", g_set.version == 1 && V13Built() ? "Dernières lignes du journal du jeu (v13/work/build/ssbu.log)"
                                                             : "Dernières lignes du journal du jeu (work/build/ssbu.log)");
    if (GhostButton("##refresh", "Actualiser", ImVec2(px(120), px(40)))) refresh = true;
    ImGui::SameLine(0, px(12));
    if (GhostButton("##openlog", "Ouvrir le dossier", ImVec2(px(168), px(40)))) OpenFolder(BuildDir());
    ImGui::SameLine(0, px(12));
    ImGui::SetNextItemWidth(px(240));
    ImGui::PushFont(F_MONO);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(12), (px(40) - F_MONO->FontSize) * 0.5f));
    ImGui::InputTextWithHint("##filter", "Filtrer", filter, sizeof filter);
    ImGui::PopStyleVar();
    ImGui::PopFont();
    if (refresh || ImGui::GetTime() - last > 5.0) {
        last = ImGui::GetTime();
        lines = ReadLogTail(256 << 10);
    }
    ImGui::Dummy(ImVec2(0, px(4)));
    CardBegin("##logview", ImVec2(ImGui::GetContentRegionAvail().x, ImGui::GetContentRegionAvail().y - px(32)), K_CONSOLE);
    ImGui::PushFont(F_MONO);
    if (lines.empty()) ImGui::TextColored(C_MUTED, "Pas encore de journal : lance le jeu une première fois");
    for (auto &l : lines) {
        if (filter[0] && l.find(filter) == std::string::npos) continue;
        ImGui::TextColored(LogColor(l), "%s", l.c_str());
    }
    ImGui::PopFont();
    CardEnd();
}

// ------------------------------------------------------------------------------------------------ frame
// full-width row, 36 px: mono step number + label; the active one gets a raised surface and an accent edge
static bool NavItem(const char *num, const char *label, bool active, float w) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float h = px(36);
    bool pressed = ImGui::InvisibleButton(label, ImVec2(w, h));
    float hov = Anim(ImGui::GetItemID(), ImGui::IsItemHovered() && !active ? 1.f : 0.f);
    ImVec2 b(p.x + w, p.y + h);
    if (active) {
        dl->AddRectFilled(p, b, U(C_RAISED));
        dl->AddRectFilled(p, ImVec2(p.x + px(2), b.y), U(C_ACC));
    } else if (hov > 0.f) {
        dl->AddRectFilled(p, b, U(C_RAISED, hov * 0.6f));
    }
    float pad = px(24);
    TextAt(dl, F_MONO_S, ImVec2(p.x + pad, p.y + (h - F_MONO_S->FontSize) * 0.5f), U(active ? C_ACC : C_MUTED), num);
    ImFont *f = active ? F_SEMI : F_BODY;
    TextAt(dl, f, ImVec2(p.x + pad + px(28), p.y + (h - f->FontSize) * 0.5f), U(active ? C_TEXT : C_TEXT2), label);
    if (ImGui::IsItemHovered()) Hand();
    return pressed;
}

static void Frame() {
    ImGuiIO &io = ImGui::GetIO();
    RefreshStatus();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::Begin("##root", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar |
                                        ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar(2);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float W = io.DisplaySize.x, H = io.DisplaySize.y, th = px(TITLE_H), sw = px(SIDE_W);
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), U(C_BG));
    dl->AddLine(ImVec2(sw - 1.f, 0), ImVec2(sw - 1.f, H), U(C_LINE), 1.f);

    // window buttons, top right (macOS keeps its own title-bar buttons)
#if LWIN
    for (int i = 0; i < 2; i++) {
        ImVec2 p(W - px(46) * (2 - i), 0), b(p.x + px(46), th);
        ImGui::SetCursorScreenPos(p);
        ImGui::PushID(i);
        bool pr = ImGui::InvisibleButton("##wb", ImVec2(px(46), th));
        float h = Anim(ImGui::GetItemID(), ImGui::IsItemHovered() ? 1.f : 0.f, 20.f);
        ImGui::PopID();
        if (h > 0) dl->AddRectFilled(p, b, i == 1 ? U(Hex(0xC42B1C), h) : U(C_RAISED, h));
        const char *ic = i == 0 ? IC_MIN : IC_CLOSE;
        ImVec2 is = TextSize(F_SMALL, ic);
        TextAt(dl, F_SMALL, ImVec2(p.x + (px(46) - is.x) * 0.5f, (th - is.y) * 0.5f), U(Mix(C_TEXT2, C_TEXT, h)), ic);
        if (pr) {
            if (i == 0) ShowWindow(g_hwnd, SW_MINIMIZE);
            else PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
        }
    }
#endif

    // sidebar: wordmark, numbered sections, the personal-use line at the bottom
#if LWIN
    float pad = px(24), y = px(28);
    TextAt(dl, F_MONO_S, ImVec2(pad, y), U(C_MUTED), "Recomp · Windows x64");
#else
    float pad = px(24), y = px(40);  // below the traffic lights
    TextAt(dl, F_MONO_S, ImVec2(pad, y), U(C_ACC), "Version test · macOS");
#endif
    y += F_MONO_S->FontSize + px(4);
    TextAt(dl, F_BRAND, ImVec2(pad, y), U(C_TEXT), "Twilight");
    y += F_BRAND->FontSize + px(28);
    static const char *NUM[7] = {"01", "02", "03", "04", "05", "06", "07"};
    static const char *NAV[7] = {"Jouer", "Installation", "Graphismes", "Contrôles", "Mods", "En ligne", "Journal"};
    for (int i = 0; i < 7; i++) {
        ImGui::SetCursorScreenPos(ImVec2(0, y + i * px(36)));
        ImGui::PushID(i);
        if (NavItem(NUM[i], NAV[i], g_page == i, sw - 1.f)) g_page = i;
        ImGui::PopID();
    }
    {
        float fy = H - px(24) - F_MONO_S->FontSize * 2 - px(4);
        TextAt(dl, F_MONO_S, ImVec2(pad, fy), U(C_MUTED), "usage personnel");
        TextAt(dl, F_MONO_S, ImVec2(pad, fy + F_MONO_S->FontSize + px(4)), U(C_MUTED), "aucun fichier du jeu inclus");
    }

    // content: 48 px side margins; the title strip above it is the drag area
    ImGui::SetCursorScreenPos(ImVec2(sw, th));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(48), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(12), px(12)));
    ImGui::BeginChild("##content", ImVec2(W - sw, H - th), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground);
    float fade = Anim(ImGui::GetID("pagefade"), (float)g_page, 30.f);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.f - std::min(1.f, fabsf(fade - g_page)) * 0.9f);
    switch (g_page) {
    case 0: PageHome(); break;
    case 1: PageInstall(); break;
    case 2: PageGraphics(); break;
    case 3: PageControls(); break;
    case 4: PageMods(); break;
    case 5: PageOnline(); break;
    default: PageLog(); break;
    }
    ImGui::PopStyleVar();
    ImGui::Dummy(ImVec2(0, px(24)));
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::End();
}

// ------------------------------------------------------------------------------------------------ style & fonts
static void SetupStyle() {
    ImGuiStyle &s = ImGui::GetStyle();
    s.WindowRounding = 0; s.ChildRounding = px(8); s.FrameRounding = px(6); s.PopupRounding = px(6);
    s.GrabRounding = px(4); s.ScrollbarRounding = px(4); s.ScrollbarSize = px(8);
    s.FramePadding = ImVec2(px(12), px(8)); s.ItemSpacing = ImVec2(px(12), px(12));
    s.WindowBorderSize = 0; s.FrameBorderSize = 1; s.PopupBorderSize = 1;
    s.SelectableTextAlign = ImVec2(0.f, 0.5f);
    ImVec4 *c = s.Colors;
    c[ImGuiCol_Text] = C_TEXT; c[ImGuiCol_TextDisabled] = C_MUTED;
    c[ImGuiCol_WindowBg] = C_BG; c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0); c[ImGuiCol_PopupBg] = C_RAISED;
    c[ImGuiCol_Border] = C_EDGE; c[ImGuiCol_FrameBg] = C_RAISED; c[ImGuiCol_FrameBgHovered] = Mix(C_RAISED, C_LINE, 0.6f);
    c[ImGuiCol_FrameBgActive] = C_RAISED;
    c[ImGuiCol_Button] = C_RAISED; c[ImGuiCol_ButtonHovered] = C_LINE; c[ImGuiCol_ButtonActive] = C_EDGE;
    c[ImGuiCol_Header] = C_LINE; c[ImGuiCol_HeaderHovered] = C_LINE; c[ImGuiCol_HeaderActive] = C_EDGE;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = C_LINE; c[ImGuiCol_ScrollbarGrabHovered] = C_EDGE; c[ImGuiCol_ScrollbarGrabActive] = C_MUTED;
    c[ImGuiCol_TextSelectedBg] = ImVec4(C_ACC.x, C_ACC.y, C_ACC.z, 0.30f);
    c[ImGuiCol_CheckMark] = C_ACC;
    c[ImGuiCol_NavHighlight] = C_ACC;
}
// a face from tools/launcher/fonts (Segoe UI / Consolas stand in if it is missing), then Segoe UI merged in for the
// few glyphs the face lacks (arrows, box drawing), and the window-button icons where asked
static ImFont *AddFont(const char *file, const char *fallback, float size, bool icons = false) {
    static const ImWchar text_ranges[] = {0x0020, 0x00FF, 0x0152, 0x0153, 0x2010, 0x2027, 0x2190, 0x2193, 0x2500, 0x2501, 0};
    static const ImWchar icon_ranges[] = {0xE700, 0xF8FF, 0};
#if LWIN
    char win[MAX_PATH];
    GetWindowsDirectoryA(win, MAX_PATH);
    std::string sys = std::string(win) + "\\Fonts\\";
    auto exists = [](const std::string &p) { return GetFileAttributesW(Wide(p).c_str()) != INVALID_FILE_ATTRIBUTES; };
    const std::string merge_face = "segoeui.ttf";
    const float density = 1.f;
#else
    std::string sys = "/System/Library/Fonts/Supplemental/";
    auto exists = [](const std::string &p) { std::error_code ec; return fs::exists(p, ec); };
    const std::string merge_face = "Arial Unicode.ttf";  // arrows and box drawing the faces lack
    const float density = g_mac_density;  // Retina: rasterise at the backing scale
#endif
    ImGuiIO &io = ImGui::GetIO();
    ImFontConfig cfg;
    cfg.OversampleH = 2; cfg.OversampleV = 2;
    cfg.RasterizerDensity = density;
    std::string own = Narrow((g_root / "tools" / "launcher" / "fonts" / file).wstring());
    ImFont *f = nullptr;
    if (exists(own)) f = io.Fonts->AddFontFromFileTTF(own.c_str(), size, &cfg, text_ranges);
    if (!f && exists(sys + fallback)) f = io.Fonts->AddFontFromFileTTF((sys + fallback).c_str(), size, &cfg, text_ranges);
    if (!f) return io.Fonts->AddFontDefault();
    if (exists(sys + merge_face)) {
        ImFontConfig mg;
        mg.MergeMode = true; mg.OversampleH = 2; mg.OversampleV = 2; mg.RasterizerDensity = density;
        io.Fonts->AddFontFromFileTTF((sys + merge_face).c_str(), size, &mg, text_ranges);
    }
#if !LWIN
    icons = false;
#endif
    if (icons) {
        ImFontConfig ic;
        ic.MergeMode = true; ic.PixelSnapH = true; ic.GlyphOffset = ImVec2(0, size * 0.12f);
        std::string p = sys + "SegoeIcons.ttf";
        if (!exists(p)) p = sys + "segmdl2.ttf";
        if (exists(p)) io.Fonts->AddFontFromFileTTF(p.c_str(), size * 0.8f, &ic, icon_ranges);
    }
    return f;
}
static void SetupFonts() {
    F_BODY = AddFont("Archivo-Regular.ttf", "segoeui.ttf", px(15.f));
    F_SEMI = AddFont("Archivo-SemiBold.ttf", "seguisb.ttf", px(15.f));
    F_BRAND = AddFont("Archivo-SemiBold.ttf", "seguisb.ttf", px(17.f));
    F_SMALL = AddFont("Archivo-Regular.ttf", "segoeui.ttf", px(13.f), true);
    F_H2 = AddFont("Archivo-SemiBold.ttf", "seguisb.ttf", px(32.f));
    F_H1 = AddFont("Archivo-SemiBold.ttf", "seguisb.ttf", px(44.f));
    F_BUTTON = AddFont("Archivo-SemiBold.ttf", "seguisb.ttf", px(17.f));
    F_MONO = AddFont("JetBrainsMono-Regular.ttf", "consola.ttf", px(12.f));
    F_MONO_S = AddFont("JetBrainsMono-Regular.ttf", "consola.ttf", px(11.f));
}

// ------------------------------------------------------------------------------------------------ D3D11 / window
#if LWIN
static void CreateRT() {
    ID3D11Texture2D *bb = nullptr;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&bb));
    g_dev->CreateRenderTargetView(bb, nullptr, &g_rtv);
    bb->Release();
}
static bool CreateDevice(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    D3D_FEATURE_LEVEL fl;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
                                               &sd, &g_swap, &g_dev, &fl, &g_ctx);
    if (FAILED(hr))
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd,
                                           &g_swap, &g_dev, &fl, &g_ctx);
    if (FAILED(hr)) return false;
    CreateRT();
    // name of the strongest GPU, shown on the home page
    IDXGIFactory1 *fac = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
        IDXGIAdapter1 *ad;
        SIZE_T best = 0;
        for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d;
            ad->GetDesc1(&d);
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && d.DedicatedVideoMemory > best) {
                best = d.DedicatedVideoMemory;
                g_gpu = Narrow(d.Description);
            }
            ad->Release();
        }
        fac->Release();
    }
    return true;
}

static LRESULT WINAPI WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return true;
    switch (msg) {
    case WM_NCCALCSIZE:
        if (wp) return 0;  // the whole window is client area; DWM still draws the shadow and rounded corners
        break;
    case WM_NCHITTEST: {
        POINT pt{(short)LOWORD(lp), (short)HIWORD(lp)};
        ScreenToClient(hwnd, &pt);
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (pt.y >= 0 && pt.y < px(TITLE_H) && pt.x < rc.right - px(46) * 2) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_SIZE:
        if (g_dev && wp != SIZE_MINIMIZED) {
            if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
            g_swap->ResizeBuffers(0, LOWORD(lp), HIWORD(lp), DXGI_FORMAT_UNKNOWN, 0);
            CreateRT();
        }
        return 0;
    case WM_SYSCOMMAND:
        if ((wp & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ------------------------------------------------------------------------------------------------ screenshot
static uint32_t Crc(const uint8_t *p, size_t n, uint32_t c = 0) {
    static uint32_t t[256];
    if (!t[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t v = i; for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1; t[i] = v; }
    c = ~c;
    while (n--) c = t[(c ^ *p++) & 255] ^ (c >> 8);
    return ~c;
}
static void SavePng(const char *path) {
    ID3D11Texture2D *bb = nullptr, *st = nullptr;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&bb));
    D3D11_TEXTURE2D_DESC d;
    bb->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    g_dev->CreateTexture2D(&d, nullptr, &st);
    g_ctx->CopyResource(st, bb);
    D3D11_MAPPED_SUBRESOURCE m;
    g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
    std::vector<uint8_t> raw;
    for (UINT y = 0; y < d.Height; y++) {
        raw.push_back(0);
        const uint8_t *row = (const uint8_t *)m.pData + y * m.RowPitch;
        for (UINT x = 0; x < d.Width; x++) { raw.insert(raw.end(), row + x * 4, row + x * 4 + 3); raw.push_back(255); }
    }
    g_ctx->Unmap(st, 0);
    st->Release(); bb->Release();
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t a = 1, b2 = 0;
    for (uint8_t v : raw) { a = (a + v) % 65521; b2 = (b2 + a) % 65521; }
    for (size_t pos = 0; pos < raw.size();) {
        size_t n = std::min<size_t>(65535, raw.size() - pos);
        z.push_back(pos + n == raw.size());
        z.push_back(n & 255); z.push_back(n >> 8); z.push_back(~n & 255); z.push_back((~n >> 8) & 255);
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
    }
    uint32_t ad = (b2 << 16) | a;
    for (int i = 3; i >= 0; i--) z.push_back(ad >> (i * 8));
    FILE *f = fopen(path, "wb");
    if (!f) return;
    auto be = [&](uint32_t v) { uint8_t q[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v}; fwrite(q, 1, 4, f); };
    auto chunk = [&](const char *type, const std::vector<uint8_t> &data) {
        be((uint32_t)data.size());
        std::vector<uint8_t> td(type, type + 4);
        td.insert(td.end(), data.begin(), data.end());
        fwrite(td.data(), 1, td.size(), f);
        be(Crc(td.data(), td.size()));
    };
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    std::vector<uint8_t> ihdr = {(uint8_t)(d.Width >> 24), (uint8_t)(d.Width >> 16), (uint8_t)(d.Width >> 8), (uint8_t)d.Width,
                                 (uint8_t)(d.Height >> 24), (uint8_t)(d.Height >> 16), (uint8_t)(d.Height >> 8), (uint8_t)d.Height,
                                 8, 6, 0, 0, 0};
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    fclose(f);
}

#endif  // LWIN

static void DemoInstall() {  // --demo: a plausible mid-install state for screenshots
    std::lock_guard<std::mutex> g(g_job.mu);
    g_job.step_state[0] = g_job.step_state[1] = ST_DONE;
    g_job.step_state[2] = ST_ACTIVE;
    g_job.step = 2; g_job.progress = 0.62f;
    const char *l[] = {"── Extraction du programme", "── Extraction des modules", "data.arc: 13.47 GiB",
                       "modules: 84 with a load slot (49 new)", "── Recompilation", "nro_51 functions: 4744",
                       "module nro_51: 4744 functions, 5 chunks, 3s", "untranslated instructions: 0 {}",
                       "nro_52 functions: 5030", "module nro_52: 5030 functions, 5 chunks, 3s"};
    for (auto s : l) g_job.log.push_back(s);
    g_job.running = true;
}

// ------------------------------------------------------------------------------------------------ main
#if LWIN
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    int argc;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::string shot;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--shot" && i + 1 < argc) shot = Narrow(argv[++i]);
        else if (a == L"--page" && i + 1 < argc) g_page = _wtoi(argv[++i]);
        else if (a == L"--demo") g_demo = true;
        else if (a == L"--after-update") g_upd.after = true;
        else if (a == L"--update-failed") g_upd.failed = true;
    }
    // project root: the first parent of the launcher that contains tools/install.sh
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    for (fs::path p = fs::path(exe).parent_path();; p = p.parent_path()) {
        if (fs::exists(p / "tools" / "install.sh")) { g_root = p; break; }
        if (p == p.parent_path()) { g_root = fs::path(exe).parent_path(); break; }
    }
    LoadSettings();
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    WNDCLASSEXW wc{sizeof wc, CS_CLASSDC, WndProc, 0, 0, inst, LoadIconW(nullptr, IDI_APPLICATION), LoadCursorW(nullptr, IDC_ARROW),
                   nullptr, nullptr, L"SSBURecompLauncher", nullptr};
    RegisterClassExW(&wc);
    POINT origin{0, 0};
    HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    UINT dx = 96, dy = 96;
    typedef HRESULT(WINAPI * GetDpiForMonitorFn)(HMONITOR, int, UINT *, UINT *);
    if (HMODULE sh = LoadLibraryW(L"shcore.dll"))
        if (auto fn = (GetDpiForMonitorFn)GetProcAddress(sh, "GetDpiForMonitor")) fn(mon, 0, &dx, &dy);
    S = dx / 96.f;
    int w = (int)px(1200), h = (int)px(760);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(mon, &mi);
    int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - w) / 2, y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - h) / 2;
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Twilight", WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, x, y, w,
                             h, nullptr, nullptr, inst, nullptr);
    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
    int corner = 2 /*DWMWCP_ROUND*/;
    DwmSetWindowAttribute(g_hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof corner);
    MARGINS mg{0, 0, 0, 1};
    DwmExtendFrameIntoClientArea(g_hwnd, &mg);
    SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    if (!CreateDevice(g_hwnd)) { MessageBoxW(nullptr, L"Direct3D 11 indisponible.", L"Twilight", MB_ICONERROR); return 1; }
    ShowWindow(g_hwnd, shot.empty() ? SW_SHOWDEFAULT : SW_SHOWNOACTIVATE);
    UpdateWindow(g_hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    SetupStyle();
    SetupFonts();
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_dev, g_ctx);
    if (g_demo) DemoInstall();
    CheckUpdate();
    // reopened by tools/update.sh: redo the installation (only the steps the new version changed take time)
    if (g_upd.after && !g_set.nsp.empty() && !g_set.keys.empty()) { g_page = 1; StartInstall(); }

    int frame = 0;
    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;
        if (IsIconic(g_hwnd)) { Sleep(30); continue; }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        Frame();
        ImGui::Render();
        const float clear[4] = {C_BG.x, C_BG.y, C_BG.z, 1};
        g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
        g_ctx->ClearRenderTargetView(g_rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if (!shot.empty() && ++frame >= 90 && ((g_upd.state != 0 && (g_page != 5 || (g_lobby.state != 0 && !g_lobby.busy))) || frame >= 900)) { SavePng(shot.c_str()); done = true; }  // shot: after the update check
        g_swap->Present(1, 0);
    }
    if (g_demo) g_job.running = false;
    CancelInstall();
    if (g_job.reader.joinable()) g_job.reader.join();
#if LWIN
    if (g_upd.th.joinable()) g_upd.th.detach();   // a slow git fetch must not hold the window open
#endif
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    if (g_rtv) g_rtv->Release();
    if (g_swap) g_swap->Release();
    if (g_ctx) g_ctx->Release();
    if (g_dev) g_dev->Release();
    DestroyWindow(g_hwnd);
    UnregisterClassW(wc.lpszClassName, inst);
    return 0;
}
#endif  // LWIN (macOS: main is in mac/main_mac.mm)
