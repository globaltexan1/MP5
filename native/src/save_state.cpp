// See save_state.h.

#include "save_state.h"

#include "netplay/session.h"

#include <zstd.h>

#include "fault_handler.h"
#include "guest_memory.h"
#include "hardware/audio_memory.h"
#include "hardware/processor_interface.h"
#include "os/host_fiber.h"
#include "os/rel_link.h"

#include <xxhash.h>
#include "player_folder.h"
#include "runtime_log.h"

#include "guest_abi/guest_abi.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace save_state {
namespace {

constexpr char MAGIC[8] = {'M', 'P', '5', 'S', 'T', 'A', 'T', 'E'};
constexpr uint32_t VERSION = 4;  // 3: zstd-compressed sections, one slot; 4: longer section names

struct FileHeader {
    char magic[8];
    uint32_t version;
    uint32_t section_count;
    uint64_t build_id;
    int64_t saved_at;           // seconds since 1970 (UTC)
    uint64_t resume_fiber;      // the fiber that asked for the save (resumes after a load)
    uint64_t resume_cpu;        // its g_currentCpuContext
};
struct SectionHeader {
    char name[48];  // "module:" + the module's name (24 cut "processor_interface" off: never loaded)
    uint64_t address;  // where it goes (memories and stacks), 0 for modules
    uint64_t bytes;    // uncompressed
    uint64_t stored;   // in the file (zstd)
};
constexpr int ZSTD_LEVEL = 1;  // ~25 MB in ~30 ms; level 3 is 2 MB smaller but takes 70 ms (audio and textures barely shrink)

struct ModuleEntry {
    std::function<void(Writer&)> save;
    std::function<void(Reader&)> load;
};
std::map<std::string, ModuleEntry>& modules() {
    static std::map<std::string, ModuleEntry> all;
    return all;
}

enum class Request { NONE, SAVE, LOAD, FINISHED, SNAPSHOT, RESTORE, RB_SAVE, RB_LOAD };
Request g_request = Request::NONE;
int g_request_slot = 0;
host_fiber::Fiber* g_game = nullptr;
host_fiber::Fiber* g_requester = nullptr;
// The requester's g_currentCpuContext (thread-local state, not in the arena): saved with the state.
CpuContext* g_requester_cpu = nullptr;
std::string g_message;
std::chrono::steady_clock::time_point g_message_at;

void set_message(std::string text) {
    runtime_log::info("state", "%s", text.c_str());
    g_message = std::move(text);
    g_message_at = std::chrono::steady_clock::now();
}

// Changes with every link of the runtime: its code moves, and so do the return addresses on the
// saved stacks.
uint64_t build_id() {
#ifdef _WIN32
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    return (uint64_t{nt->FileHeader.TimeDateStamp} << 32) ^ (uint64_t{nt->OptionalHeader.SizeOfImage} << 8) ^
           nt->OptionalHeader.AddressOfEntryPoint ^ reinterpret_cast<uint64_t>(base);
#else
    return 0;
#endif
}

// One save state, replaced by each save (save_state.h). `slot` is kept in the interface but unused.
std::filesystem::path slot_path(int) { return player_folder::path() / "StateSaves" / "quick.mp5state"; }

// Saves from earlier versions (slot1..8.mp5state): removed the first time a state is saved.
void remove_old_slots() {
    std::error_code error;
    for (int i = 1; i <= 8; ++i) {
        std::filesystem::remove(player_folder::path() / "StateSaves" / ("slot" + std::to_string(i) + ".mp5state"), error);
    }
}

ZSTD_CCtx* compressor() {
    static ZSTD_CCtx* context = [] {
        ZSTD_CCtx* c = ZSTD_createCCtx();
        ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, ZSTD_LEVEL);
        ZSTD_CCtx_setParameter(c, ZSTD_c_nbWorkers, 4);
        return c;
    }();
    return context;
}

struct Memory {
    const char* name;
    uint8_t* start;
    size_t bytes;
};
std::vector<Memory> memories() {
    uint8_t* flat = guest_memory::flat_base();
    return {
        {"mem:main", flat + guest_memory::CACHED_MAIN_MEMORY_BASE, guest_memory::MAIN_MEMORY_SIZE},
        {"mem:runtime", flat + guest_memory::RUNTIME_MEMORY_BASE, guest_memory::RUNTIME_MEMORY_SIZE},
        {"mem:locked", flat + guest_memory::LOCKED_CACHE_BASE, guest_memory::LOCKED_CACHE_SIZE},
        {"mem:hwregs", guest_memory::hardware_register_image(), guest_memory::HARDWARE_REGISTERS_SIZE},
        {"mem:aram", audio_memory::data(), audio_memory::SIZE},
    };
}

