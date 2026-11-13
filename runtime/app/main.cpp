// the host: window, message loop, crash dumps; the game is described by app::kGame
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>
#else
// The window, its events and the dialogs come from SDL3, which the pad code (core/input.cpp) already links. SDL's
// headers must be on this file's include path as well.
#include <SDL3/SDL.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#endif

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cwchar>
#include <thread>

#include <imgui.h>
#ifdef _WIN32
#include <backends/imgui_impl_win32.h>
#else
#include <backends/imgui_impl_sdl3.h>
#endif

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "image_symbols.h"
#include "kernel/kernel.h"

#ifdef _WIN32
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
#endif

namespace app {

namespace {

#ifdef _WIN32

HWND g_hwnd = nullptr;
constexpr UINT kApplyDisplay = WM_APP + 1, kOpenWindow = WM_APP + 2;
bool g_mode_changed = false;
bool g_apply_posted = false;  // a display apply is waiting in the queue or running

// crash dump in CrashDumps beside the exe
LONG WINAPI WriteCrashDump(EXCEPTION_POINTERS* e) {
    // the dump holds no guest memory: the guest registers and return addresses go to the log
    if (kernel::Thread* t = kernel::Current(); e && t && t->ctx) {
        auto* r = e->ExceptionRecord;
        LOGE("exception %08lX at %p on guest thread %X", r->ExceptionCode, r->ExceptionAddress, t->id);
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) {
            uint64_t va = r->ExceptionInformation[1], g = uint64_t(reinterpret_cast<uintptr_t>(kernel::g_base));
            LOGE("  %s %llX, guest %08llX", r->ExceptionInformation[0] ? "write" : "read", (unsigned long long)va,
                 (unsigned long long)(va - g));
        }
        kernel::LogGuestStack(*t->ctx, 256);
    }
    auto dir = ExeDir() / "CrashDumps";
    CreateDirectoryW(dir.c_str(), nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf(name, 64, L"%ls.%04u.%02u.%02u_%02u.%02u.%02u.dmp", kGame.name, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
             t.wSecond);
    HANDLE f = CreateFileW((dir / name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return EXCEPTION_CONTINUE_SEARCH;
    MINIDUMP_EXCEPTION_INFORMATION info{GetCurrentThreadId(), e, FALSE};
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                      MINIDUMP_TYPE(MiniDumpWithDataSegs | MiniDumpWithHandleData | MiniDumpWithThreadInfo |
                                    MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory),
                      e ? &info : nullptr, nullptr, nullptr);
    CloseHandle(f);
    logx::Flush();
    return EXCEPTION_CONTINUE_SEARCH;
}

#else  // Linux

SDL_Window* g_window = nullptr;
int g_argc = 0;
char** g_argv = nullptr;
std::atomic<bool> g_apply_pending{false};  // a display apply is waiting for the window thread
// What the window thread read about the display, for the threads that may not ask SDL themselves (the renderer's pacing,
// the settings' output size)
std::atomic<uint32_t> g_desktop_width{0}, g_desktop_height{0}, g_refresh{0};
std::atomic<uintptr_t> g_display{0};

// the game's text is wide (UTF-32 here), SDL's is UTF-8
std::string ToUtf8(const wchar_t* w) {
    std::string out;
    for (; w && *w; w++) {
        uint32_t c = uint32_t(*w);
        if (c < 0x80) {
            out += char(c);
        } else if (c < 0x800) {
            out += char(0xC0 | (c >> 6));
            out += char(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += char(0xE0 | (c >> 12));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        } else {
            out += char(0xF0 | (c >> 18));
            out += char(0x80 | ((c >> 12) & 0x3F));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        }
    }
    return out;
}

// A crash report in CrashDumps beside the exe: the signal, the guest registers in the log, the host's call stack here.
// It is no minidump; a core file is the system's, when ulimit -c allows one. The handler allocates and logs as the
// Windows one does, which is not async-signal-safe: best effort for a process that is going down anyway.
char g_crash_path[4096] = {};  // CrashDumps/<name>. the report's name continues it
std::atomic<bool> g_crashing{false};

void WriteCrashReport(int sig, const siginfo_t* si) {
    void* at = si ? si->si_addr : nullptr;
    if (kernel::Thread* t = kernel::Current(); t && t->ctx) {
        LOGE("signal %d (%s) at %p on guest thread %X", sig, strsignal(sig), at, t->id);
        if ((sig == SIGSEGV || sig == SIGBUS) && si) {
            uint64_t va = uint64_t(reinterpret_cast<uintptr_t>(at)), g = uint64_t(reinterpret_cast<uintptr_t>(kernel::g_base));
            LOGE("  fault at %llX, guest %08llX", (unsigned long long)va, (unsigned long long)(va - g));
        }
        kernel::LogGuestStack(*t->ctx, 256);
    } else {
        LOGE("signal %d (%s) at %p", sig, strsignal(sig), at);
    }
    if (g_crash_path[0]) {
        char dir[4096];
        std::snprintf(dir, sizeof(dir), "%s", g_crash_path);
        if (char* slash = std::strrchr(dir, '/')) {
            *slash = 0;
            mkdir(dir, 0755);
        }
        std::time_t now = std::time(nullptr);
        std::tm lt{};
        localtime_r(&now, &lt);
        char file[4200];
        std::snprintf(file, sizeof(file), "%s%04d.%02d.%02d_%02d.%02d.%02d.txt", g_crash_path, lt.tm_year + 1900, lt.tm_mon + 1,
                      lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
        if (int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC, 0644); fd >= 0) {
            dprintf(fd, "signal %d (%s) at %p\n", sig, strsignal(sig), at);
            void* frames[128];
            int n = backtrace(frames, 128);
            backtrace_symbols_fd(frames, n, fd);
            close(fd);
        }
    }
    logx::Flush();
}

void CrashHandler(int sig, siginfo_t* si, void*) {
    // x86_trap raises SIGTRAP and then aborts: one report is enough
    if (!g_crashing.exchange(true)) WriteCrashReport(sig, si);
    // the default action again, for the core file and the exit status
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, nullptr);
    raise(sig);
}

void InstallCrashHandler() {
    std::string base = (ExeDir() / "CrashDumps" / (ToUtf8(kGame.name) + ".")).string();
    std::snprintf(g_crash_path, sizeof(g_crash_path), "%s", base.c_str());
    // a stack of its own, so that a crash from a stack overflow still reaches the handler (this thread's only)
    static char stack[1 << 16];
    stack_t ss{};
    ss.ss_sp = stack;
    ss.ss_size = sizeof(stack);
    sigaltstack(&ss, nullptr);
    struct sigaction sa{};
    sa.sa_sigaction = CrashHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    for (int s : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP}) sigaction(s, &sa, nullptr);
}

#endif

void DumpThreads() {
    gpu::g_capture = true;
    for (auto& t : kernel::Threads())
        if (t->ctx) {
            LOGI("thread %X", t->id);
            kernel::LogGuestStack(*t->ctx, 32);
        }
}

#ifdef _WIN32

// window thread only
void ApplyNow() {
    const Settings& s = Get();
    HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    if (g_mode_changed) {
        ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
        g_mode_changed = false;
    }
    Mode out = Output();
    LONG_PTR visible = IsWindowVisible(g_hwnd) ? WS_VISIBLE : 0;  // a window held back for a splash or handover stays so
    DEVMODEW desktop{};
    desktop.dmSize = sizeof(desktop);
    EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &desktop);
    // the desktop's own size is no mode change: switching to it anyway blanks the screen for nothing
    if (s.display_mode == DisplayMode::Fullscreen && s.width && s.height &&
        (s.width != desktop.dmPelsWidth || s.height != desktop.dmPelsHeight)) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        dm.dmPelsWidth = s.width;
        dm.dmPelsHeight = s.height;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
        g_mode_changed = ChangeDisplaySettingsExW(mi.szDevice, &dm, nullptr, CDS_FULLSCREEN, nullptr) == DISP_CHANGE_SUCCESSFUL;
        GetMonitorInfoW(mon, &mi);
    }
    if (s.display_mode == DisplayMode::Windowed) {
        RECT r{0, 0, LONG(out.width), LONG(out.height)};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        int w = r.right - r.left, h = r.bottom - r.top;
        const RECT& a = mi.rcWork;
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | visible);
        SetWindowPos(g_hwnd, HWND_NOTOPMOST, a.left + (a.right - a.left - w) / 2, a.top + (a.bottom - a.top - h) / 2, w, h,
                     SWP_FRAMECHANGED);
    } else {
        const RECT& m = mi.rcMonitor;
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, WS_POPUP | visible);
        SetWindowPos(g_hwnd, HWND_NOTOPMOST, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_FRAMECHANGED);
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    {
        std::lock_guard lock(UiLock());
        if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
    }
    if (intptr_t result = 0; kGame.message && kGame.message(hwnd, msg, wp, lp, &result)) return result;
    switch (msg) {
        case WM_KEYDOWN:
            if (wp == VK_F3) DumpThreads();
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                // a changed display mode steps aside for the desktop, minimized, and comes back on return; not while
                // handing over to the next instance, which runs in the same mode
                if (g_mode_changed && !kernel::g_relaunching) {
                    MONITORINFOEXW mi{};
                    mi.cbSize = sizeof(mi);
                    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
                    ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
                    g_mode_changed = false;
                    ShowWindow(hwnd, SW_MINIMIZE);
                }
            } else if (Get().display_mode == DisplayMode::Fullscreen && Get().width && Get().height && !g_mode_changed &&
                       IsWindowVisible(hwnd) && !g_apply_posted) {
                // once: restoring the window activates it again from inside the apply, and a second apply switched
                // the mode back and forth, after which presents were not taken for a while (the game stood still
                // until the next alt-tab)
                g_apply_posted = true;
                PostMessageW(hwnd, kApplyDisplay, 0, 0);
            }
            break;
        case kApplyDisplay:
            if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
            ApplyNow();
            g_apply_posted = false;
            return 0;
        case kOpenWindow:
            CloseSplash();
            if (wp) ApplyNow();
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

