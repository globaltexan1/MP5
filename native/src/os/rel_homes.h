#pragma once
// The game's RELs at their fixed homes (tools/mp5_rel_pack.py, from the player's disc). The table
// belongs to the game side of the build (native/game/rel_homes.cpp, compiled with the translated
// code), never to the runtime: the runtime ships without anything from the disc.

#include <cstddef>
#include <cstdint>

namespace rel_homes {

struct RelHome {
    const char* name;
    uint64_t fingerprint;  // FNV-1a of the unlinked header (0x0C-0x4C) and section table
    uint32_t home;
    uint32_t span;         // image plus BSS
    uint32_t bss;
    uint32_t section_count;
    uint32_t section_address[24];  // where each section lives at the home (0: none)
};

extern const RelHome* const TABLE;
extern const size_t COUNT;
extern const uint32_t END;  // end of the last home (REL_HOMES_BASE when there is no game)

}  // namespace rel_homes
