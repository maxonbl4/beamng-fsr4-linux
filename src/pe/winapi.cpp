// Our implementations of the Windows APIs the FSR Vulkan DLL imports.
// Everything here is called FROM Windows code, so it uses the Microsoft x64
// calling convention (MSABI). Strings: char = UTF-8/ASCII, "wide" = UTF-16.
#include "pe.h"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <linux/futex.h>
#include <mutex>
#include <string>
#include <strings.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

typedef uint16_t WCHAR16;
typedef int BOOL;
typedef uint32_t DWORD;

std::string msFormat(const char* fmt, char* va, bool wideMode, bool legacyWide);  // msprintf.cpp

namespace {

thread_local DWORD t_lastError = 0;
void setLastError(DWORD e) { t_lastError = e; }

// --- UTF helpers -------------------------------------------------------------
std::string w2u(const WCHAR16* s, int n = -1) {
    std::string out;
    if (!s) return out;
    for (int i = 0; n < 0 ? s[i] != 0 : i < n; ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && (n < 0 || i + 1 < n) && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00); ++i;
        }
        if (c < 0x80) out += (char)c;
        else if (c < 0x800) { out += (char)(0xC0 | (c >> 6)); out += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { out += (char)(0xE0 | (c >> 12)); out += (char)(0x80 | ((c >> 6) & 0x3F)); out += (char)(0x80 | (c & 0x3F)); }
        else { out += (char)(0xF0 | (c >> 18)); out += (char)(0x80 | ((c >> 12) & 0x3F)); out += (char)(0x80 | ((c >> 6) & 0x3F)); out += (char)(0x80 | (c & 0x3F)); }
    }
    return out;
}
std::vector<WCHAR16> u2w(const char* s, int n = -1) {
    std::vector<WCHAR16> out;
    if (!s) return out;
    const unsigned char* p = (const unsigned char*)s;
    size_t len = n < 0 ? strlen(s) : (size_t)n;
    for (size_t i = 0; i < len;) {
        uint32_t c = p[i];
        int extra = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : 0;
        if (extra) { c &= (0x3F >> extra); for (int k = 1; k <= extra && i + k < len; ++k) c = (c << 6) | (p[i + k] & 0x3F); }
        i += 1 + extra;
        if (c >= 0x10000) { c -= 0x10000; out.push_back((WCHAR16)(0xD800 + (c >> 10))); out.push_back((WCHAR16)(0xDC00 + (c & 0x3FF))); }
        else out.push_back((WCHAR16)c);
    }
    return out;
}
size_t wlen(const WCHAR16* s) { size_t n = 0; while (s[n]) ++n; return n; }