void write_section(std::ofstream& out, const char* name, uint64_t address, const void* data, size_t bytes) {
    static std::vector<uint8_t> packed;
    packed.resize(ZSTD_compressBound(bytes));
    const size_t stored = ZSTD_compress2(compressor(), packed.data(), packed.size(), data, bytes);
    if (ZSTD_isError(stored)) {
        out.setstate(std::ios::failbit);
        return;
    }
    SectionHeader header{};
    std::strncpy(header.name, name, sizeof header.name - 1);
    header.address = address;
    header.bytes = bytes;
    header.stored = stored;
    out.write(reinterpret_cast<const char*>(&header), sizeof header);
    out.write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(stored));
}

bool save_to(int slot) {
    const auto path = slot_path(slot);
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    const auto temporary = path.string() + ".tmp";
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    FileHeader header{};
    std::memcpy(header.magic, MAGIC, sizeof MAGIC);
    header.version = VERSION;
    header.build_id = build_id();
    header.saved_at = static_cast<int64_t>(std::time(nullptr));
    header.resume_fiber = reinterpret_cast<uint64_t>(g_requester);
    header.resume_cpu = reinterpret_cast<uint64_t>(g_requester_cpu);
    out.write(reinterpret_cast<const char*>(&header), sizeof header);  // rewritten at the end
    uint32_t sections = 0;
    for (const Memory& memory : memories()) {
        write_section(out, memory.name, reinterpret_cast<uint64_t>(memory.start), memory.start, memory.bytes);
        ++sections;
    }
    struct StackWriter {
        std::ofstream* out;
        uint32_t* sections;
    } stacks{&out, &sections};
    host_fiber::for_each_region(
        [](const host_fiber::Region& region, void* context) {
            auto* writer = static_cast<StackWriter*>(context);
            write_section(*writer->out, "arena", reinterpret_cast<uint64_t>(region.start), region.start, region.bytes);
            ++*writer->sections;
        },
        &stacks);
    host_fiber::for_each_stack(
        [](const host_fiber::Region& stack, void* context) {
            auto* writer = static_cast<StackWriter*>(context);
            write_section(*writer->out, "stack", reinterpret_cast<uint64_t>(stack.start), stack.start, stack.bytes);
            ++*writer->sections;
        },
        &stacks);
    for (const auto& [name, module] : modules()) {
        Writer writer;
        module.save(writer);
        write_section(out, ("module:" + name).c_str(), 0, writer.data.data(), writer.data.size());
        ++sections;
    }
    header.section_count = sections;
    out.seekp(0);
    out.write(reinterpret_cast<const char*>(&header), sizeof header);
    out.close();
    if (!out) return false;
    // The new state replaces the old one in one step: a failed save leaves the old one whole.
    std::filesystem::rename(temporary, path, error);
    if (!error) remove_old_slots();
    return !error;
}

struct LoadedSection {
    SectionHeader header;
    std::vector<uint8_t> data;
};

// Reads and checks a whole state before anything is changed.
bool read_state(int slot, FileHeader& header, std::vector<LoadedSection>& sections, std::string& why) {
    std::ifstream in(slot_path(slot), std::ios::binary);
    if (!in) {
        why = "No save state yet";
        return false;
    }
    in.read(reinterpret_cast<char*>(&header), sizeof header);
    if (!in || std::memcmp(header.magic, MAGIC, sizeof MAGIC) != 0 || header.version != VERSION) {
        why = "The save state is from an older version";
        return false;
    }
    if (header.build_id != build_id()) {
        why = "The save state was made by another build of the game";
        return false;
    }
    sections.resize(header.section_count);
    for (LoadedSection& section : sections) {
        in.read(reinterpret_cast<char*>(&section.header), sizeof section.header);
        if (!in || section.header.bytes > (1ull << 30) || section.header.stored > ZSTD_compressBound(section.header.bytes)) {
            why = "The save state is damaged";
            return false;
        }
        std::vector<uint8_t> packed(section.header.stored);
        in.read(reinterpret_cast<char*>(packed.data()), static_cast<std::streamsize>(packed.size()));
        section.data.resize(section.header.bytes);
        if (!in || ZSTD_decompress(section.data.data(), section.data.size(), packed.data(), packed.size()) !=
                       section.header.bytes) {
            why = "The save state is damaged";
            return false;
        }
    }
    return true;
}