#else  // Linux

// what the window thread knows about the display; the other threads read the copies above
void UpdateDisplayInfo() {
    SDL_DisplayID d = g_window ? SDL_GetDisplayForWindow(g_window) : 0;
    if (!d) d = SDL_GetPrimaryDisplay();
    if (!d) return;
    // the desktop's own mode, not the one a fullscreen window switched to
    if (const SDL_DisplayMode* m = SDL_GetDesktopDisplayMode(d)) {
        g_desktop_width = uint32_t(float(m->w) * m->pixel_density + 0.5f);
        g_desktop_height = uint32_t(float(m->h) * m->pixel_density + 0.5f);
    }
    if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(d)) g_refresh = m->refresh_rate > 1 ? uint32_t(m->refresh_rate + 0.5f) : 0;
    g_display = uintptr_t(d);
}

// window thread only
void ApplyNow() {
    const Settings& s = Get();
    SDL_DisplayID display = SDL_GetDisplayForWindow(g_window);
    if (!display) display = SDL_GetPrimaryDisplay();
    if (s.display_mode == DisplayMode::Windowed) {
        Mode out = Output();
        SDL_SetWindowFullscreen(g_window, false);
        SDL_SetWindowBordered(g_window, true);
        SDL_SetWindowResizable(g_window, true);
        SDL_SetWindowSize(g_window, int(out.width), int(out.height));
        SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    } else {
        // Fullscreen with a size of its own switches the display to it; without one, and for Borderless, the window
        // covers the desktop as it is (the desktop's own size is no mode change: switching to it blanks the screen)
        bool own_mode = false;
        const SDL_DisplayMode* desktop = SDL_GetDesktopDisplayMode(display);
        if (s.display_mode == DisplayMode::Fullscreen && s.width && s.height && desktop &&
            (s.width != uint32_t(float(desktop->w) * desktop->pixel_density + 0.5f) ||
             s.height != uint32_t(float(desktop->h) * desktop->pixel_density + 0.5f))) {
            SDL_DisplayMode mode;
            own_mode = SDL_GetClosestFullscreenDisplayMode(display, int(s.width), int(s.height), 0.0f, false, &mode) &&
                       SDL_SetWindowFullscreenMode(g_window, &mode);
        }
        if (!own_mode) SDL_SetWindowFullscreenMode(g_window, nullptr);
        SDL_SetWindowFullscreen(g_window, true);
    }
    SDL_SyncWindow(g_window);  // done when this returns, as the Windows calls are
    UpdateDisplayInfo();
}