// --- futex locks (SRWLOCK / CONDITION_VARIABLE are one zeroed pointer) --------
long futex(int* a, int op, int v, const timespec* ts) { return syscall(SYS_futex, a, op, v, ts, nullptr, 0); }
void lockWord(int* w) {
    int c = 0;
    if (__atomic_compare_exchange_n(w, &c, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (c != 2) c = __atomic_exchange_n(w, 2, __ATOMIC_ACQUIRE);
    while (c != 0) { futex(w, FUTEX_WAIT_PRIVATE, 2, nullptr); c = __atomic_exchange_n(w, 2, __ATOMIC_ACQUIRE); }
}
void unlockWord(int* w) {
    if (__atomic_exchange_n(w, 0, __ATOMIC_RELEASE) == 2) futex(w, FUTEX_WAKE_PRIVATE, 1, nullptr);
}

// --- module handles ----------------------------------------------------------
void* const kVulkanHandle = (void*)0x7fff00001000ull;   // fake HMODULE for vulkan-1.dll

uint64_t monoNs() { timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec; }

// ============================================================================
// KERNEL32
// ============================================================================
MSABI void k_AcquireSRWLockExclusive(void* l) { lockWord((int*)l); }
MSABI void k_ReleaseSRWLockExclusive(void* l) { unlockWord((int*)l); }
MSABI void k_WakeAllConditionVariable(void* cv) {
    __atomic_fetch_add((int*)cv, 1, __ATOMIC_RELEASE);
    futex((int*)cv, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr);
}
MSABI BOOL k_SleepConditionVariableSRW(void* cv, void* srw, DWORD ms, uint32_t /*flags*/) {
    int seq = __atomic_load_n((int*)cv, __ATOMIC_ACQUIRE);
    unlockWord((int*)srw);
    long r;
    if (ms == 0xFFFFFFFFu) r = futex((int*)cv, FUTEX_WAIT_PRIVATE, seq, nullptr);
    else { timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L}; r = futex((int*)cv, FUTEX_WAIT_PRIVATE, seq, &ts); }
    int e = errno;
    lockWord((int*)srw);
    if (r != 0 && e == ETIMEDOUT) { setLastError(1460 /* ERROR_TIMEOUT */); return 0; }
    return 1;
}
MSABI BOOL k_IsProcessorFeaturePresent(DWORD f) {
    switch (f) {
        case 23: return 0;                       // PF_FASTFAIL_AVAILABLE: keep int 0x29 out of the picture
        case 6: case 10: return 1;               // SSE / SSE2
        case 13: return __builtin_cpu_supports("sse3");
        case 36: return __builtin_cpu_supports("ssse3");
        case 37: return __builtin_cpu_supports("sse4.1");
        case 38: return __builtin_cpu_supports("sse4.2");
        case 39: return __builtin_cpu_supports("avx");
        case 40: return __builtin_cpu_supports("avx2");
        case 41: return __builtin_cpu_supports("avx512f");
        default: return 0;
    }
}
MSABI BOOL k_TerminateProcess(void*, uint32_t code) {
    char b[64]; snprintf(b, sizeof b, "TerminateProcess(%u)", code); pe::escape(b);
}
MSABI void* k_GetCurrentProcess() { return (void*)(intptr_t)-1; }
MSABI void* k_SetUnhandledExceptionFilter(void*) { return nullptr; }
MSABI long k_UnhandledExceptionFilter(void*) { pe::logf("UnhandledExceptionFilter called"); return 1; }
MSABI void* k_RtlVirtualUnwind(uint32_t, uint64_t, uint64_t, void*, void*, void**, uint64_t*, void*) { return nullptr; }
MSABI void* k_RtlLookupFunctionEntry(uint64_t, uint64_t* base, void*) { if (base) *base = 0; return nullptr; }
MSABI void k_RtlCaptureContext(void* ctx) { if (ctx) memset(ctx, 0, 1232); }
MSABI uint64_t k_GetTickCount64() { return monoNs() / 1000000ull; }
MSABI BOOL k_QueryPerformanceCounter(int64_t* c) { if (c) *c = (int64_t)(monoNs() / 100); return 1; }  // 10 MHz like Windows
MSABI BOOL k_QueryPerformanceFrequency(int64_t* f) { if (f) *f = 10000000; return 1; }
MSABI DWORD k_GetCurrentThreadId() { return (DWORD)syscall(SYS_gettid); }
MSABI DWORD k_GetCurrentProcessId() { return (DWORD)getpid(); }
MSABI void k_GetSystemTimeAsFileTime(uint64_t* ft) {
    timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    if (ft) *ft = ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)ts.tv_nsec / 100;
}
MSABI int k_MultiByteToWideChar(uint32_t, DWORD, const char* src, int cb, WCHAR16* dst, int cch) {
    if (!src) return 0;
    std::vector<WCHAR16> w = u2w(src, cb < 0 ? -1 : cb);
    if (cb < 0) w.push_back(0);
    if (cch == 0) return (int)w.size();
    if ((int)w.size() > cch) { setLastError(122); return 0; }
    memcpy(dst, w.data(), w.size() * 2);
    return (int)w.size();
}
MSABI int k_WideCharToMultiByte(uint32_t, DWORD, const WCHAR16* src, int cch, char* dst, int cb, const char*, BOOL* used) {
    if (used) *used = 0;
    if (!src) return 0;
    std::string s = w2u(src, cch);
    size_t n = s.size() + (cch < 0 ? 1 : 0);
    if (cb == 0) return (int)n;
    if ((int)n > cb) { setLastError(122); return 0; }
    memcpy(dst, s.c_str(), n);
    return (int)n;
}
MSABI BOOL k_DisableThreadLibraryCalls(void*) { return 1; }
MSABI void k_InitializeSListHead(void* h) { if (h) memset(h, 0, 16); }
MSABI void k_OutputDebugStringA(const char* s) { pe::logf("[dll] %s", s ? s : ""); }
MSABI void k_OutputDebugStringW(const WCHAR16* s) { pe::logf("[dll] %s", w2u(s).c_str()); }