void apply_state(const std::vector<LoadedSection>& sections) {
    // Memories first, then the arena (fiber records), then the stacks it says are live, then
    // the modules (which may look at memory).
    for (const LoadedSection& section : sections) {
        const std::string name = section.header.name;
        for (const Memory& memory : memories()) {
            if (name == memory.name && section.data.size() == memory.bytes) {
                std::memcpy(memory.start, section.data.data(), memory.bytes);
            }
        }
        if (name == "arena" && host_fiber::in_object_area(reinterpret_cast<void*>(section.header.address),
                                                          section.data.size())) {
            host_fiber::prepare_object_area(reinterpret_cast<void*>(section.header.address), section.data.size());
            std::memcpy(reinterpret_cast<void*>(section.header.address), section.data.data(), section.data.size());
        }
    }
    host_fiber::recommit_live_stacks();
    for (const LoadedSection& section : sections) {
        if (std::string(section.header.name) == "stack") {
            std::memcpy(reinterpret_cast<void*>(section.header.address), section.data.data(), section.data.size());
        }
    }
    for (const LoadedSection& section : sections) {
        const std::string name = section.header.name;
        if (name.rfind("module:", 0) != 0) continue;
        auto found = modules().find(name.substr(7));
        if (found == modules().end()) continue;
        Reader reader(section.data.data(), section.data.size());
        found->second.load(reader);
    }
}

std::string format_time(int64_t when) {
    const std::time_t t = static_cast<std::time_t>(when);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    char text[64];
    std::strftime(text, sizeof text, "%Y-%m-%d %H:%M", &local);
    return text;
}

}  // namespace

void Writer::bytes(const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    this->data.insert(this->data.end(), p, p + size);
}

void Reader::bytes(void* data, size_t size) {
    if (m_at + size > m_size) {
        m_ok = false;
        std::memset(data, 0, size);
        return;
    }
    std::memcpy(data, m_data + m_at, size);
    m_at += size;
}

Module::Module(const char* name, std::function<void(Writer&)> save, std::function<void(Reader&)> load) {
    // Its section is named "module:<name>": a longer name would be cut and never loaded again.
    if (std::strlen("module:") + std::strlen(name) >= sizeof(SectionHeader{}.name)) {
        fault_handler::report_fatal("save_state: module name too long");
    }
    modules()[name] = {std::move(save), std::move(load)};
}

// ---- In-memory snapshot (rollback) ----
struct MemorySnapshot {
    bool valid = false;
    host_fiber::Fiber* resume_fiber = nullptr;
    CpuContext* resume_cpu = nullptr;
    std::vector<LoadedSection> sections;
    size_t used = 0;
};
MemorySnapshot g_snapshot;

void keep_section(const char* name, uint64_t address, const void* data, size_t bytes) {
    if (g_snapshot.used == g_snapshot.sections.size()) g_snapshot.sections.emplace_back();
    LoadedSection& section = g_snapshot.sections[g_snapshot.used++];
    section.header = SectionHeader{};
    std::strncpy(section.header.name, name, sizeof section.header.name - 1);
    section.header.address = address;
    section.header.bytes = bytes;
    section.data.resize(bytes);
    std::memcpy(section.data.data(), data, bytes);
}

void snapshot_to_memory() {
    g_snapshot.used = 0;
    for (const Memory& memory : memories()) {
        keep_section(memory.name, reinterpret_cast<uint64_t>(memory.start), memory.start, memory.bytes);
    }
    host_fiber::for_each_region(
        [](const host_fiber::Region& r, void*) {
            keep_section("arena", reinterpret_cast<uint64_t>(r.start), r.start, r.bytes);
        },
        nullptr);
    host_fiber::for_each_stack(
        [](const host_fiber::Region& r, void*) {
            keep_section("stack", reinterpret_cast<uint64_t>(r.start), r.start, r.bytes);
        },
        nullptr);
    for (const auto& [name, module] : modules()) {
        Writer writer;
        module.save(writer);
        keep_section(("module:" + name).c_str(), 0, writer.data.data(), writer.data.size());
    }
    g_snapshot.resume_fiber = g_requester;
    g_snapshot.resume_cpu = g_requester_cpu;
    g_snapshot.valid = true;
}

// ---- Rollback ring: one snapshot per frame, kept as an undo log ----
// "Paged" regions (guest memories + the fiber arena) are compared page by page against a shadow
// copy (= the newest snapshot); each frame's entry keeps the OLD contents of the pages that
// changed since the previous snapshot. Fiber stacks and modules are small and copied whole.
// Restoring frame j: put the shadow back over pages changed since the newest snapshot, then undo
// entries newest..j+1 into memory and shadow, then frame j's stacks and modules.
constexpr size_t RB_PAGE = 4096;
constexpr size_t RB_CHUNK = 256 * 1024;