// the window thread's turn of ApplyDisplay, and of OpenGameWindow
void ApplyTask(void*) {
    g_apply_pending = false;
    if (!g_window) return;
    if (SDL_GetWindowFlags(g_window) & SDL_WINDOW_MINIMIZED) SDL_RestoreWindow(g_window);
    ApplyNow();
}

void OpenTask(void* apply) {
    CloseSplash();
    if (*static_cast<bool*>(apply)) ApplyNow();
    SDL_ShowWindow(g_window);
    SDL_RaiseWindow(g_window);
}

struct Box {
    std::string title, text;
    bool yes_no, error, result;
};

// the dialog, on the window thread
void ShowBox(void* p) {
    Box& b = *static_cast<Box*>(p);
    b.result = !b.yes_no;
    if (b.yes_no) {
        // No is the default, as the Windows box has it
        const SDL_MessageBoxButtonData buttons[] = {
            {0, 1, "Yes"}, {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "No"}};
        SDL_MessageBoxData data{SDL_MESSAGEBOX_WARNING, nullptr, b.title.c_str(), b.text.c_str(), 2, buttons, nullptr};
        int id = 0;
        if (SDL_ShowMessageBox(&data, &id)) {
            b.result = id == 1;
            return;
        }
    } else if (SDL_ShowSimpleMessageBox(b.error ? SDL_MESSAGEBOX_ERROR : SDL_MESSAGEBOX_INFORMATION, b.title.c_str(),
                                        b.text.c_str(), nullptr)) {
        return;
    }
    // no display to show it on: the terminal gets it, and a question is answered No
    std::fprintf(stderr, "\n%s\n%s\n", b.title.c_str(), b.text.c_str());
}