bool nameIs(const char* name, const char* want) {
    if (!name) return false;
    const char* slash = strrchr(name, '\\');
    if (slash) name = slash + 1;
    size_t n = strlen(want);
    return strncasecmp(name, want, n) == 0 && (name[n] == 0 || strcasecmp(name + n, ".dll") == 0);
}
MSABI void* k_GetModuleHandleA(const char* name) {
    if (!name) return (void*)pe::moduleBase(pe::mainModule());
    if (nameIs(name, "vulkan-1")) return kVulkanHandle;
    if (nameIs(name, "amd_fidelityfx_upscaler_vk")) return (void*)pe::moduleBase(pe::mainModule());
    pe::logf("GetModuleHandleA(%s) -> NULL", name);
    setLastError(126);
    return nullptr;
}
MSABI void* k_LoadLibraryExA(const char* name, void*, DWORD) {
    if (name && nameIs(name, "vulkan-1")) { pe::logf("LoadLibrary(%s) -> vulkan wrapper", name); return kVulkanHandle; }
    pe::logf("LoadLibrary(%s) -> not found", name ? name : "(null)");
    setLastError(126 /* ERROR_MOD_NOT_FOUND */);
    return nullptr;
}
MSABI void* k_LoadLibraryA(const char* name) { return k_LoadLibraryExA(name, nullptr, 0); }
MSABI BOOL k_FreeLibrary(void*) { return 1; }
MSABI void* k_GetProcAddress(void* mod, const char* name) {
    if ((uintptr_t)name < 0x10000) { pe::logf("GetProcAddress by ordinal %u -> NULL", (unsigned)(uintptr_t)name); return nullptr; }
    if (mod == kVulkanHandle) {
        if (!strcmp(name, "vkGetDeviceProcAddr")) return pe::vkGetDeviceProcAddrWrapper();
        if (!strcmp(name, "vkGetInstanceProcAddr")) return pe::vkGetInstanceProcAddrWrapper();
        void* w = pe::vkWrapperFor(name);
        if (!w) pe::logf("GetProcAddress(vulkan-1, %s) -> no wrapper", name);
        return w;
    }
    if (pe::mainModule() && (uintptr_t)mod == pe::moduleBase(pe::mainModule()))
        return pe::getExport(pe::mainModule(), name);
    pe::logf("GetProcAddress(%p, %s) -> NULL", mod, name);
    return nullptr;
}
MSABI void k_DebugBreak() { pe::logf("DebugBreak() ignored"); }
MSABI BOOL k_IsDebuggerPresent() { return 0; }
MSABI DWORD k_GetModuleFileNameA(void* mod, char* buf, DWORD size) {
    const char* p = mod == kVulkanHandle ? "C:\\Windows\\System32\\vulkan-1.dll"
                                         : "C:\\fsr4-ngx\\amd_fidelityfx_upscaler_vk.dll";
    if (!buf || !size) return 0;
    size_t n = strlen(p);
    if (n >= size) { memcpy(buf, p, size - 1); buf[size - 1] = 0; setLastError(122); return size; }
    memcpy(buf, p, n + 1);
    return (DWORD)n;
}

// ============================================================================
// VERSION.dll  (no version resources available -> fail like a missing file)
// ============================================================================
MSABI DWORD v_GetFileVersionInfoSizeA(const char* f, DWORD* h) { if (h) *h = 0; pe::logf("GetFileVersionInfoSizeA(%s) -> 0", f ? f : ""); setLastError(2); return 0; }
MSABI BOOL v_GetFileVersionInfoA(const char*, DWORD, DWORD, void*) { setLastError(2); return 0; }
MSABI BOOL v_VerQueryValueA(const void*, const char*, void** p, uint32_t* n) { if (p) *p = nullptr; if (n) *n = 0; return 0; }

// ============================================================================
// VCRUNTIME140 / VCRUNTIME140_1
// ============================================================================
MSABI void* c_memcpy(void* d, const void* s, size_t n) { return memcpy(d, s, n); }
MSABI void* c_memmove(void* d, const void* s, size_t n) { return memmove(d, s, n); }
MSABI void* c_memset(void* d, int c, size_t n) { return memset(d, c, n); }
MSABI int c_memcmp(const void* a, const void* b, size_t n) { return memcmp(a, b, n); }