struct ChunkDiff {
    uint8_t* live = nullptr;
    uint8_t* shadow = nullptr;
    uint64_t* hashes = nullptr;     // the shadow's page hashes (none for ARAM)
    std::vector<uint32_t> offsets;  // changed pages (offset in the chunk)
    std::vector<uint32_t> sizes;    // their sizes (a region's last page may be short)
    std::vector<uint8_t> old;       // their contents before, back to back
};
struct RingEntry {
    uint32_t debug_pi = 0;
    uint64_t debug_seq = 0;
    uint64_t frame = 0;
    std::vector<ChunkDiff> chunks;  // undo from this frame back to the previous one
    size_t chunk_count = 0;
    ChunkDiff aram;                 // same for ARAM pages the DMA wrote
    std::vector<LoadedSection> small;  // stacks + modules of this frame
    size_t small_used = 0;
    host_fiber::Fiber* resume_fiber = nullptr;
    CpuContext* resume_cpu = nullptr;
};
struct Ring {
    std::deque<RingEntry> entries;  // oldest first
    std::vector<RingEntry> spare;
    struct Shadow {
        std::vector<uint8_t> bytes;
        std::vector<uint64_t> hashes;  // one per page
    };
    std::map<uintptr_t, Shadow> shadows;
    std::vector<uint8_t> aram_shadow;  // ARAM as of the newest snapshot (pages the DMA marks)
    size_t capacity = 12;
    uint64_t target = 0;
    bool loaded_ok = false;
    double last_save_us = 0, last_load_us = 0;
    size_t last_pages = 0, last_small_bytes = 0;
};
Ring g_ring;

struct Chunk {
    uint8_t* live;
    uint8_t* shadow;
    uint64_t* hashes;  // of the shadow's pages
    size_t bytes;
};

uint64_t page_hash(const uint8_t* page, size_t bytes) { return XXH3_64bits(page, bytes); }

// A small fixed pool of helper threads for the page scans.
class ScanPool {
public:
    explicit ScanPool(unsigned workers) {
        for (unsigned i = 0; i < workers; ++i) m_threads.emplace_back([this] { work(); });
    }
    // Runs job(i) for i in [0, count) on the helpers and this thread; returns when all are done.
    void run(size_t count, const std::function<void(size_t)>& job) {
        if (count == 0) return;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_job = &job;
            m_count = count;
            m_next.store(0);
            m_done.store(0);
            ++m_generation;
        }
        m_wake.notify_all();
        take(job, count);
        // Wait until every helper that joined this run has left it (a late helper must never
        // pick up indices of the next run with this run's job).
        while (m_done.load(std::memory_order_acquire) < count || m_active.load(std::memory_order_acquire) != 0) {
            std::this_thread::yield();
        }
    }

private:
    void take(const std::function<void(size_t)>& job, size_t count) {
        for (size_t i; (i = m_next.fetch_add(1)) < count;) {
            job(i);
            m_done.fetch_add(1, std::memory_order_release);
        }
    }
    void work() {
        uint64_t seen = 0;
        while (true) {
            const std::function<void(size_t)>* job;
            size_t count;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_wake.wait(lock, [&] { return m_generation != seen; });
                seen = m_generation;
                job = m_job;
                count = m_count;
                m_active.fetch_add(1);
            }
            take(*job, count);
            m_active.fetch_sub(1, std::memory_order_release);
        }
    }
    std::vector<std::thread> m_threads;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    const std::function<void(size_t)>* m_job = nullptr;
    size_t m_count = 0;
    uint64_t m_generation = 0;
    std::atomic<size_t> m_next{0}, m_done{0}, m_active{0};
};
ScanPool& scan_pool() {
    static ScanPool pool(3);
    return pool;
}

struct Span {
    uint8_t* start;
    size_t bytes;
};

// The paged regions now, cut into chunks, each with its shadow (grown from live if a region
// grew). Paged: main memory, the changeable parts of the runtime memory (rel_link), the locked
// cache, the hardware registers and the fiber arena. ARAM is tracked by its DMA instead.
std::vector<Chunk> paged_chunks() {
    std::vector<Span> spans;
    uint8_t* flat = guest_memory::flat_base();
    spans.push_back({flat + guest_memory::CACHED_MAIN_MEMORY_BASE, guest_memory::MAIN_MEMORY_SIZE});
    rel_link::for_each_changeable_range(
        [](uint32_t start, uint32_t bytes, void* c) {
            if (bytes != 0) {
                static_cast<std::vector<Span>*>(c)->push_back({guest_memory::flat_base() + start, bytes});
            }
        },
        &spans);
    spans.push_back({flat + guest_memory::LOCKED_CACHE_BASE, guest_memory::LOCKED_CACHE_SIZE});
    spans.push_back({guest_memory::hardware_register_image(), guest_memory::HARDWARE_REGISTERS_SIZE});
    host_fiber::for_each_region(
        [](const host_fiber::Region& r, void* c) {
            static_cast<std::vector<Span>*>(c)->push_back({static_cast<uint8_t*>(r.start), r.bytes});
        },
        &spans);
    std::vector<Chunk> chunks;
    chunks.reserve(512);
    for (const Span& span : spans) {
        Ring::Shadow& shadow = g_ring.shadows[reinterpret_cast<uintptr_t>(span.start)];
        if (shadow.bytes.size() < span.bytes) {
            const size_t had = shadow.bytes.size();
            shadow.bytes.resize(span.bytes);
            std::memcpy(shadow.bytes.data() + had, span.start + had, span.bytes - had);
            shadow.hashes.resize((span.bytes + RB_PAGE - 1) / RB_PAGE);
            for (size_t page = had / RB_PAGE; page < shadow.hashes.size(); ++page) {
                const size_t at = page * RB_PAGE;
                shadow.hashes[page] = page_hash(shadow.bytes.data() + at, std::min(RB_PAGE, span.bytes - at));
            }
        }
        for (size_t at = 0; at < span.bytes; at += RB_CHUNK) {
            chunks.push_back({span.start + at, shadow.bytes.data() + at, shadow.hashes.data() + at / RB_PAGE,
                              std::min(RB_CHUNK, span.bytes - at)});
        }
    }
    return chunks;
}

