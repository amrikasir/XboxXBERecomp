// The game in assets: its files, or a disc image (.iso) with this executable's xbe on it. The xbe must be the one
// this executable was recompiled from; another release's would run its own data under this code.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>

#include <cstdio>
#include <iostream>
#endif

#include <algorithm>
#include <fstream>
#include <string_view>

#include "app/app.h"
#include "core/log.h"
#include "image_symbols.h"
#include "kernel/crypto.h"
#include "kernel/disc.h"

extern const char kImageSha1[];  // the xbe recompiled into this executable, written by CMake

namespace app {

#ifndef _WIN32
// A dialog from the window backend (app/main.cpp), true for OK or Yes. It is weak so this file stands without one;
// then the question goes to the terminal.
bool PlatformMessageBox(const wchar_t* title, const wchar_t* text, bool yes_no, bool error) __attribute__((weak));
#endif

namespace {

namespace fs = std::filesystem;

// assets beside the exe or in any folder above it (the build output)
fs::path FindAssets() {
    auto dir = ExeDir();
    std::error_code ec;
    for (int i = 0; i < 6; i++) {
        if (fs::is_directory(dir / "assets", ec)) return dir / "assets";
        if (!dir.has_parent_path() || dir.parent_path() == dir) break;
        dir = dir.parent_path();
    }
    return {};
}

// the xbe this executable was recompiled from, or another release of it with its own config
bool Runs(const std::string& sha) {
    if (sha == kImageSha1) return true;
    for (auto& [xbe, release] : kGame.releases)
        if (std::string_view(xbe) == IMAGE_XBE && sha == release) return true;
    return false;
}

#ifdef _WIN32

bool Ask(const wchar_t* title, const wchar_t* text, bool yes_no) {
    return yes_no ? MessageBoxW(nullptr, text, title, MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) == IDYES
                  : (MessageBoxW(nullptr, text, title, MB_ICONERROR), true);
}

fs::path MatchCase(const fs::path& dir, const std::string& name) { return dir / name; }

bool IsIso(const fs::path& p) {
    std::wstring ext = p.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
    return ext == L".iso";
}

std::wstring FileName(const fs::path& p) { return p.filename().wstring(); }

#else

// wide text from the game's info, UTF-8 for the terminal and the other way for names from the disk
std::string ToUtf8(const std::wstring& w) {
    std::string out;
    for (wchar_t ch : w) {
        uint32_t c = uint32_t(ch);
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

// lenient: a byte that is no valid UTF-8 comes through as itself, a name must never make this throw
std::wstring FromUtf8(const std::string& s) {
    std::wstring out;
    for (size_t i = 0; i < s.size();) {
        uint8_t b = uint8_t(s[i]);
        int n = b < 0x80 ? 0 : (b >> 5) == 6 ? 1 : (b >> 4) == 14 ? 2 : (b >> 3) == 30 ? 3 : -1;  // continuation bytes to come
        uint32_t c = b;
        bool ok = n >= 0 && i + size_t(n) < s.size();
        if (ok && n > 0) {
            c = b & (0x3Fu >> n);
            for (int k = 1; k <= n && ok; k++) {
                uint8_t cb = uint8_t(s[i + size_t(k)]);
                if ((cb & 0xC0) != 0x80) ok = false;
                else c = (c << 6) | (cb & 0x3Fu);
            }
        }
        if (ok) {
            out += wchar_t(c);
            i += size_t(n) + 1;
        } else {
            out += wchar_t(b);
            i++;
        }
    }
    return out;
}

bool Ask(const wchar_t* title, const wchar_t* text, bool yes_no) {
    if (PlatformMessageBox) return PlatformMessageBox(title, text, yes_no, !yes_no);
    std::cerr << "\n" << ToUtf8(title) << "\n" << ToUtf8(text) << "\n";
    if (!yes_no) return true;
    // without a terminal to answer on, the safe answer is no
    if (!isatty(STDIN_FILENO)) return false;
    std::cerr << "[y/N] " << std::flush;
    std::string answer;
    std::getline(std::cin, answer);
    return !answer.empty() && (answer[0] == 'y' || answer[0] == 'Y');
}

// Xbox names ignore case and so do the files of a game extracted on another system, a Linux file system does not
fs::path MatchCase(const fs::path& dir, const std::string& name) {
    std::error_code ec;
    if (fs::exists(dir / name, ec)) return dir / name;
    auto lower = [](std::string s) {
        for (char& c : s) c = char(std::tolower(uint8_t(c)));
        return s;
    };
    std::string want = lower(name);
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (lower(e.path().filename().string()) == want) return e.path();
    return dir / name;
}

bool IsIso(const fs::path& p) {
    std::string ext = p.extension().string();
    for (char& c : ext) c = char(std::tolower(uint8_t(c)));
    return ext == ".iso";
}

std::wstring FileName(const fs::path& p) { return FromUtf8(p.filename().string()); }

#endif

bool ReadHostFile(const fs::path& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

}  // namespace

std::string Sha1(const std::vector<uint8_t>& data) {
    alignas(8) uint8_t ctx[128];
    uint8_t digest[20];
    crypto::ShaInit(ctx);
    crypto::ShaUpdate(ctx, data.data(), data.size());
    crypto::ShaFinal(ctx, digest);
    std::string hex;
    for (uint8_t b : digest) {
        hex += "0123456789abcdef"[b >> 4];
        hex += "0123456789abcdef"[b & 15];
    }
    return hex;
}

bool FindGame(GameFiles& game) {
    fs::path assets = FindAssets();
    std::vector<fs::path> isos;
    std::error_code ec;
    if (!assets.empty())
        for (auto& e : fs::directory_iterator(assets, ec))
            if (IsIso(e.path()) && e.is_regular_file(ec)) isos.push_back(e.path());
    std::sort(isos.begin(), isos.end());

    // the first copy with this xbe wins, the extracted files before any image; another release is kept to offer
    GameFiles other;
    std::unique_ptr<kernel::Disc> other_disc;
    fs::path other_name;
    auto consider = [&](const fs::path& name, std::vector<uint8_t> xbe, std::unique_ptr<kernel::Disc> disc) {
        std::string sha = Sha1(xbe);
        bool match = Runs(sha);
        LOGR("Game: %s in %s, sha1 %s%s", IMAGE_XBE, name.string().c_str(), sha.c_str(), match ? "" : ", another release");
        if (match) {
            game = {assets, std::move(xbe)};
            kernel::MountDisc(std::move(disc));
            return true;
        }
        if (other_name.empty()) {
            other = {assets, std::move(xbe)};
            other_disc = std::move(disc);
            other_name = name;
        }
        return false;
    };

    std::vector<uint8_t> xbe;
    if (!assets.empty() && ReadHostFile(MatchCase(assets, IMAGE_XBE), xbe) && consider(assets, std::move(xbe), nullptr)) return true;
    for (const fs::path& iso : isos) {
        auto disc = std::make_unique<kernel::Disc>();
        std::string error;
        if (!disc->Open(iso, error)) {
            LOGW("game: %s: %s", iso.string().c_str(), error.c_str());
            continue;
        }
        if (!disc->Load(IMAGE_XBE, xbe)) {
            LOGW("game: %s has no %s", iso.string().c_str(), IMAGE_XBE);
            continue;
        }
        if (consider(iso, std::move(xbe), std::move(disc))) return true;
    }

    if (other_name.empty()) {
        Ask(kGame.short_title, kGame.missing, false);
        return false;
    }
    std::wstring text = FileName(other_name) +
        L" is a different release of the game than this build was made from, and will most likely "
        L"crash.\n\nStart it anyway?";
    if (!Ask(kGame.short_title, text.c_str(), true)) return false;
    game = std::move(other);
    kernel::MountDisc(std::move(other_disc));
    return true;
}

}  // namespace app
