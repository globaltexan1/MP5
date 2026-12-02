// "Fast board movement" (Game Options): the characters walk from space to space on the board 3x
// faster, the rest of the game at its own speed.
//
// Movimiento rápido en el tablero: los personajes caminan entre casillas 3 veces más rápido.
//
// board/player.c walks every step through MBPlayerMasuWalk / MBPlayerMasuWalkPos, which take the
// time of one step (in frames) from MBPlayerWalkSpeedGet (25). Natively that returns 25 / 3, so a
// step takes 8 frames. The running animation is sped up to match: MBPlayerWalkMain sets the
// player's motion speed through MBPlayerMotionSpeedSet, and when that call comes from
// MBPlayerWalkMain (its return address) the speed is tripled. Jumps between spaces use the same
// step time. Ladder climbs work out their own time from the distance: the climb's animation speed
// (+-2, only climbs use it) marks the walk, and at the end of that frame (update()) the walk
// object's stored duration is cut to a third.

#include "native_functions.h"
#include "runtime_log.h"
#include "settings.h"

#include <chrono>
#include <cstdlib>

#include "guest_abi/guest_abi.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "guest_memory.h"

namespace {

constexpr float NORMAL_STEP_FRAMES = 25.0f;
constexpr float FAST_FACTOR = 3.0f;
constexpr uint32_t MB_PLAYER_WALK_MAIN = 0x80096930u;  // MBPlayerWalkMain, 0x460 bytes
constexpr uint32_t MB_PLAYER_WALK_MAIN_END = MB_PLAYER_WALK_MAIN + 0x460u;
constexpr uint32_t MB_PLAYER_MODEL_GET = 0x80098EACu;  // MBPlayerModelGet(int playerNo)
constexpr uint32_t MB_MOTION_SPEED_SET = 0x8009EC14u;  // MBMotionSpeedSet(MBMODELID, float)

bool fast() { return settings::current().fast_board_movement; }

constexpr uint32_t PLAYER_WORK = 0x8024C2E0u;       // MBPLAYERWORK playerWork[4], 0x2C each
constexpr uint32_t PLAYER_WORK_SIZE = 0x2Cu;
constexpr uint32_t PLAYER_WORK_WALK_OBJ = 0x10u;    // OMOBJ* walkObj
constexpr uint32_t OBJ_FUNC = 0x14u;                // OMOBJ.objFunc
constexpr uint32_t OBJ_WORK = 0x4Cu;                // OMOBJ.work: PLAYERWALKWORK
constexpr uint32_t UPDATE_PLAYER_WALK = 0x80096D90u;
constexpr uint32_t WALK_MODE_CLIMB = 2;  // PLAYERWALKWORK: a byte of bits (killF 7, mode 6-5), s16 time +2, s16 maxTime +4
std::array<bool, 4> g_climb_started{};

// float MBPlayerWalkSpeedGet(void): frames per step.
float MBPlayerWalkSpeedGetNative() {
    // MP5_BOARD_WALK_LOG=1: logs when each step starts (testing the walking speed).
    static const bool log = std::getenv("MP5_BOARD_WALK_LOG") != nullptr;
    if (log) {
        static const auto start = std::chrono::steady_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
        runtime_log::info("walk", "step at %lld ms (fast %d)", static_cast<long long>(ms.count()), fast() ? 1 : 0);
    }
    return fast() ? NORMAL_STEP_FRAMES / FAST_FACTOR : NORMAL_STEP_FRAMES;
}
PPC_NATIVE_OVERRIDE(80099088, MBPlayerWalkSpeedGetNative, float, (), ());

// void MBPlayerMotionSpeedSet(int playerNo, float speed):
// MBMotionSpeedSet(MBPlayerModelGet(playerNo), speed), faster for a walk when fast.
void MBPlayerMotionSpeedSetNative(CpuContext* cpu) {
    double speed = cpu->fpr[1].d;
    const uint32_t from = cpu->lr;
    if (fast() && from >= MB_PLAYER_WALK_MAIN && from < MB_PLAYER_WALK_MAIN_END) {
        if (std::abs(speed) == 2.0 && cpu->gpr[3] < 4) g_climb_started[cpu->gpr[3]] = true;  // a ladder climb
        speed *= FAST_FACTOR;
    }
    const uint32_t return_to = cpu->lr;
    cpu->gpr[3] = cpu->gpr[3];  // playerNo
    InvokeIndirectCpu(MB_PLAYER_MODEL_GET, cpu);
    // r3 now holds the model ID.
    cpu->fpr[1].d = speed;
    InvokeIndirectCpu(MB_MOTION_SPEED_SET, cpu);
    cpu->lr = return_to;
}
PPC_NATIVE_OVERRIDE_VOID(80099AA4, MBPlayerMotionSpeedSetNative, (CpuContext * cpu), (cpu));

}  // namespace

namespace fast_board {
// Once a frame (aurora_host::present_frame): a climb that began this frame gets a third of its time.
void update() {
    for (uint32_t player = 0; player < 4; ++player) {
        if (!g_climb_started[player]) continue;
        g_climb_started[player] = false;
        const uint32_t obj = guest_memory::read32(PLAYER_WORK + player * PLAYER_WORK_SIZE + PLAYER_WORK_WALK_OBJ);
        if (!guest_memory::is_cached_main_memory(obj) || guest_memory::read32(obj + OBJ_FUNC) != UPDATE_PLAYER_WALK) continue;
        const uint32_t flags = guest_memory::read32(obj + OBJ_WORK);
        if (((flags >> 29) & 3u) != WALK_MODE_CLIMB) continue;  // bits 6-5 of the first byte
        const int16_t time = static_cast<int16_t>(guest_memory::read16(obj + OBJ_WORK + 2));
        const int16_t max_time = static_cast<int16_t>(guest_memory::read16(obj + OBJ_WORK + 4));
        const int16_t new_max = static_cast<int16_t>(std::max(1, max_time / 3));
        guest_memory::write16(obj + OBJ_WORK + 2, static_cast<uint16_t>(time / 3));
        guest_memory::write16(obj + OBJ_WORK + 4, static_cast<uint16_t>(new_max));
        runtime_log::info("walk", "climb of player %u: %d frames -> %d", player + 1, max_time, new_max);
    }
}
}  // namespace fast_board
