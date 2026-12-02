// OSLink and OSUnlink for Mario Party 5's RELs, native (see rel_link.h).
//
// MP5 reads a REL from the disc into its heap (objdll.c, omDLLLink), allocates its BSS, calls
// OSLink(&module->info, bss) and then calls module->prolog. Every REL was translated ahead of time
// at a fixed home (tools/mp5_rel_pack.py), with its relocations already applied there, so linking
// here means: recognise the REL by its header, put its pristine image back at its home (fresh data
// and zeroed BSS, as a new load gives), and rewrite the module header the way the SDK's Link()
// does, with home addresses in place of heap ones, so the game's own code (prolog, epilog, its
// module list) finds everything where the translated code expects it.
//
// Parts of this file follow the SDK's OSLink.c as decompiled in lib/marioparty5 (CC0).

#include "os/rel_link.h"
#include "os/rel_homes.h"

#include "guest_memory.h"
#include "native_functions.h"
#include "runtime_log.h"

#include <cstring>
#include <stdexcept>
#include <vector>

namespace {

using rel_homes::RelHome;
// The table comes from the game side of the build (os/rel_homes.h).
struct Homes {
    const RelHome* begin() const { return rel_homes::TABLE; }
    const RelHome* end() const { return rel_homes::TABLE + rel_homes::COUNT; }
};
constexpr Homes REL_HOMES{};

// OSModuleHeader fields.
constexpr uint32_t LINK_NEXT = 0x04, LINK_PREVIOUS = 0x08, SECTION_COUNT = 0x0C, SECTION_INFO = 0x10,
                   NAME_OFFSET = 0x14, VERSION = 0x1C, REL_OFFSET = 0x24, IMP_OFFSET = 0x28, IMP_SIZE = 0x2C,
                   PROLOG_SECTION = 0x30, EPILOG_SECTION = 0x31, UNRESOLVED_SECTION = 0x32, BSS_SECTION = 0x33,
                   PROLOG = 0x34, EPILOG = 0x38, UNRESOLVED = 0x3C;
constexpr uint32_t FINGERPRINT_START = 0x0C, FINGERPRINT_END = 0x4C;
// The OS's list of linked modules, in low memory (__OSModuleInfoList).
constexpr uint32_t MODULE_LIST_HEAD = 0x800030C8u, MODULE_LIST_TAIL = 0x800030CCu;

using guest_memory::read32;
using guest_memory::read8;
using guest_memory::write32;
using guest_memory::write8;

std::vector<uint8_t> g_pristine;  // REL_HOMES_BASE .. rel_homes::END after the data initializer

uint64_t fnv1a(uint64_t hash, uint32_t address, uint32_t length) {
    for (uint32_t i = 0; i < length; ++i) {
        hash = (hash ^ read8(address + i)) * 0x100000001B3ull;
    }
    return hash;
}

const RelHome* find_home(uint32_t module) {
    const uint32_t sections = read32(module + SECTION_INFO);  // still a file offset: not linked yet
    uint64_t hash = fnv1a(0xCBF29CE484222325ull, module + FINGERPRINT_START, FINGERPRINT_END - FINGERPRINT_START);
    hash = fnv1a(hash, module + sections, 8 * read32(module + SECTION_COUNT));
    for (const RelHome& rel : REL_HOMES) {
        if (rel.fingerprint == hash) {
            return &rel;
        }
    }
    return nullptr;
}

void restore_image(const RelHome& rel) {
    uint8_t* home = guest_memory::host_pointer(rel.home, rel.span);
    const size_t offset = rel.home - guest_memory::REL_HOMES_BASE;
    if (home == nullptr || offset + rel.span > g_pristine.size()) {
        throw std::runtime_error("a REL home lies outside the runtime's memory");
    }
    std::memcpy(home, g_pristine.data() + offset, rel.span);
}

// BOOL OSLink(OSModuleInfo* module, void* bss)
uint32_t OSLinkNative(uint32_t module, uint32_t bss) {
    const RelHome* rel = find_home(module);
    if (rel == nullptr) {
        runtime_log::error("rel", "OSLink of an unknown module at 0x%08X (not on the disc the game was built from?)",
                           module);
        return 0;
    }
    restore_image(*rel);

    // As Link(): into the OS's module list, at its end.
    const uint32_t tail = read32(MODULE_LIST_TAIL);
    if (tail == 0) {
        write32(MODULE_LIST_HEAD, module);
    } else {
        write32(tail + LINK_NEXT, module);
    }
    write32(module + LINK_NEXT, 0);
    write32(module + LINK_PREVIOUS, tail);
    write32(MODULE_LIST_TAIL, module);

    // The header's offsets become addresses: its own tables stay in the heap buffer, the sections
    // point at the home.
    const uint32_t section_info = read32(module + SECTION_INFO) + module;
    write32(module + SECTION_INFO, section_info);
    if (const uint32_t name = read32(module + NAME_OFFSET); name != 0) {
        write32(module + NAME_OFFSET, name + module);
    }
    if (read32(module + VERSION) >= 2) {
        const uint32_t imports = read32(module + IMP_OFFSET) + module;
        write32(module + IMP_OFFSET, imports);
        write32(module + REL_OFFSET, read32(module + REL_OFFSET) + module);
        for (uint32_t entry = imports; entry < imports + read32(module + IMP_SIZE); entry += 8) {
            write32(entry + 4, read32(entry + 4) + module);
        }
    }
    const uint32_t count = read32(module + SECTION_COUNT);
    for (uint32_t i = 1; i < count && i < rel->section_count; ++i) {
        const uint32_t entry = section_info + 8 * i;
        const uint32_t offset = read32(entry);
        if (offset != 0) {
            write32(entry, rel->section_address[i] | (offset & 1u));
        } else if (read32(entry + 4) != 0) {
            write32(entry, rel->section_address[i]);  // BSS, at the home instead of `bss`
            write8(module + BSS_SECTION, static_cast<uint8_t>(i));
        }
    }
    const auto entry_point = [&](uint32_t section_field, uint32_t field) {
        const uint8_t section = read8(module + section_field);
        if (section != 0) {
            write32(module + field, read32(module + field) + rel->section_address[section]);
        }
    };
    entry_point(PROLOG_SECTION, PROLOG);
    entry_point(EPILOG_SECTION, EPILOG);
    entry_point(UNRESOLVED_SECTION, UNRESOLVED);
    runtime_log::info("rel", "linked %s at 0x%08X (heap copy 0x%08X, BSS 0x%08X unused)", rel->name, rel->home, module,
                      bss);
    return 1;
}
PPC_NATIVE_OVERRIDE(8013E400, OSLinkNative, uint32_t, (uint32_t module, uint32_t bss), (module, bss));

// BOOL OSUnlink(OSModuleInfo* module): out of the module list. The home keeps its contents until
// the next link of that REL restores them.
uint32_t OSUnlinkNative(uint32_t module) {
    const uint32_t next = read32(module + LINK_NEXT);
    const uint32_t previous = read32(module + LINK_PREVIOUS);
    write32(next == 0 ? MODULE_LIST_TAIL : next + LINK_PREVIOUS, previous);
    write32(previous == 0 ? MODULE_LIST_HEAD : previous + LINK_NEXT, next);
    write32(module + LINK_NEXT, 0);
    write32(module + LINK_PREVIOUS, 0);
    runtime_log::info("rel", "unlinked the module at 0x%08X", module);
    return 1;
}
PPC_NATIVE_OVERRIDE(8013E65C, OSUnlinkNative, uint32_t, (uint32_t module), (module));

}  // namespace

