// PE32+ mapping, relocation, import binding, fake TEB/TLS, init.
#include "pe.h"

#include <asm/prctl.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace pe {

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static void (*g_logger)(const char*) = nullptr;
void setLogger(void (*fn)(const char*)) { g_logger = fn; }
void logf(const char* fmt, ...) {
    char buf[2048];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    if (g_logger) g_logger(buf); else fprintf(stderr, "[pe] %s\n", buf);
}

// ---------------------------------------------------------------------------
// Escape mechanism
// ---------------------------------------------------------------------------
static thread_local Guard* t_guard = nullptr;
static std::atomic<bool> g_poisoned{false};
Guard*& currentGuard() { return t_guard; }
bool poisoned() { return g_poisoned.load(); }
[[noreturn]] void escape(const char* why) {
    logf("ESCAPE from DLL: %s", why);
    g_poisoned = true;
    if (t_guard) longjmp(t_guard->jb, 1);
    logf("no guard active -> abort");
    abort();
}

// ---------------------------------------------------------------------------
// PE structures
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct DosHeader { uint16_t e_magic; uint8_t pad[58]; int32_t e_lfanew; };
struct FileHeader {
    uint16_t Machine, NumberOfSections;
    uint32_t TimeDateStamp, PointerToSymbolTable, NumberOfSymbols;
    uint16_t SizeOfOptionalHeader, Characteristics;
};
struct DataDir { uint32_t VirtualAddress, Size; };
struct OptHeader64 {
    uint16_t Magic; uint8_t MajorLinker, MinorLinker;
    uint32_t SizeOfCode, SizeOfInitializedData, SizeOfUninitializedData, AddressOfEntryPoint, BaseOfCode;
    uint64_t ImageBase;
    uint32_t SectionAlignment, FileAlignment;
    uint16_t MajorOS, MinorOS, MajorImage, MinorImage, MajorSubsys, MinorSubsys;
    uint32_t Win32Version, SizeOfImage, SizeOfHeaders, CheckSum;
    uint16_t Subsystem, DllCharacteristics;
    uint64_t SizeOfStackReserve, SizeOfStackCommit, SizeOfHeapReserve, SizeOfHeapCommit;
    uint32_t LoaderFlags, NumberOfRvaAndSizes;
    DataDir dirs[16];
};
struct NtHeaders64 { uint32_t Signature; FileHeader fh; OptHeader64 oh; };
struct SectionHeader {
    char Name[8];
    uint32_t VirtualSize, VirtualAddress, SizeOfRawData, PointerToRawData, PointerToRelocations, PointerToLinenumbers;
    uint16_t NumberOfRelocations, NumberOfLinenumbers;
    uint32_t Characteristics;
};
struct ImportDesc { uint32_t OriginalFirstThunk, TimeDateStamp, ForwarderChain, Name, FirstThunk; };
struct ExportDir {
    uint32_t Characteristics, TimeDateStamp; uint16_t Major, Minor;
    uint32_t Name, Base, NumberOfFunctions, NumberOfNames, AddressOfFunctions, AddressOfNames, AddressOfNameOrdinals;
};
struct TlsDir64 {
    uint64_t StartAddressOfRawData, EndAddressOfRawData, AddressOfIndex, AddressOfCallBacks;
    uint32_t SizeOfZeroFill, Characteristics;
};
#pragma pack(pop)

enum { DIR_EXPORT = 0, DIR_IMPORT = 1, DIR_BASERELOC = 5, DIR_TLS = 9 };

struct Module {
    std::string path;
    uint8_t* base = nullptr;
    size_t size = 0;
    const NtHeaders64* nt = nullptr;
    // TLS template
    bool hasTls = false;
    uint64_t tlsStart = 0, tlsEnd = 0;
    uint32_t tlsZeroFill = 0;
    std::vector<uint64_t> tlsCallbacks;
    uint32_t entry = 0;
};

static Module* g_main = nullptr;
Module* mainModule() { return g_main; }
uintptr_t moduleBase(Module* m) { return m ? (uintptr_t)m->base : 0; }

typedef int (MSABI *PfnDllMain)(void* hinst, uint32_t reason, void* reserved);
typedef void (MSABI *PfnTlsCallback)(void* hinst, uint32_t reason, void* reserved);

