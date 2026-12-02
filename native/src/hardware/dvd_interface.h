// The DVD interface (DI, 0xCC006000): the disc drive. A read command copies the bytes
// from the disc (game_disc.h) into memory at once, and interrupts a little later, as the
// drive does when done. Interrupting at once would run the game's callback inside the call
// that started the read, before the game has noted where the data goes: MP5 reads a file
// in 128 KiB pieces, each started from the callback of the one before, and with an
// instant answer the pieces after the first went to the wrong address.
//
// La interfaz de DVD (DI): la unidad de disco. Un comando de lectura copia los bytes del
// disco a la memoria de inmediato e interrumpe, como haría la unidad al terminar.
#pragma once

#include <cstdint>

class GameDisc;

namespace dvd_interface {

inline constexpr uint32_t BASE = 0xCC006000u;

// `disc` must outlive the runtime.
void initialize(const GameDisc& disc);

// Register accesses of 4 bytes at `address`.
void write(uint32_t address, uint32_t value);
void refresh(uint32_t address);

uint64_t commands_run();

// Finishes the running command once its time has come; and when that is (UINT64_MAX: none).
void advance();
uint64_t next_completion_time();

}  // namespace dvd_interface