void keep_small(RingEntry& entry, const char* name, uint64_t address, const void* data, size_t bytes) {
    if (entry.small_used == entry.small.size()) entry.small.emplace_back();
    LoadedSection& section = entry.small[entry.small_used++];
    section.header = SectionHeader{};
    std::strncpy(section.header.name, name, sizeof section.header.name - 1);
    section.header.address = address;
    section.header.bytes = bytes;
    section.data.resize(bytes);
    std::memcpy(section.data.data(), data, bytes);
}

void ring_save(uint64_t frame) {
    const auto started = std::chrono::steady_clock::now();
    // Saving a frame again (after a load) replaces it and anything newer.
    while (!g_ring.entries.empty() && g_ring.entries.back().frame >= frame) {
        g_ring.spare.push_back(std::move(g_ring.entries.back()));
        g_ring.entries.pop_back();
    }
    if (g_ring.entries.size() >= g_ring.capacity) {
        g_ring.spare.push_back(std::move(g_ring.entries.front()));
        g_ring.entries.pop_front();
    }
    RingEntry entry;
    if (!g_ring.spare.empty()) {
        entry = std::move(g_ring.spare.back());
        g_ring.spare.pop_back();
    }
    entry.frame = frame;
    entry.small_used = 0;
    const std::vector<Chunk> chunks = paged_chunks();
    if (entry.chunks.size() < chunks.size()) entry.chunks.resize(chunks.size());
    entry.chunk_count = chunks.size();
    scan_pool().run(chunks.size(), [&](size_t i) {
        const Chunk& c = chunks[i];
        ChunkDiff& d = entry.chunks[i];
        d.live = c.live;
        d.shadow = c.shadow;
        d.hashes = c.hashes;
        d.offsets.clear();
        d.sizes.clear();
        d.old.clear();
        for (size_t at = 0; at < c.bytes; at += RB_PAGE) {
            const size_t n = std::min(RB_PAGE, c.bytes - at);
            const uint64_t hash = page_hash(c.live + at, n);
            if (hash == c.hashes[at / RB_PAGE]) continue;
            c.hashes[at / RB_PAGE] = hash;
            d.offsets.push_back(static_cast<uint32_t>(at));
            d.sizes.push_back(static_cast<uint32_t>(n));
            d.old.insert(d.old.end(), c.shadow + at, c.shadow + at + n);
            std::memcpy(c.shadow + at, c.live + at, n);
        }
    });
    // ARAM: the pages the DMA wrote since the last save.
    if (g_ring.aram_shadow.empty()) {
        g_ring.aram_shadow.assign(audio_memory::data(), audio_memory::data() + audio_memory::SIZE);
    }
    entry.aram.live = audio_memory::data();
    entry.aram.shadow = g_ring.aram_shadow.data();
    entry.aram.hashes = nullptr;
    entry.aram.offsets.clear();
    entry.aram.sizes.clear();
    entry.aram.old.clear();
    audio_memory::take_written(
        [](uint32_t page, void* c) {
            ChunkDiff& d = *static_cast<ChunkDiff*>(c);
            const size_t at = size_t{page} * audio_memory::PAGE_SIZE;
            if (std::memcmp(d.shadow + at, d.live + at, audio_memory::PAGE_SIZE) == 0) return;
            d.offsets.push_back(static_cast<uint32_t>(at));
            d.sizes.push_back(audio_memory::PAGE_SIZE);
            d.old.insert(d.old.end(), d.shadow + at, d.shadow + at + audio_memory::PAGE_SIZE);
            std::memcpy(d.shadow + at, d.live + at, audio_memory::PAGE_SIZE);
        },
        &entry.aram);
    size_t pages = entry.aram.offsets.size();
    for (size_t i = 0; i < entry.chunk_count; ++i) pages += entry.chunks[i].offsets.size();
    host_fiber::for_each_stack(
        [](const host_fiber::Region& r, void* c) {
            keep_small(*static_cast<RingEntry*>(c), "stack", reinterpret_cast<uint64_t>(r.start), r.start, r.bytes);
        },
        &entry);
    for (const auto& [name, module] : modules()) {
        Writer writer;
        module.save(writer);
        keep_small(entry, ("module:" + name).c_str(), 0, writer.data.data(), writer.data.size());
    }
    size_t small_bytes = 0;
    for (size_t i = 0; i < entry.small_used; ++i) small_bytes += entry.small[i].data.size();
    static uint64_t debug_seq = 0;
    entry.debug_seq = ++debug_seq;
    entry.debug_pi = processor_interface::pending_interrupts();
    entry.resume_fiber = g_requester;
    entry.resume_cpu = g_requester_cpu;
    g_ring.entries.push_back(std::move(entry));
    g_ring.last_pages = pages;
    g_ring.last_small_bytes = small_bytes;
    g_ring.last_save_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
}

