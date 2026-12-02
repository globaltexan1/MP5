// MP5 functions the game polls in empty loops, made native so that the wait can end.
//
// Funciones que el juego consulta en bucles vacíos, nativas para que la espera termine.
//
// On the console an interrupt can arrive in the middle of any loop. Here the game takes
// interrupts only where it lets them in (guest_os.h: OSEnableInterrupts, OSRestoreInterrupts,
// the idle loop), so a loop that only reads memory, like armem.c's
//     while (HuARDMACheck());
// never sees the ARAM transfer finish (its interrupt runs the callback that counts it down),
// and spins forever (Party mode's board load did). Each such function takes the pending
// interrupts before it answers.

#include "game_clock.h"
#include "guest_memory.h"
#include "native_functions.h"
#include "os/guest_os.h"

#include <thread>

namespace {

constexpr uint32_t ARQ_COUNT_ADDRESS = 0x80288984;  // armem.c's arqCnt

// s32 HuARDMACheck(void): how many ARAM transfers of HuAR's are still running.
void HuARDMACheckNative(CpuContext* cpu) {
    guest_os::take_pending_interrupts(cpu);
    const uint32_t running = guest_memory::read32(ARQ_COUNT_ADDRESS);
    if (running != 0) {
        // The transfer finishes on the game clock. With the virtual clock that time only moves
        // when the game waits, so wait for the next event; otherwise do not burn the core.
        if (game_clock::is_virtual()) {
            guest_os::wait_for_next_event();
        } else {
            std::this_thread::yield();
        }
    }
    cpu->gpr[3] = running;
}
PPC_NATIVE_OVERRIDE_VOID(8004F9F4, HuARDMACheckNative, (CpuContext * cpu), (cpu));

}  // namespace
