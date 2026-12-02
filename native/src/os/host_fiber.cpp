// See host_fiber.h.

#include "os/host_fiber.h"

#include "fault_handler.h"
#include "runtime_log.h"

#ifdef _WIN32
#include <windows.h>
#include <intrin.h>
#endif

#include <cstdlib>
#include <cstring>
#include <new>

extern "C" void host_fiber_switch(uint64_t* save_rsp, uint64_t load_rsp);
extern "C" void host_fiber_trampoline();

namespace host_fiber {

struct Fiber {
    uint64_t saved_rsp = 0;  // while switched away
    uint8_t* stack_limit = nullptr;  // lowest committed byte: the stack grows down through a guard page
    uint8_t* stack_low = nullptr;
    uint8_t* stack_high = nullptr;
    uint32_t live = 0;
    uint32_t slot = 0;
};

namespace {

// The arena: an object area (the header below, then pooled objects), and a slot of address space
// per fiber stack, all at fixed addresses (the guest's flat memory is at 0x1000'0000'0000).
constexpr uintptr_t ARENA_BASE = 0x0000'2000'0000'0000ull;
constexpr size_t OBJECT_AREA_BYTES = 128ull << 20;
// Root blocks (module state, root()) each have a fixed place: 16 of 4 MiB after the header, so a
// root is at the same address in every run whatever order modules ask for them in.
constexpr size_t HEADER_BYTES = 1ull << 20;
constexpr size_t ROOT_BYTES = 4ull << 20;
constexpr unsigned ROOT_COUNT = 16;
constexpr uint64_t BUMP_START = HEADER_BYTES + ROOT_COUNT * ROOT_BYTES;
constexpr uintptr_t STACKS_BASE = ARENA_BASE + (1ull << 30);
constexpr size_t STACK_SLOT_BYTES = 16ull << 20;
constexpr uint32_t MAX_FIBERS = 1024;
constexpr size_t SIZE_CLASSES = 12;  // 64 B .. 128 KiB
constexpr size_t STACK_INITIAL_COMMIT = 64u << 10;
constexpr size_t PAGE = 4096;

struct Header {
    Fiber fibers[MAX_FIBERS];
    uint64_t bump = 0;  // object area bytes handed out (from the start of the area)
    uint64_t free_lists[SIZE_CLASSES]{};  // first free block of each size class (address)
    uint64_t root_bytes[ROOT_COUNT]{};  // 0: not used yet
};
static_assert(sizeof(Header) <= HEADER_BYTES);

// The program's thread-local storage for the game's thread, moved to a fixed place at the end of
// the object area: compiled code may keep a thread-local variable's address in a register across
// a call, so suspended frames on saved stacks hold it, and the loader's own block is somewhere
// else in every run.
constexpr size_t TLS_BYTES = 1ull << 20;
constexpr uintptr_t TLS_FIXED = ARENA_BASE + OBJECT_AREA_BYTES - TLS_BYTES;
void* g_original_tls = nullptr;

Header* g_header = nullptr;
Fiber g_service_fiber;  // the starting thread's own stack: not in the arena, never saved
Fiber* g_current = nullptr;

#ifdef _WIN32
// The thread's stack bounds as Windows checks them (unwinding, stack probes).
constexpr size_t TEB_DEALLOCATION_STACK = 0x1478;

void set_stack_bounds(const Fiber& fiber) {
    auto* teb = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    teb->StackBase = fiber.stack_high;
    teb->StackLimit = fiber.stack_limit;
    *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(NtCurrentTeb()) + TEB_DEALLOCATION_STACK) = fiber.stack_low;
}
#endif

#ifdef _WIN32
}  // namespace
}  // namespace host_fiber
extern "C" unsigned int _tls_index;
namespace host_fiber {
namespace {

void put_tls_back() {
    void** array = reinterpret_cast<void**>(__readgsqword(0x58));
    if (g_original_tls != nullptr) {
        array[_tls_index] = g_original_tls;
    }
}

void move_tls_to_fixed_address() {
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& entry = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (entry.VirtualAddress == 0) return;
    const auto* directory = reinterpret_cast<const IMAGE_TLS_DIRECTORY64*>(base + entry.VirtualAddress);
    const size_t bytes = static_cast<size_t>(directory->EndAddressOfRawData - directory->StartAddressOfRawData) +
                         directory->SizeOfZeroFill;
    if (bytes > TLS_BYTES) fault_handler::report_fatal("the program's thread-local storage is too big to move");
    void** array = reinterpret_cast<void**>(__readgsqword(0x58));
    g_original_tls = array[_tls_index];
    std::memcpy(reinterpret_cast<void*>(TLS_FIXED), g_original_tls, bytes);
    array[_tls_index] = reinterpret_cast<void*>(TLS_FIXED);
    std::atexit(put_tls_back);  // the loader frees its own block when the thread ends
}
#endif

// Commits [start, start + bytes) of the arena (rounded out to pages); committing twice is fine.
void commit(void* start, size_t bytes) {
#ifdef _WIN32
    if (bytes == 0) return;
    const auto from = reinterpret_cast<uintptr_t>(start) & ~(PAGE - 1);
    const auto to = (reinterpret_cast<uintptr_t>(start) + bytes + PAGE - 1) & ~(PAGE - 1);
    if (VirtualAlloc(reinterpret_cast<void*>(from), to - from, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
        fault_handler::report_fatal("could not commit fiber arena memory");
    }
#endif
}

// A fiber's stack as Windows grows a thread's: [limit, high) committed, one guard page below it.
void commit_stack(Fiber& fiber) {
    commit(fiber.stack_limit, static_cast<size_t>(fiber.stack_high - fiber.stack_limit));
#ifdef _WIN32
    if (fiber.stack_limit - PAGE >= fiber.stack_low) {
        VirtualAlloc(fiber.stack_limit - PAGE, PAGE, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD);
    }
#endif
}

uint8_t* slot_start(uint32_t slot) { return reinterpret_cast<uint8_t*>(STACKS_BASE + slot * STACK_SLOT_BYTES); }

size_t size_class(size_t bytes, size_t& rounded) {
    size_t index = 0;
    rounded = 64;
    while (rounded < bytes) {
        rounded <<= 1;
        ++index;
    }
    if (index >= SIZE_CLASSES) fault_handler::report_fatal("host_fiber::allocate: object too big");
    return index;
}

}  // namespace

void initialize() {
#ifdef _WIN32
    void* area = VirtualAlloc(reinterpret_cast<void*>(ARENA_BASE), OBJECT_AREA_BYTES, MEM_RESERVE, PAGE_READWRITE);
    void* stacks = VirtualAlloc(reinterpret_cast<void*>(STACKS_BASE), MAX_FIBERS * STACK_SLOT_BYTES, MEM_RESERVE,
                                PAGE_READWRITE);
    if (area != reinterpret_cast<void*>(ARENA_BASE) || stacks != reinterpret_cast<void*>(STACKS_BASE)) {
        fault_handler::report_fatal("could not reserve the fiber arena at its fixed address");
    }
    commit(area, sizeof(Header));
    commit(reinterpret_cast<void*>(TLS_FIXED), TLS_BYTES);
    move_tls_to_fixed_address();
    g_header = new (area) Header();
    g_header->bump = BUMP_START;
    auto* teb = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    g_service_fiber.stack_high = static_cast<uint8_t*>(teb->StackBase);
    g_service_fiber.stack_low =
        *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(NtCurrentTeb()) + TEB_DEALLOCATION_STACK);
    g_service_fiber.stack_limit = static_cast<uint8_t*>(teb->StackLimit);
    g_service_fiber.live = 1;
    g_current = &g_service_fiber;
#else
    fault_handler::report_fatal("host fibers exist only on Windows for now");
#endif
}

Fiber* create(size_t stack_bytes, Entry entry, void* parameter) {
    if (stack_bytes > STACK_SLOT_BYTES) stack_bytes = STACK_SLOT_BYTES;
    stack_bytes = (stack_bytes + 0xFFFF) & ~size_t{0xFFFF};
    for (uint32_t slot = 0; slot < MAX_FIBERS; ++slot) {
        Fiber& fiber = g_header->fibers[slot];
        if (fiber.live) continue;
        uint8_t* high = slot_start(slot) + STACK_SLOT_BYTES;
        uint8_t* low = high - stack_bytes;
        fiber = {};
        fiber.stack_low = low;
        fiber.stack_high = high;
        fiber.stack_limit = high - STACK_INITIAL_COMMIT;
        commit_stack(fiber);
        fiber.live = 1;
        fiber.slot = slot;
        // The first switch "returns" into host_fiber_trampoline with r12 = entry, r13 = parameter
        // (frame layout in host_fiber_x64.S).
        uint8_t* frame = high - 16 - 240;
        std::memset(frame, 0, 240);
        const uint32_t mxcsr = 0x1F80;
        const uint16_t x87 = 0x027F;
        std::memcpy(frame + 160, &mxcsr, 4);
        std::memcpy(frame + 164, &x87, 2);
        const uint64_t entry_bits = reinterpret_cast<uint64_t>(entry);
        const uint64_t parameter_bits = reinterpret_cast<uint64_t>(parameter);
        const uint64_t trampoline = reinterpret_cast<uint64_t>(&host_fiber_trampoline);
        std::memcpy(frame + 192, &entry_bits, 8);       // r12
        std::memcpy(frame + 184, &parameter_bits, 8);   // r13
        std::memcpy(frame + 232, &trampoline, 8);       // return address
        fiber.saved_rsp = reinterpret_cast<uint64_t>(frame);
        return &fiber;
    }
    fault_handler::report_fatal("too many fibers");
}

void destroy(Fiber* fiber) {
    if (fiber == nullptr || fiber == g_current || fiber == &g_service_fiber) return;
#ifdef _WIN32
    VirtualFree(slot_start(fiber->slot), STACK_SLOT_BYTES, MEM_DECOMMIT);
#endif
    fiber->live = 0;
}

void switch_to(Fiber* fiber) {
    if (fiber == g_current) return;
    Fiber* from = g_current;
#ifdef _WIN32
    // Windows moved StackLimit down as the stack grew through its guard page.
    from->stack_limit = static_cast<uint8_t*>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackLimit);
#endif
    g_current = fiber;
#ifdef _WIN32
    set_stack_bounds(*fiber);
#endif
    host_fiber_switch(&from->saved_rsp, fiber->saved_rsp);
}

