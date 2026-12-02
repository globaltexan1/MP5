// Fibers of the runtime's own, in a memory arena at a fixed address.
//
// Fibras propias del runtime, en una zona de memoria de dirección fija.
//
// The game's threads (guest_os.cpp) and the engine's processes (hu_process.cpp) each run on a
// fiber: translated code keeps the game's call chain on the host stack, so that stack *is* where
// the game is. Windows fibers keep their state in system structures nobody can copy; these keep
// everything (each fiber's saved registers, on its own stack, and its record) inside one arena
// reserved at the same address in every run. A save state (save_state.h) copies the arena's used
// parts and puts them back, and the game goes on from where it was.
//
// The thread that starts the runtime keeps its own stack as the service fiber: it runs the game's
// boot fiber and does what must not happen on a game stack (saving and loading states).
#pragma once

#include <cstddef>
#include <cstdint>

namespace host_fiber {

struct Fiber;
using Entry = void (*)(void* parameter);

// Makes the calling thread's own stack the service fiber; once, before anything else here.
void initialize();

// A new fiber that will run entry(parameter) on a stack of `stack_bytes` (at most 16 MiB) the
// first time it is switched to. entry must never return.
Fiber* create(size_t stack_bytes, Entry entry, void* parameter);
// Frees a fiber that is not running (its stack is decommitted, its slot reused).
void destroy(Fiber* fiber);

void switch_to(Fiber* fiber);
Fiber* current();
Fiber* service();

// Objects that suspended game code points at (the fiber records of guest_os and hu_process, with
// their CpuContexts) live in the arena too, so that they are where a save state expects them.
// A simple pool: blocks of a fixed size class are reused after release.
void* allocate(size_t bytes);
void release(void* block, size_t bytes);
// A module's state kept in the arena (and so in every save state): the block for `index` (0-15),
// zeroed and allocated the first time, the same block afterwards and after loading a state.
void* root(unsigned index, size_t bytes);

// For save_state: the arena's object area as used so far, and each live fiber's used stack.
struct Region {
    void* start;
    size_t bytes;
};
// Calls `visit` for each used part of the object area: the header (fiber records), the root
// blocks in use, and the pooled objects.
void for_each_region(void (*visit)(const Region& region, void* context), void* context);
bool in_object_area(const void* start, size_t bytes);
// Calls `visit` for every live fiber except the service one: its record and its used stack.
void for_each_stack(void (*visit)(const Region& stack, void* context), void* context);
// After the object area (fiber records) was put back: commits each live fiber's stack again so
// its saved bytes can be copied in.
void recommit_live_stacks();
// Rollback: commits each live fiber's stack (no decommit of the others; much cheaper).
void commit_live_stacks();
// Before an object-area section of a state is copied back: commits its pages.
void prepare_object_area(const void* start, size_t bytes);

}  // namespace host_fiber