// _ThrowInfo (image-relative, x64): attributes, pmfnUnwind, pForwardCompat, pCatchableTypeArray
// CatchableTypeArray: nCatchableTypes, arrayOfCatchableTypes[] (RVAs)
// CatchableType: properties, pType (RVA -> TypeDescriptor {vptr, spare, name[]})
MSABI void c_CxxThrowException(void* obj, void* throwInfo) {
    char what[256] = "C++ exception";
    uintptr_t base = pe::moduleBase(pe::mainModule());
    if (throwInfo && base) {
        const int32_t* ti = (const int32_t*)throwInfo;
        const int32_t* cta = (const int32_t*)(base + (uint32_t)ti[3]);
        if (cta[0] > 0) {
            const int32_t* ct = (const int32_t*)(base + (uint32_t)cta[1]);
            const char* tname = (const char*)(base + (uint32_t)ct[1] + 16);
            snprintf(what, sizeof what, "C++ exception of type %s", tname);
        }
        // std::exception: { vptr; __std_exception_data { const char* what; bool free; } }
        if (obj && strstr(what, "exception")) {
            const char* msg = *(const char* const*)((const uint8_t*)obj + 8);
            if (msg && (uintptr_t)msg > 0x10000) {
                size_t l = strlen(what);
                snprintf(what + l, sizeof what - l, ": %.120s", msg);
            }
        }
    }
    pe::escape(what);
}
MSABI void c_std_type_info_destroy_list(void*) {}
MSABI int c_C_specific_handler(void*, void*, void*, void*) { return 1; /* ExceptionContinueSearch */ }
MSABI int c_CxxFrameHandler4(void*, void*, void*, void*) { return 1; }
struct StdExceptionData { const char* what; bool doFree; };
MSABI void c_std_exception_copy(const StdExceptionData* from, StdExceptionData* to) {
    if (from->doFree && from->what) { to->what = strdup(from->what); to->doFree = true; }
    else { to->what = from->what; to->doFree = false; }
}
MSABI void c_std_exception_destroy(StdExceptionData* d) { if (d->doFree) free((void*)d->what); d->what = nullptr; d->doFree = false; }
MSABI void c_purecall() { pe::escape("pure virtual call"); }
MSABI void c_std_terminate() { pe::escape("std::terminate"); }

// ============================================================================
// UCRT (api-ms-win-crt-*)
// ============================================================================
MSABI void* u_malloc(size_t n) { return malloc(n ? n : 1); }
MSABI void u_free(void* p) { free(p); }
MSABI void* u_calloc(size_t a, size_t b) { return calloc(a ? a : 1, b ? b : 1); }
MSABI int u_callnewh(size_t) { return 0; }

typedef void (MSABI *PVFV)();
typedef int (MSABI *PIFV)();
MSABI void u_initterm(PVFV* a, PVFV* b) { for (; a < b; ++a) if (*a) (*a)(); }
MSABI int u_initterm_e(PIFV* a, PIFV* b) { for (; a < b; ++a) if (*a) { int r = (*a)(); if (r) return r; } return 0; }
MSABI int u_seh_filter_dll(unsigned long, void*) { return 0; }
MSABI int u_configure_narrow_argv(int) { return 0; }
MSABI int u_initialize_narrow_environment() { return 0; }
struct OnexitTable { PVFV* first; PVFV* last; PVFV* end; };
MSABI int u_initialize_onexit_table(OnexitTable* t) { if (t) t->first = t->last = t->end = nullptr; return 0; }
MSABI int u_register_onexit_function(OnexitTable* t, PVFV fn) {
    if (!t) return -1;
    size_t n = t->last - t->first, cap = t->end - t->first;
    if (n == cap) {
        size_t nc = cap ? cap * 2 : 16;
        PVFV* p = (PVFV*)realloc(t->first, nc * sizeof(PVFV));
        if (!p) return -1;
        t->first = p; t->last = p + n; t->end = p + nc;
    }
    *t->last++ = fn;
    return 0;
}
MSABI int u_execute_onexit_table(OnexitTable* t) {
    if (!t || !t->first) return 0;
    for (PVFV* p = t->last; p > t->first;) { --p; if (*p) (*p)(); }
    free(t->first); t->first = t->last = t->end = nullptr;
    return 0;
}
MSABI int u_crt_atexit(PVFV) { return 0; }   // process teardown is not our business
MSABI void u_cexit() {}
MSABI void u_invoke_watson(const WCHAR16*, const WCHAR16*, const WCHAR16*, unsigned, uintptr_t) { pe::escape("_invoke_watson"); }

// printf family: the va_list is a plain char* in the Microsoft ABI.
MSABI int u_stdio_common_vsprintf(uint64_t opts, char* buf, size_t count, const char* fmt, void*, char* va) {
    std::string s = msFormat(fmt, va, false, (opts & 4) != 0);
    if (!buf || !count) return (int)s.size();
    if (s.size() < count) { memcpy(buf, s.c_str(), s.size() + 1); return (int)s.size(); }
    memcpy(buf, s.data(), count - 1); buf[count - 1] = 0;
    return (opts & 2) ? (int)s.size() : -1;
}
MSABI int u_stdio_common_vswprintf_s(uint64_t opts, WCHAR16* buf, size_t count, const WCHAR16* fmt, void*, char* va) {
    std::string f8 = w2u(fmt);
    std::string s = msFormat(f8.c_str(), va, true, (opts & 4) != 0);
    std::vector<WCHAR16> w = u2w(s.c_str());
    if (!buf || !count) return -1;
    if (w.size() + 1 > count) { buf[0] = 0; return -1; }
    memcpy(buf, w.data(), w.size() * 2); buf[w.size()] = 0;
    return (int)w.size();
}