std::vector<std::pair<std::string, uint64_t>> state_hashes() {
    std::vector<std::pair<std::string, uint64_t>> out;
    for (const auto& [name, module] : modules()) {
        Writer writer;
        module.save(writer);
        out.emplace_back(name, XXH3_64bits(writer.data.data(), writer.data.size()));
    }
    XXH3_state_t* st = XXH3_createState();
    XXH3_64bits_reset(st);
    host_fiber::for_each_stack(
        [](const host_fiber::Region& r, void* c) { XXH3_64bits_update(static_cast<XXH3_state_t*>(c), r.start, r.bytes); }, st);
    out.emplace_back("stacks", XXH3_64bits_digest(st));
    XXH3_freeState(st);
    return out;
}

// Puts an entry's old pages back into memory and the shadow.
void undo_diff(const ChunkDiff& d) {
    size_t from = 0;
    for (size_t k = 0; k < d.offsets.size(); ++k) {
        const uint8_t* old = d.old.data() + from;
        std::memcpy(d.live + d.offsets[k], old, d.sizes[k]);
        std::memcpy(d.shadow + d.offsets[k], old, d.sizes[k]);
        if (d.hashes != nullptr) d.hashes[d.offsets[k] / RB_PAGE] = page_hash(old, d.sizes[k]);
        from += d.sizes[k];
    }
}

void undo_entry(const RingEntry& entry) {
    scan_pool().run(entry.chunk_count, [&](size_t i) { undo_diff(entry.chunks[i]); });
    undo_diff(entry.aram);
}

bool ring_load(uint64_t frame, host_fiber::Fiber*& resume) {
    const auto started = std::chrono::steady_clock::now();
    if (std::none_of(g_ring.entries.begin(), g_ring.entries.end(), [&](const RingEntry& e) { return e.frame == frame; })) {
        return false;
    }
    // 1. Back to the newest snapshot: wherever memory differs from the shadow, take the shadow.
    const std::vector<Chunk> chunks = paged_chunks();
    scan_pool().run(chunks.size(), [&](size_t i) {
        const Chunk& c = chunks[i];
        for (size_t at = 0; at < c.bytes; at += RB_PAGE) {
            const size_t n = std::min(RB_PAGE, c.bytes - at);
            if (page_hash(c.live + at, n) != c.hashes[at / RB_PAGE]) std::memcpy(c.live + at, c.shadow + at, n);
        }
    });
    audio_memory::take_written(
        [](uint32_t page, void*) {
            const size_t at = size_t{page} * audio_memory::PAGE_SIZE;
            std::memcpy(audio_memory::data() + at, g_ring.aram_shadow.data() + at, audio_memory::PAGE_SIZE);
        },
        nullptr);
    // 2. Undo newer frames, newest first; they leave the ring.
    while (g_ring.entries.back().frame != frame) {
        undo_entry(g_ring.entries.back());
        g_ring.spare.push_back(std::move(g_ring.entries.back()));
        g_ring.entries.pop_back();
    }
    // 3. That frame's stacks and modules (the arena, with the fiber records, is paged: done).
    const RingEntry& entry = g_ring.entries.back();
    host_fiber::commit_live_stacks();
    for (size_t i = 0; i < entry.small_used; ++i) {
        const LoadedSection& section = entry.small[i];
        if (std::string(section.header.name) == "stack") {
            std::memcpy(reinterpret_cast<void*>(section.header.address), section.data.data(), section.data.size());
        }
    }
    for (size_t i = 0; i < entry.small_used; ++i) {
        const std::string name = entry.small[i].header.name;
        if (name.rfind("module:", 0) != 0) continue;
        auto module = modules().find(name.substr(7));
        if (module == modules().end()) continue;
        Reader reader(entry.small[i].data.data(), entry.small[i].data.size());
        module->second.load(reader);
    }
    resume = entry.resume_fiber;
    g_requester_cpu = entry.resume_cpu;
    if (std::getenv("MP5_NETPLAY_ROLLBACK_VERIFY") != nullptr) {
        runtime_log::info("rollback", "load %llu: entry save #%llu, interrupts at save %x, after load %x, %zu kept",
                          (unsigned long long)frame, (unsigned long long)entry.debug_seq, entry.debug_pi,
                          processor_interface::pending_interrupts(), g_ring.entries.size());
    }
    // The entry for `frame` stays until rollback_save(frame) runs again on the way out.
    g_ring.last_load_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
    return true;
}

