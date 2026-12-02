// Two helpers the translated code calls out of line that WiiCompiled defines in its own runtime
// (runtime/src/ppc_helpers.cpp, GPL-3.0), here on this runtime's guest memory.

#include "guest_memory.h"

#include "guest_abi/guest_abi.h"
#include "isa/ppc_isa_float.h"

#include <cstring>

// dcbz: zeroes a 32-byte block (the translator aligns the address first).
extern "C" int32_t memset_zero_32(int32_t address) {
    const auto guest_address = static_cast<uint32_t>(address);
    if (uint8_t* host = guest_memory::host_pointer(guest_address, 32); host != nullptr) {
        std::memset(host, 0, 32);
    } else {
        for (uint32_t i = 0; i < 32; i += 4) {
            guest_memory::write32(guest_address + i, 0);
        }
    }
    return 0;
}

// ps_sel: Dolphin's "control >= -0.0 ? lhs : rhs" per lane; NaN controls take rhs.
extern "C" double PPC_PsSel(double lhs, double control, double rhs) { return PPC_PsSelInline(lhs, control, rhs); }
