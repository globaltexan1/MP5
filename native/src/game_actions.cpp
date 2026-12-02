// See game_actions.h.

#include "game_actions.h"

#include "netplay/session.h"

#include "guest_memory.h"
#include "runtime_log.h"

#include "guest_abi/guest_abi.h"

#include <cstdlib>

namespace game_actions {
namespace {

constexpr uint32_t GW_SAVE_COMPLETE_SET = 0x80038764;  // GWSaveCompleteSet (gamework.c)
constexpr uint32_t OM_CUR_OVL = 0x80288860;            // omcurovl
constexpr int OVL_MDSEL = 97;                          // ovl_table.h: DLL(mdseldll), the mode menu
// Room left on the game's stack above the call: what the frames below the current one may use.
constexpr uint32_t STACK_HEADROOM = 0x1000;

bool g_unlock_requested = false;
bool g_unlock_done = false;

// Calls a guest function with no arguments on a copy of the game's registers, its stack below
// the one in use (GXCopyDisp's caller, mid-frame).
bool call_game_function(uint32_t function) {
    CpuContext* current = g_currentCpuContext;
    if (current == nullptr) return false;
    CpuContext cpu = *current;
    cpu.gpr[1] = (current->gpr[1] - STACK_HEADROOM) & ~0xFu;
    guest_memory::write32(cpu.gpr[1], current->gpr[1]);  // back chain
    cpu.lr = 0;
    CpuContextScope scope(&cpu);
    InvokeIndirectCpu(function, &cpu);
    return true;
}

}  // namespace

void request_unlock_everything() {
    if (netplay::session::active()) return;  // would change one PC's game only
    g_unlock_requested = true;
}

bool unlock_done() { return g_unlock_done; }

void run_pending() {
    static const bool auto_unlock = std::getenv("MP5_UNLOCK_ALL") != nullptr;
    if (auto_unlock && !g_unlock_done &&
        static_cast<int32_t>(guest_memory::read32(OM_CUR_OVL)) == OVL_MDSEL) {
        g_unlock_requested = true;
    }
    if (!g_unlock_requested) return;
    g_unlock_requested = false;
    if (call_game_function(GW_SAVE_COMPLETE_SET)) {
        g_unlock_done = true;
        runtime_log::info("game", "everything unlocked (GWSaveCompleteSet)");
    }
}

}  // namespace game_actions