// ---------------------------------------------------------------------------
// Fake TEB per thread
// ---------------------------------------------------------------------------
static thread_local uint8_t* t_teb = nullptr;
static uint8_t* g_peb = nullptr;
static std::mutex g_tebMtx;

static void runTlsCallbacks(Module* m, uint32_t reason) {
    for (uint64_t cb : m->tlsCallbacks)
        ((PfnTlsCallback)cb)(m->base, reason, nullptr);
}

void enterThread() {
    if (t_teb) return;
    std::lock_guard<std::mutex> lk(g_tebMtx);
    const size_t tebSize = 0x2000;
    uint8_t* teb = (uint8_t*)calloc(1, tebSize);
    if (!g_peb) g_peb = (uint8_t*)calloc(1, 0x1000);
    // TLS slot array (index 0 = our module's block)
    void** tlsArray = (void**)calloc(64, sizeof(void*));
    if (g_main && g_main->hasTls) {
        size_t raw = g_main->tlsEnd - g_main->tlsStart;
        size_t total = raw + g_main->tlsZeroFill;
        uint8_t* block = (uint8_t*)calloc(1, total + 16);
        memcpy(block, (void*)g_main->tlsStart, raw);
        tlsArray[0] = block;
    }
    *(uint64_t*)(teb + 0x08) = (uint64_t)(teb + tebSize);   // StackBase: unique per thread
    *(uint64_t*)(teb + 0x10) = 0;                            // StackLimit 0 -> __chkstk never probes
    *(uint64_t*)(teb + 0x30) = (uint64_t)teb;                // Self
    *(uint64_t*)(teb + 0x40) = (uint64_t)getpid();           // ClientId.UniqueProcess
    *(uint64_t*)(teb + 0x48) = (uint64_t)syscall(SYS_gettid);// ClientId.UniqueThread
    *(uint64_t*)(teb + 0x58) = (uint64_t)tlsArray;           // ThreadLocalStoragePointer
    *(uint64_t*)(teb + 0x60) = (uint64_t)g_peb;              // ProcessEnvironmentBlock
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, (unsigned long)teb) != 0) {
        logf("arch_prctl(ARCH_SET_GS) failed");
        abort();
    }
    t_teb = teb;
    // A thread that shows up after load gets its thread_local initializers run.
    if (g_main && g_main->hasTls && g_main->entry /* loaded */ && !g_main->tlsCallbacks.empty())
        runTlsCallbacks(g_main, 2 /* DLL_THREAD_ATTACH */);
}

// ---------------------------------------------------------------------------
// Stubs for imports we don't implement: log + escape when actually called
// ---------------------------------------------------------------------------
extern "C" void pe_unimpl_entry();
extern "C" [[noreturn]] void pe_unimpl_handler(const char* what) {
    char buf[256];
    snprintf(buf, sizeof buf, "unimplemented import called: %s", what);
    escape(buf);
}
asm(R"(
    .text
    .globl pe_unimpl_entry
    .type pe_unimpl_entry,@function
pe_unimpl_entry:
    mov %rax, %rdi
    and $-16, %rsp
    call pe_unimpl_handler
    ud2
)");

static uint8_t* g_stubPage = nullptr;
static size_t g_stubUsed = 0;
static const size_t kStubPage = 64 * 1024;

static void* makeStub(const char* dll, const char* name) {
    if (!g_stubPage) {
        g_stubPage = (uint8_t*)mmap(nullptr, kStubPage, PROT_READ | PROT_WRITE | PROT_EXEC,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (g_stubPage == MAP_FAILED) { g_stubPage = nullptr; return nullptr; }
    }
    if (g_stubUsed + 32 > kStubPage) return nullptr;
    std::string* what = new std::string(std::string(dll) + "!" + name);
    uint8_t* s = g_stubPage + g_stubUsed;
    g_stubUsed += 32;
    s[0] = 0x48; s[1] = 0xB8; uint64_t a = (uint64_t)what->c_str(); memcpy(s + 2, &a, 8);   // movabs rax, what
    s[10] = 0x49; s[11] = 0xBB; uint64_t e = (uint64_t)&pe_unimpl_entry; memcpy(s + 12, &e, 8); // movabs r11, entry
    s[20] = 0x41; s[21] = 0xFF; s[22] = 0xE3;                                               // jmp r11
    return s;
}

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------
static bool readFile(const char* path, std::vector<uint8_t>& out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return false; }
    out.resize((size_t)st.st_size);
    size_t got = 0;
    while (got < out.size()) {
        ssize_t n = read(fd, out.data() + got, out.size() - got);
        if (n <= 0) { close(fd); return false; }
        got += (size_t)n;
    }
    close(fd);
    return true;
}