void run_service(host_fiber::Fiber* game) {
    g_game = game;
    host_fiber::Fiber* resume = game;
    while (true) {
        host_fiber::switch_to(resume);
        // A game fiber switched here with a request; every game fiber is stopped now.
        const Request request = g_request;
        g_request = Request::NONE;
        resume = g_requester;
        if (request == Request::FINISHED) return;
        if (request == Request::RB_SAVE) {
            ring_save(g_ring.target);
        } else if (request == Request::RB_LOAD) {
            g_ring.loaded_ok = ring_load(g_ring.target, resume);
        } else if (request == Request::SNAPSHOT) {
            snapshot_to_memory();
        } else if (request == Request::RESTORE) {
            if (g_snapshot.valid) {
                const std::vector<LoadedSection> view(g_snapshot.sections.begin(),
                                                      g_snapshot.sections.begin() + g_snapshot.used);
                apply_state(view);
                resume = g_snapshot.resume_fiber;
                g_requester_cpu = g_snapshot.resume_cpu;
            }
        }
        if (request == Request::SAVE) {
            const auto started = std::chrono::steady_clock::now();
            const bool saved = save_to(g_request_slot);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
            std::error_code error;
            const auto size = std::filesystem::file_size(slot_path(0), error);
            set_message(saved ? "State saved (" + std::to_string(size / (1024 * 1024)) + " MB, " +
                                    std::to_string(ms.count()) + " ms)"
                              : "Could not save the state");
        } else if (request == Request::LOAD) {
            FileHeader header{};
            std::vector<LoadedSection> sections;
            std::string why;
            if (!read_state(g_request_slot, header, sections, why)) {
                set_message(why);
            } else {
                CpuContext* resume_cpu = nullptr;
                apply_state(sections);
                resume = reinterpret_cast<host_fiber::Fiber*>(header.resume_fiber);
                std::memcpy(&resume_cpu, &header.resume_cpu, sizeof resume_cpu);
                if (resume_cpu != nullptr) g_requester_cpu = resume_cpu;
                set_message("State loaded (saved " + format_time(header.saved_at) + ")");
            }
        }
    }
}

void game_finished() {
    g_request = Request::FINISHED;
    g_requester = host_fiber::current();
    host_fiber::switch_to(host_fiber::service());
    fault_handler::report_fatal("the finished game was resumed");
}

void request_save(int slot) {
    if (netplay::session::active()) {  // a state would change the game on this PC only
        set_message(std::string("Save states: ") + netplay::session::LOCKED_TEXT);
        return;
    }
    g_request = Request::SAVE;
    g_request_slot = slot;
}

void request_load(int slot) {
    if (netplay::session::active()) {
        set_message(std::string("Save states: ") + netplay::session::LOCKED_TEXT);
        return;
    }
    g_request = Request::LOAD;
    g_request_slot = slot;
}

void run_pending() {
    // Testing: MP5_STATE_COMMANDS=<file> holding "save N" or "load N" (taken once, then deleted).
    static const char* commands = std::getenv("MP5_STATE_COMMANDS");
    if (commands != nullptr && g_request == Request::NONE) {
        std::ifstream in(commands);
        std::string verb;
        int slot = 0;
        if (in >> verb >> slot) {
            in.close();
            std::error_code error;
            std::filesystem::remove(commands, error);
            if (verb == "save") request_save(slot);
            if (verb == "load") request_load(slot);
        }
    }
    if (g_request != Request::SAVE && g_request != Request::LOAD) return;
    g_requester = host_fiber::current();
    CpuContext* const my_cpu = g_currentCpuContext;
    g_requester_cpu = my_cpu;
    host_fiber::switch_to(host_fiber::service());
    // Back: after a save, or after a load (then this is the fiber that saved that state, and the
    // service set g_requester_cpu to its context).
    g_currentCpuContext = g_requester_cpu;
    if (g_currentCpuContext != nullptr) MkwApplyHostNiMode(g_currentCpuContext->fpscr);
}

namespace {
void switch_for(Request request) {
    g_request = request;
    g_requester = host_fiber::current();
    g_requester_cpu = g_currentCpuContext;
    host_fiber::switch_to(host_fiber::service());
    g_currentCpuContext = g_requester_cpu;
    if (g_currentCpuContext != nullptr) MkwApplyHostNiMode(g_currentCpuContext->fpscr);
}
}  // namespace

void snapshot_in_memory() { switch_for(Request::SNAPSHOT); }