#endif

}  // namespace

#ifdef _WIN32

std::filesystem::path ExeDir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::filesystem::path(p).parent_path();
}

int Instance() {
    static const int n = [] {
        const wchar_t* p = std::wcsstr(GetCommandLineW(), L"--instance");
        return p ? std::max(0, std::min(8, _wtoi(p + 10))) : 0;
    }();
    return n;
}

void* Window() { return g_hwnd; }

#else  // Linux

std::filesystem::path ExeDir() {
    std::error_code ec;
    std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::current_path() : self.parent_path();
}

int Instance() {
    static const int n = [] {
        for (int i = 1; i < g_argc; i++) {
            if (std::strncmp(g_argv[i], "--instance", 10) != 0) continue;
            const char* v = g_argv[i] + 10;
            if (*v == 0 && i + 1 < g_argc) v = g_argv[i + 1];  // "--instance 2"
            else if (*v == '=') v++;                         // "--instance=2"
            return std::max(0, std::min(8, std::atoi(v)));
        }
        return 0;
    }();
    return n;
}

void* Window() { return g_window; }

// The dialogs and the display's facts for the files that cannot ask SDL themselves (game_files.cpp, settings.cpp,
// xdk/d3d8.cpp): they declare these weak. Any thread: a dialog runs on the window thread, the facts are read from copies.
bool PlatformMessageBox(const wchar_t* title, const wchar_t* text, bool yes_no, bool error) {
    Box box{ToUtf8(title), ToUtf8(text), yes_no, error, !yes_no};
    if (!SDL_RunOnMainThread(ShowBox, &box, true)) ShowBox(&box);  // before SDL's loop runs, this thread will do
    return box.result;
}

Mode PlatformDesktopMode(void*) { return {g_desktop_width, g_desktop_height}; }

uintptr_t PlatformMonitorId(void*) { return g_display; }

#endif

std::recursive_mutex& UiLock() {
    static std::recursive_mutex m;
    return m;
}

#ifdef _WIN32
void ApplyDisplay() { PostMessageW(g_hwnd, kApplyDisplay, 0, 0); }
void OpenGameWindow(bool apply) { SendMessageW(g_hwnd, kOpenWindow, apply, 0); }
#else
// one apply waits at a time: a second call before it ran has nothing to add
void ApplyDisplay() {
    if (!g_apply_pending.exchange(true)) SDL_RunOnMainThread(ApplyTask, nullptr, false);
}
// returns once the window is up
void OpenGameWindow(bool apply) { SDL_RunOnMainThread(OpenTask, &apply, true); }
#endif