namespace rel_link {

void keep_pristine_images() {
    const uint32_t size = rel_homes::END - guest_memory::REL_HOMES_BASE;
    const uint8_t* homes = guest_memory::host_pointer(guest_memory::REL_HOMES_BASE, size);
    if (homes == nullptr) {
        throw std::runtime_error("the REL homes are not mapped");
    }
    g_pristine.assign(homes, homes + size);
    runtime_log::info("rel", "%zu RELs at their homes, 0x%08X-0x%08X", rel_homes::COUNT,
                      guest_memory::REL_HOMES_BASE, rel_homes::END);
}

void for_each_changeable_range(void (*visit)(uint32_t start, uint32_t bytes, void* context), void* context) {
    visit(guest_memory::RUNTIME_MEMORY_BASE, guest_memory::REL_HOMES_BASE - guest_memory::RUNTIME_MEMORY_BASE, context);
    for (const RelHome& rel : REL_HOMES) {
        const uint32_t text = rel.section_address[1];
        uint32_t text_end = 0;
        for (uint32_t i = 2; i < rel.section_count && i < 24; ++i) {
            if (rel.section_address[i] > text) {
                text_end = rel.section_address[i];
                break;
            }
        }
        if (text == 0 || text_end == 0) {  // unusual layout: keep all of it
            visit(rel.home, rel.span, context);
            continue;
        }
        visit(rel.home, text - rel.home, context);
        visit(text_end, rel.home + rel.span - text_end, context);
    }
}

}  // namespace rel_link