Module* load(const char* path, std::string& err) {
    std::vector<uint8_t> file;
    if (!readFile(path, file)) { err = std::string("cannot read ") + path; return nullptr; }
    if (file.size() < sizeof(DosHeader)) { err = "file too small"; return nullptr; }
    const DosHeader* dos = (const DosHeader*)file.data();
    if (dos->e_magic != 0x5A4D) { err = "not an MZ file"; return nullptr; }
    const NtHeaders64* ntf = (const NtHeaders64*)(file.data() + dos->e_lfanew);
    if (ntf->Signature != 0x4550 || ntf->fh.Machine != 0x8664 || ntf->oh.Magic != 0x20B) {
        err = "not a PE32+ x86-64 image"; return nullptr;
    }
    const OptHeader64& oh = ntf->oh;

    // Map at the preferred base if possible, anywhere otherwise.
    void* want = (void*)oh.ImageBase;
    uint8_t* base = (uint8_t*)mmap(want, oh.SizeOfImage, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (base == MAP_FAILED || base != want) {
        if (base != MAP_FAILED) munmap(base, oh.SizeOfImage);
        base = (uint8_t*)mmap(nullptr, oh.SizeOfImage, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) { err = "mmap failed"; return nullptr; }
    }
    memcpy(base, file.data(), oh.SizeOfHeaders);
    const NtHeaders64* nt = (const NtHeaders64*)(base + dos->e_lfanew);
    const SectionHeader* sec = (const SectionHeader*)((const uint8_t*)&nt->oh + nt->fh.SizeOfOptionalHeader);
    for (int i = 0; i < nt->fh.NumberOfSections; ++i) {
        uint32_t n = sec[i].SizeOfRawData < sec[i].VirtualSize || !sec[i].VirtualSize ? sec[i].SizeOfRawData : sec[i].VirtualSize;
        if (n && sec[i].PointerToRawData + (size_t)n <= file.size())
            memcpy(base + sec[i].VirtualAddress, file.data() + sec[i].PointerToRawData, n);
    }

    Module* m = new Module;
    m->path = path;
    m->base = base;
    m->size = oh.SizeOfImage;
    m->nt = nt;

    // Relocations
    int64_t delta = (int64_t)((uint64_t)base - oh.ImageBase);
    const DataDir& rd = nt->oh.dirs[DIR_BASERELOC];
    if (delta && rd.Size) {
        uint8_t* p = base + rd.VirtualAddress;
        uint8_t* end = p + rd.Size;
        while (p < end) {
            uint32_t page = *(uint32_t*)p, blk = *(uint32_t*)(p + 4);
            if (blk < 8) break;
            uint16_t* e = (uint16_t*)(p + 8);
            for (uint32_t i = 0; i < (blk - 8) / 2; ++i) {
                uint16_t type = e[i] >> 12, off = e[i] & 0xfff;
                if (type == 10) *(uint64_t*)(base + page + off) += (uint64_t)delta;
                else if (type != 0) { err = "unsupported relocation type"; return nullptr; }
            }
            p += blk;
        }
    }
    logf("mapped %s at %p (%s base), size 0x%zx", path, (void*)base, delta ? "relocated" : "preferred", m->size);

    // Imports
    const DataDir& id = nt->oh.dirs[DIR_IMPORT];
    int nImports = 0, nStubs = 0;
    if (id.Size) {
        for (const ImportDesc* d = (const ImportDesc*)(base + id.VirtualAddress); d->Name; ++d) {
            const char* dll = (const char*)(base + d->Name);
            uint64_t* lookup = (uint64_t*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
            uint64_t* iat = (uint64_t*)(base + d->FirstThunk);
            for (size_t i = 0; lookup[i]; ++i) {
                char nameBuf[32];
                const char* name;
                if (lookup[i] & (1ull << 63)) { snprintf(nameBuf, sizeof nameBuf, "#%u", (unsigned)(lookup[i] & 0xffff)); name = nameBuf; }
                else name = (const char*)(base + (uint32_t)lookup[i] + 2);
                bool isData = false;
                void* fn = resolveImport(dll, name, isData);
                if (!fn) { fn = makeStub(dll, name); ++nStubs; }
                if (!fn) { err = std::string("cannot bind ") + dll + "!" + name; return nullptr; }
                iat[i] = (uint64_t)fn;
                ++nImports;
            }
        }
    }
    logf("bound %d imports (%d unimplemented -> stubs)", nImports, nStubs);

    // TLS
    const DataDir& td = nt->oh.dirs[DIR_TLS];
    if (td.Size) {
        const TlsDir64* t = (const TlsDir64*)(base + td.VirtualAddress);
        m->hasTls = true;
        m->tlsStart = t->StartAddressOfRawData;
        m->tlsEnd = t->EndAddressOfRawData;
        m->tlsZeroFill = t->SizeOfZeroFill;
        if (t->AddressOfIndex) *(uint32_t*)t->AddressOfIndex = 0;
        if (t->AddressOfCallBacks)
            for (uint64_t* cb = (uint64_t*)t->AddressOfCallBacks; *cb; ++cb) m->tlsCallbacks.push_back(*cb);
        logf("TLS: %zu bytes template, %zu callback(s)", (size_t)(m->tlsEnd - m->tlsStart), m->tlsCallbacks.size());
    }

    // Section protections
    mprotect(base, (oh.SizeOfHeaders + 0xfff) & ~0xfffull, PROT_READ);
    for (int i = 0; i < nt->fh.NumberOfSections; ++i) {
        uint32_t c = sec[i].Characteristics;
        int prot = 0;
        if (c & 0x40000000) prot |= PROT_READ;
        if (c & 0x80000000) prot |= PROT_WRITE;
        if (c & 0x20000000) prot |= PROT_EXEC;
        size_t vs = sec[i].VirtualSize ? sec[i].VirtualSize : sec[i].SizeOfRawData;
        size_t len = (vs + 0xfff) & ~0xfffull;
        if (len && mprotect(base + sec[i].VirtualAddress, len, prot) != 0)
            logf("mprotect failed for section %.8s", sec[i].Name);
    }

    // Initialize: this thread gets its TEB/TLS, then TLS callbacks + DllMain.
    g_main = m;
    enterThread();
    bool ok = true;
    PE_GUARDED({
        runTlsCallbacks(m, 1 /* DLL_PROCESS_ATTACH */);
        if (nt->oh.AddressOfEntryPoint) {
            PfnDllMain dllMain = (PfnDllMain)(base + nt->oh.AddressOfEntryPoint);
            int r = dllMain(base, 1, nullptr);
            if (!r) { logf("DllMain(PROCESS_ATTACH) returned FALSE"); ok = false; }
        }
    }, { ok = false; });
    if (!ok) { err = "DLL initialization failed"; g_main = nullptr; return nullptr; }
    m->entry = nt->oh.AddressOfEntryPoint ? nt->oh.AddressOfEntryPoint : 1;
    logf("DllMain OK");
    return m;
}

void* getExport(Module* m, const char* name) {
    const DataDir& ed = m->nt->oh.dirs[DIR_EXPORT];
    if (!ed.Size) return nullptr;
    const ExportDir* e = (const ExportDir*)(m->base + ed.VirtualAddress);
    const uint32_t* names = (const uint32_t*)(m->base + e->AddressOfNames);
    const uint16_t* ords = (const uint16_t*)(m->base + e->AddressOfNameOrdinals);
    const uint32_t* funcs = (const uint32_t*)(m->base + e->AddressOfFunctions);
    for (uint32_t i = 0; i < e->NumberOfNames; ++i)
        if (strcmp((const char*)(m->base + names[i]), name) == 0)
            return m->base + funcs[ords[i]];
    return nullptr;
}

}  // namespace pe