MSABI int u_wcscpy_s(WCHAR16* d, size_t n, const WCHAR16* s) {
    if (!d || !n) return 22;
    if (!s) { d[0] = 0; return 22; }
    size_t l = wlen(s);
    if (l + 1 > n) { d[0] = 0; return 34; }
    memcpy(d, s, (l + 1) * 2);
    return 0;
}
MSABI int u_strcmp(const char* a, const char* b) { return strcmp(a, b); }
MSABI int u_strncpy_s(char* d, size_t dsz, const char* s, size_t cnt) {
    if (!d || !dsz) return 22;
    if (!s) { d[0] = 0; return 22; }
    size_t l = strnlen(s, cnt == (size_t)-1 ? (size_t)-1 : cnt);
    if (cnt == (size_t)-1 /* _TRUNCATE */) { if (l >= dsz) { memcpy(d, s, dsz - 1); d[dsz - 1] = 0; return 80; } }
    else if (l >= dsz) { d[0] = 0; return 34; }
    memcpy(d, s, l); d[l] = 0;
    return 0;
}

MSABI double m_log2(double x) { return log2(x); }
MSABI float m_floorf(float x) { return floorf(x); }
MSABI double m_floor(double x) { return floor(x); }
MSABI float m_cosf(float x) { return cosf(x); }
MSABI float m_sinf(float x) { return sinf(x); }
MSABI float m_tanf(float x) { return tanf(x); }
MSABI float m_atanf(float x) { return atanf(x); }
MSABI float m_powf(float a, float b) { return powf(a, b); }
MSABI float m_roundf(float x) { return roundf(x); }
MSABI float m_log2f(float x) { return log2f(x); }
MSABI float m_exp2f(float x) { return exp2f(x); }
short msClass(double x) {
    switch (std::fpclassify(x)) {
        case FP_INFINITE: return 1; case FP_NAN: return 2; case FP_NORMAL: return -1;
        case FP_SUBNORMAL: return -2; default: return 0;
    }
}
MSABI short m_dclass(double x) { return msClass(x); }
MSABI short m_ldclass(double x) { return msClass(x); }   // long double == double on MSVC
MSABI short m_fdclass(float x) { return msClass(x); }
MSABI int m_dsign(double x) { return std::signbit(x) ? 0x8000 : 0; }
MSABI int m_ldsign(double x) { return std::signbit(x) ? 0x8000 : 0; }
MSABI int m_fdsign(float x) { return std::signbit(x) ? 0x8000 : 0; }

MSABI int u_getenv_s(size_t* ret, char* buf, size_t n, const char* name) {
    const char* v = name ? getenv(name) : nullptr;
    if (!v) { if (ret) *ret = 0; if (buf && n) buf[0] = 0; return 0; }
    size_t l = strlen(v) + 1;
    if (ret) *ret = l;
    if (!buf || !n) return 0;
    if (l > n) { buf[0] = 0; return 34; }
    memcpy(buf, v, l);
    return 0;
}

// ============================================================================
// MSVCP140 (only what the DLL imports; locale internals are minimal)
// ============================================================================
std::mutex g_mtxTableLock;
std::unordered_map<void*, std::recursive_mutex*> g_mtxTable;
std::recursive_mutex* mtxFor(void* p) {
    std::lock_guard<std::mutex> lk(g_mtxTableLock);
    auto& m = g_mtxTable[p];
    if (!m) m = new std::recursive_mutex;
    return m;
}
MSABI void p_Mtx_init_in_situ(void* m, int) { mtxFor(m); }
MSABI int p_Mtx_lock(void* m) { mtxFor(m)->lock(); return 0; }
MSABI int p_Mtx_unlock(void* m) { mtxFor(m)->unlock(); return 0; }

std::recursive_mutex g_lockits[16];
MSABI void* p_Lockit_ctor(void* self, int kind) { int k = (kind >= 0 && kind < 16) ? kind : 0; *(int*)self = k; g_lockits[k].lock(); return self; }
MSABI void p_Lockit_dtor(void* self) { g_lockits[*(int*)self].unlock(); }