namespace {

#ifdef _WIN32

// the game window's monitor's refresh rate, read again each second (a mode change, a move to another monitor); 0
// when unreadable
uint32_t RefreshRate() {
    static uint32_t rate = 0;
    static ULONGLONG next = 0;
    if (ULONGLONG now = GetTickCount64(); now >= next) {
        next = now + 1000;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        rate = GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi) &&
                       EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1
                   ? mode.dmDisplayFrequency
                   : 0;
    }
    return rate;
}

#else

// kept up by the window thread (UpdateDisplayInfo); 0 when unknown
uint32_t RefreshRate() { return g_refresh; }

#endif

}  // namespace

void Pace() {
    using clock = std::chrono::steady_clock;
    static clock::time_point next = clock::now();
    uint32_t cap = Get().fps_cap;
    if (cap == kFpsCapRefresh) cap = RefreshRate();
    auto now = clock::now();
    if (!cap) {
        next = now;
        return;
    }
    auto period = std::chrono::nanoseconds(1000000000ull / cap);
    next += period;
    if (next < now - period) next = now;
#ifdef _WIN32
    while (clock::now() + std::chrono::milliseconds(2) < next) Sleep(1);
#else
    while (clock::now() + std::chrono::milliseconds(2) < next) std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
    while (clock::now() < next) std::this_thread::yield();
}

}  // namespace app

