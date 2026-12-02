// The audio memory (ARAM): 16 MiB of memory attached to the DSP, where the game keeps the
// samples of its sounds and music. The CPU reaches it only through the DMA engine of the
// DSP interface (dsp_interface.h); the DSP reads samples from it through its accelerator
// (audio/ax_voice.h).
//
// La memoria de audio (ARAM): 16 MiB unidos al DSP, donde el juego guarda las muestras
// de sus sonidos y su música.
#pragma once

#include <cstdint>

namespace audio_memory {

inline constexpr uint32_t SIZE = 16u * 1024u * 1024u;

// The whole memory, SIZE bytes, in the console's byte order.
uint8_t* data();

// One byte; addresses wrap around the 16 MiB, as on a console without expansion memory.
inline uint8_t read8(uint32_t address) { return data()[address & (SIZE - 1)]; }

// Rollback: ARAM changes only through the DMA engine, which marks the pages it writes; the
// rollback ring takes them (and clears them) instead of scanning 16 MiB every frame.
inline constexpr uint32_t PAGE_SIZE = 4096;
void mark_written(uint32_t address, uint32_t length);
// Calls visit(page index) for each page written since the last call, and clears them.
void take_written(void (*visit)(uint32_t page, void* context), void* context);

}  // namespace audio_memory