MSABI void p_Throw_Cpp_error(int code) { char b[64]; snprintf(b, sizeof b, "std::_Throw_Cpp_error(%d)", code); pe::escape(b); }
MSABI void p_Xlength_error(const char* m) { char b[160]; snprintf(b, sizeof b, "std::length_error: %s", m ? m : ""); pe::escape(b); }
MSABI void p_Xbad_alloc() { pe::escape("std::bad_alloc"); }

// facet: { vptr; uint32_t refs }
MSABI void* p_facet_ctor(void* self, size_t refs) { *(uint32_t*)((uint8_t*)self + 8) = (uint32_t)refs; return self; }
MSABI void p_facet_dtor(void*) {}
MSABI void p_facet_Incref(void* self) { __atomic_add_fetch((uint32_t*)((uint8_t*)self + 8), 1, __ATOMIC_ACQ_REL); }
MSABI void* p_facet_Decref(void* self) {
    uint32_t* r = (uint32_t*)((uint8_t*)self + 8);
    if (*r == 0) return nullptr;   // refs 0 == "static/never delete" in practice for us
    return __atomic_sub_fetch(r, 1, __ATOMIC_ACQ_REL) == 0 ? self : nullptr;
}
MSABI void* p_Locinfo_ctor(void* self, const char*) { return self; }
MSABI void p_Locinfo_dtor(void*) {}
const char kTrue[] = "true", kFalse[] = "false";
MSABI const char* p_Gettrue(const void*) { return kTrue; }
MSABI const char* p_Getfalse(const void*) { return kFalse; }
struct MsLconv {
    char *decimal_point, *thousands_sep, *grouping, *int_curr_symbol, *currency_symbol, *mon_decimal_point,
         *mon_thousands_sep, *mon_grouping, *positive_sign, *negative_sign;
    char int_frac_digits, frac_digits, p_cs_precedes, p_sep_by_space, n_cs_precedes, n_sep_by_space, p_sign_posn, n_sign_posn;
    WCHAR16 *_W_decimal_point, *_W_thousands_sep, *_W_int_curr_symbol, *_W_currency_symbol, *_W_mon_decimal_point,
            *_W_mon_thousands_sep, *_W_positive_sign, *_W_negative_sign;
};
char kDot[] = ".", kEmpty[] = "";
WCHAR16 kWDot[] = {'.', 0}, kWEmpty[] = {0};
MsLconv g_lconv = {kDot, kEmpty, kEmpty, kEmpty, kEmpty, kDot, kEmpty, kEmpty, kEmpty, kEmpty,
                   127, 127, 127, 127, 127, 127, 127, 127,
                   kWDot, kWEmpty, kWEmpty, kWEmpty, kWDot, kWEmpty, kWEmpty, kWEmpty};
MSABI const void* p_Getlconv(const void*) { return &g_lconv; }
struct Cvtvec { uint32_t page, mbcurmax; int isclocale; uint8_t isleadbyte[32]; };
MSABI Cvtvec* p_Getcvt(const void*, Cvtvec* ret) { memset(ret, 0, sizeof *ret); ret->mbcurmax = 1; ret->isclocale = 1; return ret; }
MSABI int p_Mbrtowc(WCHAR16* pwc, const char* s, size_t n, void*, const void*) {
    if (!s) return 0;
    if (!n) return -2;
    if (pwc) *pwc = (unsigned char)*s;
    return *s ? 1 : 0;
}
MSABI void* p_Getgloballocale() { pe::escape("std::locale::_Getgloballocale (not implemented)"); }
MSABI void* p_locale_Init(bool) { pe::escape("std::locale::_Init (not implemented)"); }
int g_Id_cnt = 0;
size_t g_numpunct_char_id = 0, g_numpunct_wchar_id = 0;

