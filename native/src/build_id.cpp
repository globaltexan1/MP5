// See build_id.h.

#include "build_id.h"

#include "runtime_log.h"
#include "version.h"

#include <xxhash.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace build_id {
namespace {

// The sections every build of the same release shares byte for byte. Left out: .buildid (the
// debug directory and its time stamp), .rsrc, .reloc and the debug info (/4, /18, ...: only in
// builds that keep it).
bool counts(const char* name) {
    for (const char* wanted : {".text", ".rdata", ".data", ".pdata", ".tls"}) {
        if (std::strncmp(name, wanted, IMAGE_SIZEOF_SHORT_NAME) == 0) return true;
    }
    return false;
}

uint64_t compute() {
    const auto start = std::chrono::steady_clock::now();
    XXH3_state_t* state = XXH3_createState();
    XXH3_64bits_reset(state);
    XXH3_64bits_update(state, version::TEXT, std::strlen(version::TEXT));
#ifdef _WIN32
    // The headers from the loaded image (the same bytes as the file's); the sections from the
    // file, since running code changes .data in memory.
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    std::ifstream file(std::filesystem::path(path), std::ios::binary);
    std::vector<char> buffer(8 << 20);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        char name[IMAGE_SIZEOF_SHORT_NAME + 1]{};
        std::memcpy(name, section->Name, IMAGE_SIZEOF_SHORT_NAME);
        if (!counts(name)) continue;
        XXH3_64bits_update(state, name, sizeof(name));
        file.seekg(section->PointerToRawData);
        for (uint64_t left = section->SizeOfRawData; left > 0 && file;) {
            const auto n = static_cast<std::streamsize>(std::min<uint64_t>(left, buffer.size()));
            file.read(buffer.data(), n);
            XXH3_64bits_update(state, buffer.data(), static_cast<size_t>(file.gcount()));
            left -= static_cast<uint64_t>(n);
        }
    }
    if (!file) runtime_log::warning("netplay", "could not read the program file for its build id");
#endif
    const uint64_t id = XXH3_64bits_digest(state);
    XXH3_freeState(state);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    runtime_log::info("netplay", "build id %016llx (version %s, %lld ms)", static_cast<unsigned long long>(id),
                      version::TEXT, static_cast<long long>(ms));
    return id;
}

}  // namespace

uint64_t get() {
    static std::once_flag once;
    static uint64_t id = 0;
    std::call_once(once, [] { id = compute(); });
    return id;
}

}  // namespace build_id
