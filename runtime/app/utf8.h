#pragma once
// UTF-8 for the text the game keeps wide (wchar_t is UTF-32 here), as SDL and the file system take it
#ifndef _WIN32
#include <cstdint>
#include <string>

namespace app {

inline std::string Utf8(const wchar_t* w) {
    std::string out;
    for (; w && *w; w++) {
        uint32_t c = uint32_t(*w);
        if (c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) c = 0xFFFD;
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

inline std::string Utf8(const std::wstring& w) { return Utf8(w.c_str()); }

// a malformed byte becomes U+FFFD
inline std::wstring Wide(const std::string& s) {
    std::wstring out;
    for (size_t i = 0; i < s.size();) {
        uint8_t b = uint8_t(s[i]);
        int extra = b < 0x80 ? 0 : (b >> 5) == 6 ? 1 : (b >> 4) == 14 ? 2 : (b >> 3) == 30 ? 3 : -1;
        uint32_t c = extra == 0 ? b : extra == 1 ? b & 0x1F : extra == 2 ? b & 0x0F : b & 0x07;
        if (extra < 0 || i + size_t(extra) >= s.size()) {  // not a lead byte, or cut short
            out += L'\xFFFD';
            i++;
            continue;
        }
        bool ok = true;
        for (int k = 1; k <= extra; k++) {
            uint8_t n = uint8_t(s[i + size_t(k)]);
            if ((n & 0xC0) != 0x80) {
                ok = false;
                break;
            }
            c = (c << 6) | (n & 0x3F);
        }
        if (!ok) {
            out += L'\xFFFD';
            i++;
            continue;
        }
        out += wchar_t(c > 0x10FFFF || (c >= 0xD800 && c < 0xE000) ? 0xFFFD : c);
        i += size_t(extra) + 1;
    }
    return out;
}

}  // namespace app
#endif