// ============================================================================
// Table
// ============================================================================
struct Entry { const char* dll; const char* name; void* ptr; bool data; };
#define F(dll, name, fn) {dll, name, (void*)&fn, false}
#define D(dll, name, var) {dll, name, (void*)&var, true}
const Entry kTable[] = {
    // kernel32
    F("kernel32", "WakeAllConditionVariable", k_WakeAllConditionVariable),
    F("kernel32", "AcquireSRWLockExclusive", k_AcquireSRWLockExclusive),
    F("kernel32", "ReleaseSRWLockExclusive", k_ReleaseSRWLockExclusive),
    F("kernel32", "SleepConditionVariableSRW", k_SleepConditionVariableSRW),
    F("kernel32", "IsProcessorFeaturePresent", k_IsProcessorFeaturePresent),
    F("kernel32", "TerminateProcess", k_TerminateProcess),
    F("kernel32", "GetCurrentProcess", k_GetCurrentProcess),
    F("kernel32", "SetUnhandledExceptionFilter", k_SetUnhandledExceptionFilter),
    F("kernel32", "UnhandledExceptionFilter", k_UnhandledExceptionFilter),
    F("kernel32", "RtlVirtualUnwind", k_RtlVirtualUnwind),
    F("kernel32", "RtlLookupFunctionEntry", k_RtlLookupFunctionEntry),
    F("kernel32", "RtlCaptureContext", k_RtlCaptureContext),
    F("kernel32", "GetTickCount64", k_GetTickCount64),
    F("kernel32", "QueryPerformanceCounter", k_QueryPerformanceCounter),
    F("kernel32", "QueryPerformanceFrequency", k_QueryPerformanceFrequency),
    F("kernel32", "GetCurrentThreadId", k_GetCurrentThreadId),
    F("kernel32", "GetCurrentProcessId", k_GetCurrentProcessId),
    F("kernel32", "GetSystemTimeAsFileTime", k_GetSystemTimeAsFileTime),
    F("kernel32", "MultiByteToWideChar", k_MultiByteToWideChar),
    F("kernel32", "WideCharToMultiByte", k_WideCharToMultiByte),
    F("kernel32", "DisableThreadLibraryCalls", k_DisableThreadLibraryCalls),
    F("kernel32", "InitializeSListHead", k_InitializeSListHead),
    F("kernel32", "OutputDebugStringA", k_OutputDebugStringA),
    F("kernel32", "OutputDebugStringW", k_OutputDebugStringW),
    F("kernel32", "GetModuleHandleA", k_GetModuleHandleA),
    F("kernel32", "LoadLibraryA", k_LoadLibraryA),
    F("kernel32", "LoadLibraryExA", k_LoadLibraryExA),
    F("kernel32", "GetProcAddress", k_GetProcAddress),
    F("kernel32", "FreeLibrary", k_FreeLibrary),
    F("kernel32", "DebugBreak", k_DebugBreak),
    F("kernel32", "IsDebuggerPresent", k_IsDebuggerPresent),
    F("kernel32", "GetModuleFileNameA", k_GetModuleFileNameA),
    // version
    F("version", "GetFileVersionInfoSizeA", v_GetFileVersionInfoSizeA),
    F("version", "GetFileVersionInfoA", v_GetFileVersionInfoA),
    F("version", "VerQueryValueA", v_VerQueryValueA),
    // vcruntime140 (+_1)
    F("vcruntime140", "memcpy", c_memcpy),
    F("vcruntime140", "memmove", c_memmove),
    F("vcruntime140", "memset", c_memset),
    F("vcruntime140", "memcmp", c_memcmp),
    F("vcruntime140", "_CxxThrowException", c_CxxThrowException),
    F("vcruntime140", "__std_type_info_destroy_list", c_std_type_info_destroy_list),
    F("vcruntime140", "__C_specific_handler", c_C_specific_handler),
    F("vcruntime140", "__std_exception_copy", c_std_exception_copy),
    F("vcruntime140", "__std_exception_destroy", c_std_exception_destroy),
    F("vcruntime140", "_purecall", c_purecall),
    F("vcruntime140", "__std_terminate", c_std_terminate),
    F("vcruntime140_1", "__CxxFrameHandler4", c_CxxFrameHandler4),
    // ucrt
    F("ucrt", "malloc", u_malloc),
    F("ucrt", "free", u_free),
    F("ucrt", "calloc", u_calloc),
    F("ucrt", "_callnewh", u_callnewh),
    F("ucrt", "__stdio_common_vsprintf", u_stdio_common_vsprintf),
    F("ucrt", "__stdio_common_vswprintf_s", u_stdio_common_vswprintf_s),
    F("ucrt", "_initterm", u_initterm),
    F("ucrt", "_initterm_e", u_initterm_e),
    F("ucrt", "_seh_filter_dll", u_seh_filter_dll),
    F("ucrt", "_configure_narrow_argv", u_configure_narrow_argv),
    F("ucrt", "_initialize_narrow_environment", u_initialize_narrow_environment),
    F("ucrt", "_initialize_onexit_table", u_initialize_onexit_table),
    F("ucrt", "_register_onexit_function", u_register_onexit_function),
    F("ucrt", "_invoke_watson", u_invoke_watson),
    F("ucrt", "_execute_onexit_table", u_execute_onexit_table),
    F("ucrt", "_crt_atexit", u_crt_atexit),
    F("ucrt", "_cexit", u_cexit),
    F("ucrt", "wcscpy_s", u_wcscpy_s),
    F("ucrt", "strcmp", u_strcmp),
    F("ucrt", "strncpy_s", u_strncpy_s),
    F("ucrt", "log2", m_log2),
    F("ucrt", "floorf", m_floorf),
    F("ucrt", "floor", m_floor),
    F("ucrt", "cosf", m_cosf),
    F("ucrt", "sinf", m_sinf),
    F("ucrt", "tanf", m_tanf),
    F("ucrt", "atanf", m_atanf),
    F("ucrt", "powf", m_powf),
    F("ucrt", "roundf", m_roundf),
    F("ucrt", "log2f", m_log2f),
    F("ucrt", "exp2f", m_exp2f),
    F("ucrt", "_dclass", m_dclass),
    F("ucrt", "_ldclass", m_ldclass),
    F("ucrt", "_fdclass", m_fdclass),
    F("ucrt", "_dsign", m_dsign),
    F("ucrt", "_ldsign", m_ldsign),
    F("ucrt", "_fdsign", m_fdsign),
    F("ucrt", "getenv_s", u_getenv_s),
    // msvcp140
    F("msvcp140", "_Mtx_init_in_situ", p_Mtx_init_in_situ),
    F("msvcp140", "_Mtx_lock", p_Mtx_lock),
    F("msvcp140", "_Mtx_unlock", p_Mtx_unlock),
    F("msvcp140", "??0_Lockit@std@@QEAA@H@Z", p_Lockit_ctor),
    F("msvcp140", "??1_Lockit@std@@QEAA@XZ", p_Lockit_dtor),
    F("msvcp140", "?_Throw_Cpp_error@std@@YAXH@Z", p_Throw_Cpp_error),
    F("msvcp140", "?_Xlength_error@std@@YAXPEBD@Z", p_Xlength_error),
    F("msvcp140", "?_Xbad_alloc@std@@YAXXZ", p_Xbad_alloc),
    F("msvcp140", "??0facet@locale@std@@IEAA@_K@Z", p_facet_ctor),
    F("msvcp140", "??1facet@locale@std@@MEAA@XZ", p_facet_dtor),
    F("msvcp140", "?_Incref@facet@locale@std@@UEAAXXZ", p_facet_Incref),
    F("msvcp140", "?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ", p_facet_Decref),
    F("msvcp140", "??0_Locinfo@std@@QEAA@PEBD@Z", p_Locinfo_ctor),
    F("msvcp140", "??1_Locinfo@std@@QEAA@XZ", p_Locinfo_dtor),
    F("msvcp140", "?_Gettrue@_Locinfo@std@@QEBAPEBDXZ", p_Gettrue),
    F("msvcp140", "?_Getfalse@_Locinfo@std@@QEBAPEBDXZ", p_Getfalse),
    F("msvcp140", "?_Getlconv@_Locinfo@std@@QEBAPEBUlconv@@XZ", p_Getlconv),
    F("msvcp140", "?_Getcvt@_Locinfo@std@@QEBA?AU_Cvtvec@@XZ", p_Getcvt),
    F("msvcp140", "_Mbrtowc", p_Mbrtowc),
    F("msvcp140", "?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", p_Getgloballocale),
    F("msvcp140", "?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z", p_locale_Init),
    D("msvcp140", "?_Id_cnt@id@locale@std@@0HA", g_Id_cnt),
    D("msvcp140", "?id@?$numpunct@D@std@@2V0locale@2@A", g_numpunct_char_id),
    D("msvcp140", "?id@?$numpunct@_W@std@@2V0locale@2@A", g_numpunct_wchar_id),
};
#undef F
#undef D

std::string normDll(const char* dll) {
    std::string s;
    for (const char* p = dll; *p; ++p) s += (char)tolower((unsigned char)*p);
    if (s.size() > 4 && s.compare(s.size() - 4, 4, ".dll") == 0) s.resize(s.size() - 4);
    if (s.rfind("api-ms-win-crt-", 0) == 0 || s == "ucrtbase") s = "ucrt";
    return s;
}

}  // namespace

namespace pe {
void* resolveImport(const char* dll, const char* name, bool& isData) {
    std::string d = normDll(dll);
    if (d == "vulkan-1") {
        isData = false;
        if (!strcmp(name, "vkGetDeviceProcAddr")) return vkGetDeviceProcAddrWrapper();
        if (!strcmp(name, "vkGetInstanceProcAddr")) return vkGetInstanceProcAddrWrapper();
        return vkWrapperFor(name);
    }
    for (const Entry& e : kTable)
        if (d == e.dll && !strcmp(name, e.name)) { isData = e.data; return e.ptr; }
    return nullptr;
}
}  // namespace pe