Fiber* current() { return g_current; }
Fiber* service() { return &g_service_fiber; }

void* allocate(size_t bytes) {
    size_t rounded = 0;
    const size_t index = size_class(bytes, rounded);
    if (const uint64_t block = g_header->free_lists[index]; block != 0) {
        g_header->free_lists[index] = *reinterpret_cast<uint64_t*>(block);
        std::memset(reinterpret_cast<void*>(block), 0, rounded);
        return reinterpret_cast<void*>(block);
    }
    if (g_header->bump + rounded > OBJECT_AREA_BYTES - TLS_BYTES) fault_handler::report_fatal("the fiber arena is full");
    void* block = reinterpret_cast<uint8_t*>(ARENA_BASE) + g_header->bump;
    g_header->bump += rounded;
    commit(block, rounded);
    std::memset(block, 0, rounded);
    return block;
}

void release(void* block, size_t bytes) {
    if (block == nullptr) return;
    size_t rounded = 0;
    const size_t index = size_class(bytes, rounded);
    *static_cast<uint64_t*>(block) = g_header->free_lists[index];
    g_header->free_lists[index] = reinterpret_cast<uint64_t>(block);
}

void* root(unsigned index, size_t bytes) {
    if (index >= ROOT_COUNT || bytes > ROOT_BYTES) fault_handler::report_fatal("host_fiber::root: bad root");
    auto* block = reinterpret_cast<uint8_t*>(ARENA_BASE) + HEADER_BYTES + index * ROOT_BYTES;
    if (g_header->root_bytes[index] == 0) {
        commit(block, bytes);
        std::memset(block, 0, bytes);
        g_header->root_bytes[index] = bytes;
    }
    return block;
}

