// Minimal PE32+ loader for running one Windows DLL (AMD's FSR Vulkan DLL)
// inside a native Linux process. The DLL is treated as a black box: we map it,
// resolve its imports to our own implementations (Microsoft x64 ABI), give
// each calling thread a fake TEB so GS-relative accesses work, and call its
// exports.
#pragma once
#include <csetjmp>
#include <cstdint>
#include <string>

#define MSABI __attribute__((ms_abi))

namespace pe {

struct Module;

// Logging hook (defaults to stderr).
void setLogger(void (*fn)(const char* line));
void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// Load + initialize (TLS callbacks, DllMain). nullptr on failure, err filled.
Module* load(const char* path, std::string& err);
void* getExport(Module* m, const char* name);

// Must be called on any thread before it calls into the DLL.
void enterThread();

// "Exceptions": a C++ throw, abort or unimplemented import inside the DLL
// longjmps back to the innermost guard. After that the DLL is considered
// poisoned (its locks/state may be inconsistent).
struct Guard {
    jmp_buf jb;
    Guard* prev;
};
Guard*& currentGuard();
[[noreturn]] void escape(const char* why);
bool poisoned();

// Implemented in winapi.cpp / vkwrap.cpp
void* resolveImport(const char* dll, const char* name, bool& isData);
void* vkWrapperFor(const char* name);           // ms_abi wrapper or nullptr
void* vkGetDeviceProcAddrWrapper();              // ms_abi PFN_vkGetDeviceProcAddr
void* vkGetInstanceProcAddrWrapper();            // ms_abi PFN_vkGetInstanceProcAddr

// Module the loader created (for GetModuleHandle / GetProcAddress on "self")
Module* mainModule();
uintptr_t moduleBase(Module* m);

}  // namespace pe

// Run `body` with a guard; on escape run `onFail`.
#define PE_GUARDED(body, onFail)                         \
    do {                                                 \
        pe::Guard pe_g_;                                 \
        pe_g_.prev = pe::currentGuard();                 \
        pe::currentGuard() = &pe_g_;                     \
        if (setjmp(pe_g_.jb) == 0) {                     \
            pe::enterThread();                           \
            body;                                        \
            pe::currentGuard() = pe_g_.prev;             \
        } else {                                         \
            pe::currentGuard() = pe_g_.prev;             \
            onFail;                                      \
        }                                                \
    } while (0)
