// The boot splash: GameInfo::splash .bmp or .png beside the exe, centred in a borderless window. The game boots behind
// it with its window hidden and waits at its first frame until the splash has been up kMinimum, since this boot takes
// a fraction of a second. No file, or a relaunch: no splash.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#else
#include <SDL3/SDL.h>

#include <fstream>
#endif

#include <atomic>
#include <chrono>
#include <cstring>
#include <cwchar>
#include <thread>
#include <vector>

#include "app/app.h"
#include "app/utf8.h"
#include "core/log.h"

#ifdef _WIN32
using Microsoft::WRL::ComPtr;
#endif

namespace app {

namespace {

constexpr auto kMinimum = std::chrono::seconds(1);

std::atomic<bool> g_waiting{false};
std::chrono::steady_clock::time_point g_until;

#ifdef _WIN32
HWND g_splash = nullptr;

// premultiplied BGRA, as UpdateLayeredWindow wants it; a picture without alpha comes out opaque
bool Read(const std::filesystem::path& path, std::vector<uint32_t>& pixels, UINT& w, UINT& h) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (SUCCEEDED(hr)) hr = wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder);
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = wic->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr))
        hr = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                   WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(hr)) hr = converter->GetSize(&w, &h);
    if (SUCCEEDED(hr) && w && h) {
        pixels.resize(size_t(w) * h);
        hr = converter->CopyPixels(nullptr, w * 4, UINT(pixels.size() * 4), reinterpret_cast<BYTE*>(pixels.data()));
    }
    if (FAILED(hr) || !w || !h) {
        LOGW("splash: %s could not be read (%08X)", path.string().c_str(), unsigned(hr));
        return false;
    }
    return true;
}

#else

SDL_Window* g_splash = nullptr;
SDL_Cursor* g_wait_cursor = nullptr;

// premultiplied ARGB (the bytes BGRA, as the window's surface takes them) from a .bmp or .png; a picture without alpha
// comes out opaque. Null, after the log says why.
SDL_Surface* Read(const std::filesystem::path& path) {
    SDL_Surface* image = SDL_LoadSurface(path.c_str());
    SDL_Surface* argb = image ? SDL_ConvertSurface(image, SDL_PIXELFORMAT_ARGB8888) : nullptr;
    SDL_DestroySurface(image);
    if (argb && argb->w > 0 && argb->h > 0 && SDL_PremultiplySurfaceAlpha(argb, false)) return argb;
    LOGW("splash: %s could not be read (%s)", path.string().c_str(), SDL_GetError());
    SDL_DestroySurface(argb);
    return nullptr;
}

// the command line of this process, as the relaunch carries --relaunched on it
bool Relaunched() {
    std::ifstream f("/proc/self/cmdline", std::ios::binary);
    std::string arg;
    while (std::getline(f, arg, '\0'))
        if (arg == "--relaunched") return true;
    return false;
}

#endif

}  // namespace

#ifdef _WIN32

