#include "loader.h"

#include <fcntl.h>
#include <gelf.h>
#include <mcpelauncher/linker.h>

#include <bit>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>

namespace {
// The Android linker runs guest code directly, so match the compiler target.
static_assert(sizeof(void*) == 8 && std::endian::native == std::endian::little);
#if defined(__aarch64__)
constexpr auto guest_machine = EM_AARCH64;
constexpr auto expected_object = "expected an AArch64 ELF shared object";
#elif defined(__x86_64__)
constexpr auto guest_machine = EM_X86_64;
constexpr auto expected_object = "expected an x86-64 ELF shared object";
#else
#error "Stain requires an AArch64 or x86-64 target"
#endif

using Symbols = std::unordered_map<std::string, void*>;
using Libraries = std::unordered_map<std::string, Symbols>;
using Resolver = void* (*)(const char*, const char*);

struct Registry {
    // The linker retains SONAME pointers for the lifetime of the process.
    Libraries libraries;
    bool initialized = false;
};

Registry& registry() {
    static Registry instance;
    return instance;
}

// The NDK versions libc, libm and libdl. Other imports lack a version
// requirement, so route those by the API's public prefix.
const char* ndk_library(std::string_view name) {
    if (name.starts_with("__android_log_")) return "liblog.so";
    if (name.starts_with("AMedia") || name.starts_with("AMEDIA") ||
        name.starts_with("AImage")) return "libmediandk.so";
    if (name.starts_with("AAudio")) return "libaaudio.so";
    if (name.starts_with("A")) return "libandroid.so";
    if (name.starts_with("egl")) return "libEGL.so";
    if (name.starts_with("gl") && name.size() > 2 && name[2] >= 'A' && name[2] <= 'Z')
        return "libGLESv2.so";
    if (name.starts_with("vk")) return "libvulkan.so";
    if (name.starts_with("SL_") || name.starts_with("slCreate")) return "libOpenSLES.so";
    if (name.starts_with("XA_") || name.starts_with("xaCreate")) return "libOpenMAXAL.so";
    if (name.starts_with("dl") || name == "android_dlopen_ext" ||
        name == "android_get_application_target_sdk_version") return "libdl.so";
    return "libc.so";
}

const char* str(Elf* elf, size_t section, size_t offset) {
    const char* s = elf_strptr(elf, section, offset);
    if (!s) throw std::runtime_error("bad ELF string offset");
    return s;
}

Libraries imports(Elf* elf, Resolver resolve, Libraries libraries) {
    GElf_Ehdr header{};
    if (!elf || !gelf_getehdr(elf, &header) || header.e_type != ET_DYN ||
        header.e_machine != guest_machine || header.e_ident[EI_CLASS] != ELFCLASS64 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB)
        throw std::runtime_error(expected_object);

    std::unordered_map<unsigned, const char*> providers;
    Elf_Data *symbols = nullptr, *versions = nullptr;
    size_t strings = 0;
    for (Elf_Scn* scn = nullptr; (scn = elf_nextscn(elf, scn));) {
        GElf_Shdr sh{};
        if (!gelf_getshdr(scn, &sh)) throw std::runtime_error("bad ELF section header");
        switch (sh.sh_type) {
        case SHT_DYNAMIC: {
            Elf_Data* data = elf_getdata(scn, nullptr);
            GElf_Dyn d{};
            if (!data) throw std::runtime_error("missing ELF dynamic data");
            for (size_t i = 0; i < data->d_size / sizeof d; ++i) {
                if (!gelf_getdyn(data, i, &d)) throw std::runtime_error("bad ELF dynamic entry");
                if (d.d_tag == DT_NULL) break;
                if (d.d_tag == DT_NEEDED)
                    libraries.try_emplace(str(elf, sh.sh_link, d.d_un.d_val));
            }
            break;
        }
        case SHT_GNU_verneed: {
            Elf_Data* data = elf_getdata(scn, nullptr);
            GElf_Verneed need{};
            for (size_t off = 0; data && off < data->d_size; off += need.vn_next) {
                if (!gelf_getverneed(data, off, &need)) throw std::runtime_error("bad ELF verneed");
                const char* lib = str(elf, sh.sh_link, need.vn_file);
                size_t aux = off + need.vn_aux;
                for (unsigned j = 0; j < need.vn_cnt; ++j) {
                    GElf_Vernaux req{};
                    if (!gelf_getvernaux(data, aux, &req)) throw std::runtime_error("bad ELF vernaux");
                    providers[req.vna_other & 0x7fff] = lib;
                    aux += req.vna_next;
                }
                if (!need.vn_next) break;
            }
            break;
        }
        case SHT_GNU_versym:
            versions = elf_getdata(scn, nullptr);
            break;
        case SHT_DYNSYM:
            symbols = elf_getdata(scn, nullptr);
            strings = sh.sh_link;
            break;
        }
    }
    if (!symbols) throw std::runtime_error("missing dynamic symbol table");

    GElf_Sym sym{};
    bool missing = false;
    for (size_t i = 1; i < symbols->d_size / sizeof sym; ++i) {
        if (!gelf_getsym(symbols, i, &sym)) throw std::runtime_error("bad ELF dynamic symbol");
        if (sym.st_shndx != SHN_UNDEF || !sym.st_name) continue;
        const char* name = str(elf, strings, sym.st_name);
        GElf_Versym version = 0;
        if (versions && !gelf_getversym(versions, i, &version))
            throw std::runtime_error("bad ELF symbol version");
        auto provider = providers.find(version & 0x7fff);
        const char* lib = provider == providers.end() ? ndk_library(name) : provider->second;
        // The Android linker supplies its own libdl and keeps guest handles
        // separate from the host's glibc handles.
        if (std::string_view(lib) == "libdl.so") continue;
        auto& exports = libraries[lib];
        auto [entry, inserted] = exports.try_emplace(name, nullptr);
        if (!inserted) continue;
        void* addr = resolve ? resolve(lib, name) : nullptr;
        if (!addr) addr = ::dlsym(RTLD_DEFAULT, name);
        if (addr) {
            entry->second = addr;
            continue;
        }
        // An unresolved weak symbol must not mask a required import later.
        exports.erase(entry);
        if (GELF_ST_BIND(sym.st_info) != STB_WEAK) {
            std::fprintf(stderr, "stain: unresolved import %s (%s)\n", name, lib);
            missing = true;
        }
    }
    if (missing) throw std::runtime_error("missing required Android imports");
    return libraries;
}
} // namespace

