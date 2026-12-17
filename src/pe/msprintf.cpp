// printf formatting for Windows callers: arguments come as a Microsoft x64
// va_list, i.e. a plain pointer to consecutive 8-byte slots. Integer sizes
// follow MSVC rules ("l" is 32-bit). Each conversion is rendered with the host
// snprintf once its value has been pulled out of the slot.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

typedef uint16_t WCHAR16;

static std::string w2u8(const WCHAR16* s) {
    std::string out;
    if (!s) return "(null)";
    for (size_t i = 0; s[i]; ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) { c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00); ++i; }
        if (c < 0x80) out += (char)c;
        else if (c < 0x800) { out += (char)(0xC0 | (c >> 6)); out += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { out += (char)(0xE0 | (c >> 12)); out += (char)(0x80 | ((c >> 6) & 0x3F)); out += (char)(0x80 | (c & 0x3F)); }
        else { out += (char)(0xF0 | (c >> 18)); out += (char)(0x80 | ((c >> 12) & 0x3F)); out += (char)(0x80 | ((c >> 6) & 0x3F)); out += (char)(0x80 | (c & 0x3F)); }
    }
    return out;
}

std::string msFormat(const char* fmt, char* va, bool wideMode, bool legacyWide) {
    std::string out;
    if (!fmt) return out;
    auto next = [&]() -> uint64_t { uint64_t v; memcpy(&v, va, 8); va += 8; return v; };
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') { out += *p; continue; }
        ++p;
        if (*p == '%') { out += '%'; continue; }
        std::string spec = "%";
        while (*p && strchr("-+ #0", *p)) spec += *p++;
        if (*p == '*') { spec += std::to_string((int)(int32_t)next()); ++p; }
        else while (*p >= '0' && *p <= '9') spec += *p++;
        if (*p == '.') {
            spec += *p++;
            if (*p == '*') { spec += std::to_string((int)(int32_t)next()); ++p; }
            else while (*p >= '0' && *p <= '9') spec += *p++;
        }
        // length
        int size = 0;            // 0 default, 1 hh, 2 h, 3 l(32), 4 64-bit
        bool wideFlag = false, narrowFlag = false;
        for (;;) {
            if (p[0] == 'h' && p[1] == 'h') { size = 1; p += 2; }
            else if (*p == 'h') { size = 2; narrowFlag = true; ++p; }
            else if (p[0] == 'l' && p[1] == 'l') { size = 4; p += 2; }
            else if (*p == 'l') { size = 3; wideFlag = true; ++p; }
            else if (*p == 'w') { wideFlag = true; ++p; }
            else if (p[0] == 'I' && p[1] == '6' && p[2] == '4') { size = 4; p += 3; }
            else if (p[0] == 'I' && p[1] == '3' && p[2] == '2') { size = 3; p += 3; }
            else if (*p == 'I' || *p == 'z' || *p == 'j' || *p == 't') { size = 4; ++p; }
            else if (*p == 'L') { ++p; }
            else break;
        }
        char conv = *p;
        if (!conv) break;
        char buf[512];
        switch (conv) {
            case 'd': case 'i': {
                int64_t v = (int64_t)next();
                if (size == 1) v = (int8_t)v; else if (size == 2) v = (int16_t)v; else if (size != 4) v = (int32_t)v;
                snprintf(buf, sizeof buf, (spec + "lld").c_str(), (long long)v); out += buf; break;
            }
            case 'u': case 'o': case 'x': case 'X': {
                uint64_t v = next();
                if (size == 1) v = (uint8_t)v; else if (size == 2) v = (uint16_t)v; else if (size != 4) v = (uint32_t)v;
                snprintf(buf, sizeof buf, (spec + "ll" + conv).c_str(), (unsigned long long)v); out += buf; break;
            }
            case 'c': case 'C': {
                uint32_t v = (uint32_t)next();
                out += (char)(v < 0x80 ? v : '?');
                break;
            }
            case 's': case 'S': {
                const void* sp = (const void*)(uintptr_t)next();
                bool wide = wideMode ? (legacyWide || wideFlag) && !narrowFlag : wideFlag;
                if (conv == 'S') wide = !wide;
                std::string s = wide ? w2u8((const WCHAR16*)sp) : (sp ? (const char*)sp : "(null)");
                snprintf(buf, sizeof buf, (spec + "s").c_str(), s.c_str());
                out += buf;
                if (s.size() >= sizeof buf) out += s.substr(sizeof buf - 1);
                break;
            }
            case 'p': {
                uint64_t v = next();
                snprintf(buf, sizeof buf, "%016llX", (unsigned long long)v); out += buf; break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                uint64_t bits = next(); double d; memcpy(&d, &bits, 8);
                snprintf(buf, sizeof buf, (spec + conv).c_str(), d); out += buf; break;
            }
            case 'n': next(); break;   // never write through %n
            default: out += '%'; out += conv; break;
        }
    }
    return out;
}
