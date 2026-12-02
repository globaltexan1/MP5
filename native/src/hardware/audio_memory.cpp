// See audio_memory.h.

#include "hardware/audio_memory.h"

#include <vector>

namespace audio_memory {

uint8_t* data() {
    static std::vector<uint8_t> memory(SIZE);
    return memory.data();
}

namespace {
std::vector<uint64_t>& written() {
    static std::vector<uint64_t> bits(SIZE / PAGE_SIZE / 64);
    return bits;
}
}  // namespace

void mark_written(uint32_t address, uint32_t length) {
    if (length == 0) return;
    const uint32_t first = (address & (SIZE - 1)) / PAGE_SIZE;
    const uint32_t last = ((address & (SIZE - 1)) + length - 1) / PAGE_SIZE;
    for (uint32_t page = first; page <= last && page < SIZE / PAGE_SIZE; ++page) {
        written()[page / 64] |= 1ull << (page % 64);
    }
}

void take_written(void (*visit)(uint32_t page, void* context), void* context) {
    auto& bits = written();
    for (size_t word = 0; word < bits.size(); ++word) {
        for (uint64_t w = bits[word]; w != 0; w &= w - 1) {
            visit(static_cast<uint32_t>(word * 64 + __builtin_ctzll(w)), context);
        }
        bits[word] = 0;
    }
}

}  // namespace audio_memory
