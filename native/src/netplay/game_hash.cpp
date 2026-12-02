// See game_hash.h. Addresses from lib/marioparty5/config/GP5E01_00/symbols.txt (GP5E01).

#include "netplay/game_hash.h"

#include "guest_memory.h"

#define XXH_STATIC_LINKING_ONLY  // XXH3_state_t on the stack
#include <xxhash.h>

#include <array>

namespace netplay {
namespace {

constexpr uint32_t FIXED_DATA_START = 0x80000000u;
constexpr uint32_t FIXED_DATA_END = 0x8028BF00u;  // end of .sbss2 (the heap and stacks follow)

struct Range {
    uint32_t start;
    uint32_t size;
};

// Display-only data, in address order.
constexpr std::array<Range, 15> DISPLAY_ONLY{{
    {0x801C9D18u, 0x60},     // statusPosOn/Off(+Team): board HUD positions (16:9 moves them)
    {0x801EBD70u, 0x5C00},   // HuSprGrpData: sprite groups (positions on screen)
    {0x801F37B0u, 0x9000},   // DrawObjData: what was drawn this frame
    {0x801FC7B0u, 0x1220},   // BmpPtrBak + MTXBuf: draw texture cache and matrices
    {0x801FDE90u, 0x30},     // hiliteMtx: specular highlight matrix (follows the camera's view)
    {0x801FDEC0u, 0x400},    // DrawObjNum
    {0x801FE2F0u, 0x26800},  // Hu3DData: 3D models' display data (scale, cull flags)
    {0x802279D8u, 0x1400},   // Hu3DTexAnimData
    {0x802545F8u, 0x1200},   // masuLight: board spaces' lighting
    {0x80256F48u, 0xB0},     // statusWork + statusDispBackup: board HUD
    // RunQueue, IdleThread, DefaultThread, IdleContext: the registers saved where a thread was
    // last interrupted. A rollback's replay can land the interrupt a few instructions apart
    // (same game state, re-converges next frame), so it is not part of the game's state.
    {0x80259298u, 0x9F8},
    {0x80288700u, 0x94},     // PGFinishF .. MTXIdx: 3D draw state and polygon/texture counters
    {0x80288B68u, 0x4},      // masuLightNo: board spaces' light
    {0x80288BA0u, 0x4},      // masuDispCnt: board spaces drawn
    {0x8028BF00u, 0},        // (end marker)
}};

}  // namespace

uint64_t rules_hash() {
    const uint8_t* memory =
        guest_memory::host_pointer(guest_memory::CACHED_MAIN_MEMORY_BASE, guest_memory::MAIN_MEMORY_SIZE);
    XXH3_state_t state;
    XXH3_64bits_reset(&state);
    uint32_t at = FIXED_DATA_START;
    for (const Range& skip : DISPLAY_ONLY) {
        if (skip.start > at) XXH3_64bits_update(&state, memory + (at - FIXED_DATA_START), skip.start - at);
        at = skip.start + skip.size;
    }
    if (FIXED_DATA_END > at) XXH3_64bits_update(&state, memory + (at - FIXED_DATA_START), FIXED_DATA_END - at);
    return XXH3_64bits_digest(&state);
}

}  // namespace netplay