void for_each_region(void (*visit)(const Region& region, void* context), void* context) {
    auto* base = reinterpret_cast<uint8_t*>(ARENA_BASE);
    visit({base, sizeof(Header)}, context);
    for (unsigned index = 0; index < ROOT_COUNT; ++index) {
        if (g_header->root_bytes[index] != 0) {
            visit({base + HEADER_BYTES + index * ROOT_BYTES, static_cast<size_t>(g_header->root_bytes[index])}, context);
        }
    }
    visit({base + BUMP_START, static_cast<size_t>(g_header->bump - BUMP_START)}, context);
}

bool in_object_area(const void* start, size_t bytes) {
    const auto at = reinterpret_cast<uintptr_t>(start);
    return at >= ARENA_BASE && bytes <= OBJECT_AREA_BYTES && at - ARENA_BASE <= OBJECT_AREA_BYTES - bytes;
}

void for_each_stack(void (*visit)(const Region& stack, void* context), void* context) {
    for (Fiber& fiber : g_header->fibers) {
        if (!fiber.live) continue;
        auto* low = reinterpret_cast<uint8_t*>(fiber.saved_rsp);
        if (&fiber == g_current || low < fiber.stack_low || low >= fiber.stack_high) continue;
        visit({low, static_cast<size_t>(fiber.stack_high - low)}, context);
    }
}

void recommit_live_stacks() {
#ifdef _WIN32
    for (uint32_t slot = 0; slot < MAX_FIBERS; ++slot) {
        Fiber& fiber = g_header->fibers[slot];
        VirtualFree(slot_start(slot), STACK_SLOT_BYTES, MEM_DECOMMIT);
        if (fiber.live && &fiber != g_current) commit_stack(fiber);
    }
#endif
}

void commit_live_stacks() {
    for (Fiber& fiber : g_header->fibers) {
        if (fiber.live && &fiber != g_current) commit_stack(fiber);
    }
}

void prepare_object_area(const void* start, size_t bytes) { commit(const_cast<void*>(start), bytes); }

}  // namespace host_fiber
