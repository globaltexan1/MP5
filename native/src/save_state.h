// Save states: the whole game at one moment, saved to a file and put back later.
//
// Estados guardados: el juego entero en un momento, guardado en un archivo y restaurado luego.
//
// A state holds the console's memories (main memory, the runtime's memory with the RELs, the
// locked cache, ARAM, the hardware registers' image), the fiber arena (os/host_fiber.h: where
// every game thread and engine process is, on its own stack) and each runtime module's own
// state, registered with SAVE_STATE_MODULE. Everything sits at fixed addresses, so a state also
// loads after the game was closed, as long as it is the same build of the runtime (a new build
// moves code, so its states are refused with a message rather than crashing).
//
// Saving and loading happen between two frames, on the service fiber (the thread's own stack),
// while every game fiber is stopped. The memory card's files are not part of a state.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace host_fiber {
struct Fiber;
}

namespace save_state {

// main.cpp: runs the game's boot fiber until the game ends, doing the requests in between.
void run_service(host_fiber::Fiber* game);
// The boot fiber's entry point returned.
[[noreturn]] void game_finished();

// From the menu or a hotkey (game thread): done at the next frame's end. There is one save state
// (<user>/StateSaves/quick.mp5state, zstd-compressed): each save replaces it, so the folder never
// grows. `slot` is ignored (kept for the test command's syntax).
void request_save(int slot = 0);
void request_load(int slot = 0);
// aurora_host::present_frame, between two frames: does a pending request.
void run_pending();
// Rollback: a whole-state copy kept in memory (no file, no compression). Call from the game
// fiber between frames, like run_pending. restore_in_memory resumes where snapshot_in_memory
// was called (it returns there a second time) and returns false when there is no snapshot.
void snapshot_in_memory();
bool restore_in_memory();
// Rollback ring: rollback_save(frame) keeps this frame's state (only what changed since the
// previous save is copied); rollback_load(frame) goes back to a kept frame, which then comes back
// out of the rollback_save(frame) call that kept it (host statics are not rolled back). Frames
// newer than it are dropped. Returns false (and changes nothing) for a frame not kept.
void rollback_save(uint64_t frame);
bool rollback_load(uint64_t frame);
void rollback_set_capacity(size_t frames);
struct RollbackStats {
    double last_save_us, last_load_us;
    size_t last_pages, last_small_bytes, kept;
};
RollbackStats rollback_stats();
// Debugging rollback: a hash of each saved module's state (name, hash), and of the fiber stacks.
std::vector<std::pair<std::string, uint64_t>> state_hashes();
// Rollback research: MP5_ROLLBACK_PROBE=1 logs how much state changes per frame (call once per frame).
void probe_frame();

// "Empty", or when the state was saved (local time), or why it cannot be loaded.
std::string describe_slot(int slot = 0);
// A message about the last save or load, for the menu and the on-screen notice ("" if none),
// and how many seconds ago it was set.
std::string last_message(double* age_seconds = nullptr);

// A runtime module's state, outside the memories and the arena.
class Writer {
public:
    void bytes(const void* data, size_t size);
    template <typename T>
    void value(const T& v) { bytes(&v, sizeof v); }
    std::vector<uint8_t> data;
};
class Reader {
public:
    Reader(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}
    void bytes(void* data, size_t size);
    template <typename T>
    void value(T& v) { bytes(&v, sizeof v); }
    bool ok() const { return m_ok; }
private:
    const uint8_t* m_data;
    size_t m_size;
    size_t m_at = 0;
    bool m_ok = true;
};
struct Module {
    Module(const char* name, std::function<void(Writer&)> save, std::function<void(Reader&)> load);
};

}  // namespace save_state

// In a module's .cpp: SAVE_STATE_MODULE(name, [](save_state::Writer& w) {...}, [](save_state::Reader& r) {...});
#define SAVE_STATE_MODULE(name, save, load) static const save_state::Module save_state_module_##name(#name, save, load)