#ifdef _WIN32

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    SetUnhandledExceptionFilter(app::WriteCrashDump);
    std::signal(SIGABRT, [](int) { app::WriteCrashDump(nullptr); });
    timeBeginPeriod(1);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // one log a session: a relaunch into another image carries on its predecessor's
    bool relaunched = std::wcsstr(GetCommandLineW(), L"--relaunched") != nullptr;
    std::string log = app::kGame.log;
    if (app::Instance() > 1) log += "-" + std::to_string(app::Instance());
    logx::Init((app::ExeDir() / "logs").string(), log, relaunched);
    app::Load();
    if (app::kGame.init) app::kGame.init();
    if (relaunched && !logx::kVerbose) LOGR("Relaunched: %s", IMAGE_XBE);
    else app::LogSystem();

    app::GameFiles game;
    if (!app::FindGame(game)) return 1;
    if (!app::PrepareGameCode(game)) return 1;

    bool splash = app::OpenSplash(), handover = app::StartHandover();

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = app::WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = app::kGame.name;
    RegisterClassExW(&wc);
    app::g_hwnd = CreateWindowExW(0, wc.lpszClassName, app::kGame.title, WS_POPUP, 0, 0, 1280, 720,
                                  nullptr, nullptr, inst, nullptr);
    // behind a splash the window stays hidden until the game's first frame; handed over, it is set up hidden
    if (handover) {
        app::ApplyNow();
    } else if (!splash) {
        app::ApplyNow();
        ShowWindow(app::g_hwnd, SW_SHOW);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplWin32_Init(app::g_hwnd);

    input::Init();
    if (app::kGame.window) app::kGame.window(app::g_hwnd);
    std::wstring hdd = app::Instance() > 1 ? L"hdd" + std::to_wstring(app::Instance()) : L"hdd";
    if (app::Instance())
        SetWindowTextW(app::g_hwnd, (std::wstring(app::kGame.title) + L" [" + std::to_wstring(app::Instance()) + L"]").c_str());
    if (!kernel::Boot(std::move(game.xbe), IMAGE_XBE, game.dir.string(), (app::ExeDir() / hdd).string())) {
        MessageBoxW(app::g_hwnd, L"The game failed to start, see the log in the logs folder.", app::kGame.short_title,
                    MB_ICONERROR);
        return 1;
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (app::g_mode_changed) ChangeDisplaySettingsW(nullptr, 0);
    logx::Flush();
    kernel::Shutdown(0);
}

#else  // Linux

int main(int argc, char** argv) {
    app::g_argc = argc;
    app::g_argv = argv;
    app::InstallCrashHandler();
    // one log a session: a relaunch into another image carries on its predecessor's
    bool relaunched = false;
    for (int i = 1; i < argc; i++) relaunched = relaunched || std::strcmp(argv[i], "--relaunched") == 0;
    std::string log = app::kGame.log;
    if (app::Instance() > 1) log += "-" + std::to_string(app::Instance());
    logx::Init((app::ExeDir() / "logs").string(), log, relaunched);
    app::Load();
    if (app::kGame.init) app::kGame.init();
    // video first: the log's desktop line and the window both need it. This thread is SDL's main thread from here on.
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOGE("sdl: the display could not be opened: %s", SDL_GetError());
        app::PlatformMessageBox(app::kGame.short_title, L"The display could not be opened, see the log in the logs folder.", false,
                                true);
        return 1;
    }
    app::UpdateDisplayInfo();
    if (relaunched && !logx::kVerbose) LOGR("Relaunched: %s", IMAGE_XBE);
    else app::LogSystem();

    app::GameFiles game;
    if (!app::FindGame(game)) return 1;
    if (!app::PrepareGameCode(game)) return 1;

    bool splash = app::OpenSplash(), handover = app::StartHandover();

    // Created hidden. The Vulkan renderer needs a window made for it; without a Vulkan loader a plain one is still a window.
    std::string title = app::ToUtf8(app::kGame.title);
    app::g_window = SDL_CreateWindow(title.c_str(), 1280, 720, SDL_WINDOW_HIDDEN | SDL_WINDOW_VULKAN);
    if (!app::g_window) {
        LOGW("sdl: no window for Vulkan (%s), making a plain one", SDL_GetError());
        app::g_window = SDL_CreateWindow(title.c_str(), 1280, 720, SDL_WINDOW_HIDDEN);
    }
    if (!app::g_window) {
        LOGE("sdl: the window could not be created: %s", SDL_GetError());
        app::PlatformMessageBox(app::kGame.short_title, L"The game window could not be created, see the log in the logs folder.",
                                false, true);
        return 1;
    }
    // behind a splash the window stays hidden until the game's first frame; handed over, it is set up hidden
    if (handover) {
        app::ApplyNow();
    } else if (!splash) {
        app::ApplyNow();
        SDL_ShowWindow(app::g_window);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplSDL3_InitForOther(app::g_window);

    input::PumpedElsewhere();  // the loop below owns SDL's events, the pad reads of the guest's threads leave them alone
    input::Init();
    if (app::kGame.window) app::kGame.window(app::g_window);
    std::string hdd = app::Instance() > 1 ? "hdd" + std::to_string(app::Instance()) : "hdd";
    if (app::Instance()) SDL_SetWindowTitle(app::g_window, (title + " [" + std::to_string(app::Instance()) + "]").c_str());
    if (!kernel::Boot(std::move(game.xbe), IMAGE_XBE, game.dir.string(), (app::ExeDir() / hdd).string())) {
        app::PlatformMessageBox(app::kGame.short_title, L"The game failed to start, see the log in the logs folder.", false, true);
        return 1;
    }

    // SDL runs what other threads hand to the window thread (the display apply, the window opening, dialogs) from inside
    // the wait
    SDL_Event e;
    bool quit = false;
    while (!quit && SDL_WaitEvent(&e)) {
        {
            // what ImGui reports is no more than that it knows the event: the game gets every one, as on Windows
            std::lock_guard lock(app::UiLock());
            if (ImGui::GetCurrentContext()) ImGui_ImplSDL3_ProcessEvent(&e);
        }
        input::HandleEvent(&e);
        if (app::kGame.message && app::kGame.message(app::g_window, &e)) continue;
        switch (e.type) {
            case SDL_EVENT_KEY_DOWN:
                if (e.key.key == SDLK_F3 && !e.key.repeat) app::DumpThreads();
                break;
            case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
            case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
            case SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED:
                app::UpdateDisplayInfo();
                break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            case SDL_EVENT_QUIT:
                quit = true;
                break;
            default:
                break;
        }
    }
    // the display's own mode back, as the Windows exit does
    SDL_SetWindowFullscreen(app::g_window, false);
    SDL_SyncWindow(app::g_window);
    logx::Flush();
    kernel::Shutdown(0);
}

#endif