bool restore_in_memory() {
    if (!g_snapshot.valid) return false;
    switch_for(Request::RESTORE);
    return true;
}

void rollback_save(uint64_t frame) {
    g_ring.target = frame;
    switch_for(Request::RB_SAVE);
}

bool rollback_load(uint64_t frame) {
    if (std::none_of(g_ring.entries.begin(), g_ring.entries.end(), [&](const RingEntry& e) { return e.frame == frame; })) {
        return false;
    }
    g_ring.target = frame;
    switch_for(Request::RB_LOAD);
    return true;  // not reached when the load worked: rollback_save(frame) returns instead
}

void rollback_set_capacity(size_t frames) { g_ring.capacity = std::max<size_t>(frames, 2); }

RollbackStats rollback_stats() {
    return {g_ring.last_save_us, g_ring.last_load_us, g_ring.last_pages, g_ring.last_small_bytes,
            g_ring.entries.size()};
}

// ---- Rollback research probe (MP5_ROLLBACK_PROBE=1) ----
// Keeps a shadow copy of every state region and, each frame, compares it page by page: logs the
// changed pages per frame and what finding + copying them costs (the price of a per-frame snapshot).
namespace {
struct ProbeRegion {
    std::string name;
    uint8_t* start;
    size_t bytes;
    std::vector<uint8_t> shadow;
};
std::vector<ProbeRegion> probe_regions() {
    std::vector<ProbeRegion> list;
    for (const Memory& m : memories()) list.push_back({m.name, m.start, m.bytes, {}});
    host_fiber::for_each_region(
        [](const host_fiber::Region& r, void* c) {
            static_cast<std::vector<ProbeRegion>*>(c)->push_back({"arena", static_cast<uint8_t*>(r.start), r.bytes, {}});
        },
        &list);
    host_fiber::for_each_stack(
        [](const host_fiber::Region& r, void* c) {
            static_cast<std::vector<ProbeRegion>*>(c)->push_back({"stack", static_cast<uint8_t*>(r.start), r.bytes, {}});
        },
        &list);
    return list;
}
}  // namespace

void probe_frame() {
    static const bool enabled = std::getenv("MP5_ROLLBACK_PROBE") != nullptr;
    if (!enabled) return;
    constexpr size_t PAGE = 4096;
    static std::map<std::string, std::vector<uint8_t>> shadows;  // key: name@address
    static uint64_t frames = 0, pages_total = 0, pages_max = 0, bytes_all = 0;
    static double us_total = 0, us_max = 0;
    static std::map<std::string, uint64_t> by_region;
    const auto started = std::chrono::steady_clock::now();
    uint64_t changed = 0, all = 0;
    for (ProbeRegion& r : probe_regions()) {
        auto& shadow = shadows[r.name + "@" + std::to_string(reinterpret_cast<uintptr_t>(r.start))];
        all += r.bytes;
        if (shadow.size() != r.bytes) {
            shadow.assign(r.start, r.start + r.bytes);
            continue;
        }
        for (size_t at = 0; at < r.bytes; at += PAGE) {
            const size_t n = std::min(PAGE, r.bytes - at);
            if (std::memcmp(shadow.data() + at, r.start + at, n) != 0) {
                std::memcpy(shadow.data() + at, r.start + at, n);
                ++changed;
                ++by_region[r.name];
            }
        }
    }
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count();
    if (frames++ == 0) return;  // first frame only fills the shadows
    pages_total += changed;
    pages_max = std::max(pages_max, changed);
    us_total += us;
    us_max = std::max(us_max, us);
    bytes_all = all;
    if (frames % 120 == 0) {
        std::string regions;
        for (auto& [name, n] : by_region) regions += " " + name + "=" + std::to_string(n / 119);
        runtime_log::info("rollback-probe",
                          "state %.1f MB; changed pages/frame avg %.0f (%.0f KB) max %llu; compare+copy avg %.0f us max %.0f us;%s",
                          bytes_all / 1048576.0, pages_total / 119.0, pages_total * 4.0 / 119.0,
                          static_cast<unsigned long long>(pages_max), us_total / 119.0, us_max, regions.c_str());
        pages_total = pages_max = 0;
        us_total = us_max = 0;
        by_region.clear();
    }
}

std::string describe_slot(int slot) {
    std::ifstream in(slot_path(slot), std::ios::binary);
    if (!in) return "Empty";
    FileHeader header{};
    in.read(reinterpret_cast<char*>(&header), sizeof header);
    if (!in || std::memcmp(header.magic, MAGIC, sizeof MAGIC) != 0 || header.version != VERSION) return "Unreadable";
    if (header.build_id != build_id()) return format_time(header.saved_at) + " (older build)";
    return format_time(header.saved_at);
}

std::string last_message(double* age_seconds) {
    if (age_seconds != nullptr) {
        *age_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_message_at).count();
    }
    return g_message;
}

}  // namespace save_state