bool OpenSplash() {
    if (std::wcsstr(GetCommandLineW(), L"--relaunched")) return false;
    std::vector<uint32_t> pixels;
    UINT w = 0, h = 0;
    std::filesystem::path path;
    for (const wchar_t* ext : {L".bmp", L".png"}) {
        std::error_code ec;
        path = ExeDir() / (std::wstring(kGame.splash) + ext);
        if (std::filesystem::exists(path, ec) && Read(path, pixels, w, h)) break;
        pixels.clear();
    }
    if (pixels.empty()) return false;

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32514));  // IDC_WAIT
    std::wstring cls = std::wstring(kGame.name) + L"Splash";
    wc.lpszClassName = cls.c_str();
    RegisterClassExW(&wc);
    // centred on the primary screen at one image pixel per screen pixel
    POINT at{(GetSystemMetrics(SM_CXSCREEN) - int(w)) / 2, (GetSystemMetrics(SM_CYSCREEN) - int(h)) / 2};
    g_splash = CreateWindowExW(WS_EX_LAYERED, wc.lpszClassName, kGame.title, WS_POPUP,
                               at.x, at.y, int(w), int(h), nullptr, nullptr, inst, nullptr);
    if (!g_splash) return false;

    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), LONG(w), -LONG(h), 1, 32, BI_RGB};
    void* bits = nullptr;
    HDC screen = GetDC(nullptr), dc = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap && bits) {
        std::memcpy(bits, pixels.data(), pixels.size() * 4);
        HGDIOBJ old = SelectObject(dc, bitmap);
        SIZE size{LONG(w), LONG(h)};
        POINT origin{0, 0};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(g_splash, screen, &at, &size, dc, &origin, 0, &blend, ULW_ALPHA);
        SelectObject(dc, old);
    }
    if (bitmap) DeleteObject(bitmap);
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
    // to the front once, without staying on top
    SetWindowPos(g_splash, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetWindowPos(g_splash, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    g_until = std::chrono::steady_clock::now() + kMinimum;
    g_waiting = true;
    LOGI("splash: %s, %ux%u", path.string().c_str(), w, h);
    return true;
}

#else

bool OpenSplash() {
    if (Relaunched()) return false;
    SDL_Surface* image = nullptr;
    std::filesystem::path path;
    for (const wchar_t* ext : {L".bmp", L".png"}) {
        std::error_code ec;
        path = ExeDir() / Utf8(std::wstring(kGame.splash) + ext);
        if (std::filesystem::exists(path, ec) && (image = Read(path))) break;
    }
    if (!image) return false;

    // borderless and centred on the primary screen at one image pixel per screen pixel; per-pixel alpha where the
    // desktop has a compositor for it
    std::string title = Utf8(kGame.title);
    g_splash = SDL_CreateWindow(title.c_str(), image->w, image->h,
                                SDL_WINDOW_HIDDEN | SDL_WINDOW_BORDERLESS | SDL_WINDOW_TRANSPARENT);
    SDL_Surface* surface = g_splash ? SDL_GetWindowSurface(g_splash) : nullptr;
    if (!surface) {
        LOGW("splash: no window (%s)", SDL_GetError());
        SDL_DestroySurface(image);
        CloseSplash();
        return false;
    }
    SDL_SetWindowPosition(g_splash, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    // copied as it is, alpha with the colour: no blending against what the window held
    SDL_SetSurfaceBlendMode(image, SDL_BLENDMODE_NONE);
    SDL_BlitSurface(image, nullptr, surface, nullptr);
    int w = image->w, h = image->h;
    SDL_DestroySurface(image);
    SDL_UpdateWindowSurface(g_splash);
    if (!g_wait_cursor) g_wait_cursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_WAIT);
    if (g_wait_cursor) SDL_SetCursor(g_wait_cursor);
    SDL_ShowWindow(g_splash);
    SDL_RaiseWindow(g_splash);
    SDL_UpdateWindowSurface(g_splash);  // again once mapped: some window managers take the contents only then
    g_until = std::chrono::steady_clock::now() + kMinimum;
    g_waiting = true;
    LOGI("splash: %s, %dx%d", path.string().c_str(), w, h);
    return true;
}

#endif

void SplashFirstFrame() {
    if (!g_waiting.exchange(false)) return;
    std::this_thread::sleep_until(g_until);
    OpenGameWindow();
}

#ifdef _WIN32
void CloseSplash() {
    if (g_splash) DestroyWindow(g_splash);
    g_splash = nullptr;
}
#else
void CloseSplash() {
    if (g_splash) SDL_DestroyWindow(g_splash);
    g_splash = nullptr;
    if (g_wait_cursor) {
        SDL_SetCursor(SDL_GetDefaultCursor());
        SDL_DestroyCursor(g_wait_cursor);
        g_wait_cursor = nullptr;
    }
}
#endif

}  // namespace app
