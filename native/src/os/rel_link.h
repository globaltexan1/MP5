// Mario Party 5's RELs at fixed homes: native OSLink and OSUnlink (rel_link.cpp).
//
// Each of the game's 127 RELs is translated ahead of time at its own home from 0x81810000
// (tools/mp5_rel_pack.py writes the pack and rel_homes.inc). The translated code never runs from
// the heap copy the game reads from the disc; OSLink puts the REL's pristine image back at its
// home and points the module header there.
#pragma once

#include <cstdint>

namespace rel_link {

// Copies every REL's image as the data initializer left it (relocated at its home), so each link
// can start from it again. Call once, right after InitializeDataSections().
void keep_pristine_images();

// Rollback: the parts of the REL homes that can change while the game runs - each module header
// and everything after its code (data, BSS). The code itself is always the pristine image (every
// link copies it back), so it never needs saving. Plus the runtime tables before the homes.
void for_each_changeable_range(void (*visit)(uint32_t start, uint32_t bytes, void* context), void* context);

}  // namespace rel_link