void stain_provide(const char* lib, const char* name, void* addr) {
    auto& state = registry();
    if (!state.initialized && lib && *lib && name && *name && addr)
        state.libraries[lib].insert_or_assign(name, addr);
}

void* stain_load(const char* absolute_so, Resolver resolve) {
    auto& state = registry();
    try {
        if (!absolute_so || *absolute_so != '/') throw std::runtime_error("expected absolute .so path");
        if (state.initialized) throw std::runtime_error("Android loader already initialized");
        if (elf_version(EV_CURRENT) == EV_NONE) throw std::runtime_error("libelf initialization failed");
        std::unique_ptr<FILE, decltype(&fclose)> file(std::fopen(absolute_so, "rb"), fclose);
        if (!file) {
            std::perror(absolute_so);
            return nullptr;
        }
        // The import scan only needs a few ELF sections. Read those directly
        // so a cold mmap fault doesn't pull in megabytes of unrelated code.
        // This hint only affects the parser's descriptor, closed before dlopen.
        int fd = fileno(file.get());
        (void)posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
        std::unique_ptr<Elf, decltype(&elf_end)> elf(
            elf_begin(fd, ELF_C_READ, nullptr), elf_end);
        state.libraries = imports(elf.get(), resolve, state.libraries);
        // All names are owned now. Drop the parser view before dlopen maps the client.
        elf.reset();
        file.reset();
        state.initialized = true;
        linker::init();
        for (auto& [lib, symbols] : state.libraries) {
            if (lib != "libdl.so") linker::load_library(lib.c_str(), symbols);
            // The linker copies each symbol but retains the SONAME pointer.
            symbols = Symbols{};
        }
        void* handle = linker::dlopen(absolute_so, RTLD_NOW | RTLD_LOCAL);
        if (!handle) std::fprintf(stderr, "stain: %s\n", linker::dlerror());
        return handle;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "stain: loader: %s\n", error.what());
        return nullptr;
    }
}

void* stain_symbol(void* handle, const char* name) {
    return handle && name ? linker::dlsym(handle, name) : nullptr;
}
