// See gx_draw.h. Display list commands as YAGCD (section 5.11, "GX FIFO commands") lists
// them.

#include "graphics/gx_draw.h"

#include "graphics/vertex_layout.h"
#include "graphics/widescreen.h"
#include "guest_memory.h"
#include "runtime_log.h"

#include "guest_abi/guest_abi.h"

#include <dolphin/gx.h>
#include <xxhash.h>

#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>

// Hands a whole primitive (a draw command and its vertices, big-endian as the GPU reads
// them) to aurora's command FIFO. Defined in aurora (lib/dolphin/gx/GXVert.cpp) without
// being in its public headers, as WiiCompiled uses it.
namespace aurora::gx::fifo {
bool submit_raw_draw(GXPrimitive primitive, GXVtxFmt vertex_format, const uint8_t* vertices, uint16_t vertex_count,
                     uint32_t vertex_bytes);
}

namespace gx_draw {
namespace {

// Commands of a display list (the first byte of each one).
constexpr uint8_t COMMAND_NOP = 0x00;
constexpr uint8_t COMMAND_LOAD_CP_REGISTER = 0x08;   // + register (1 byte) + value (4)
constexpr uint8_t COMMAND_LOAD_XF_REGISTERS = 0x10;  // + (count - 1) and address (4) + count values (4 each)
constexpr uint8_t COMMAND_LOAD_INDEXED_A = 0x20;     // + index, length and address (4): position matrices
constexpr uint8_t COMMAND_LOAD_INDEXED_D = 0x38;     // ... normal matrices, texture matrices, lights
constexpr uint8_t COMMAND_CALL_DISPLAY_LIST = 0x40;  // + address (4) + size (4)
constexpr uint8_t COMMAND_INVALIDATE_VERTEX_CACHE = 0x48;
constexpr uint8_t COMMAND_LOAD_BP_REGISTER = 0x61;  // + register and value (4)
constexpr uint8_t FIRST_DRAW_COMMAND = 0x80;        // primitive in the high bits, vertex format in the low 3
constexpr uint8_t LAST_DRAW_COMMAND = 0xBF;
constexpr uint8_t VERTEX_FORMAT_MASK = 0x07;
constexpr uint8_t PRIMITIVE_MASK = 0xF8;

// aurora takes array strides of one byte.
constexpr uint32_t LARGEST_ARRAY_STRIDE = 0xFF;

// A primitive whose vertices are still arriving.
struct OpenPrimitive {
    bool open = false;
    uint32_t primitive = 0;
    uint32_t vertex_format = 0;
    uint32_t vertex_count = 0;
    // The size of its vertices in the current vertex layout. Only a primitive drawn right
    // away has one: in a display list the layout is the one of the moment the list runs.
    uint32_t expected_bytes = 0;
    std::vector<uint8_t> vertices;
};
OpenPrimitive g_primitive;

// A primitive inside a display list that aurora recorded, kept to find the arrays that
// its indices use each time the list runs.
struct RecordedPrimitive {
    uint32_t vertex_format = 0;
    uint32_t vertex_count = 0;
    std::vector<uint8_t> vertices;
};

// The display list being recorded (between GXBeginDisplayList and GXEndDisplayList).
struct Recording {
    bool active = false;
    uint32_t guest_address = 0;
    std::vector<RecordedPrimitive> primitives;
};
Recording g_recording;

// A display list that aurora recorded, with what its bytes were when the recording ended.
// The game frees lists and reuses their memory (for a model loaded after a cutscene, say),
// so a list is only taken for the recorded one while its bytes are still the same.
struct RecordedList {
    uint32_t size = 0;
    uint64_t fingerprint = 0;
    std::vector<RecordedPrimitive> primitives;
};

// Every display list that aurora recorded, by the guest address of the list. A list that
// is not here (or no longer matches) comes from the game's files.
std::unordered_map<uint32_t, RecordedList> g_recorded_display_lists;

// FNV-1a: enough to tell whether the bytes of a list changed.
uint64_t fingerprint(const uint8_t* bytes, uint32_t size) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint32_t i = 0; i < size; ++i) {
        hash = (hash ^ bytes[i]) * 0x100000001B3ull;
    }
    return hash;
}

uint32_t read_big_endian16(const uint8_t* bytes) { return (uint32_t{bytes[0]} << 8) | bytes[1]; }

uint32_t read_big_endian32(const uint8_t* bytes) {
    return (uint32_t{bytes[0]} << 24) | (uint32_t{bytes[1]} << 16) | (uint32_t{bytes[2]} << 8) | bytes[3];
}

// How far into each array the draws read: the end of the last element they use.
using ArraySpans = std::array<uint32_t, vertex_layout::ARRAY_COUNT>;

// The spans of the lists called before (without nested calls), by address and size.
struct CachedSpans {
    uint64_t list_hash;
    uint64_t layout;
    ArraySpans spans;
};
std::unordered_map<uint64_t, CachedSpans> g_span_cache;

void add_vertex_spans(uint32_t vertex_format, const vertex_layout::HighestIndices& highest, ArraySpans& spans) {
    for (uint32_t attribute = 0; attribute < vertex_layout::ARRAY_COUNT; ++attribute) {
        if (highest[attribute] < 0) {
            continue;
        }
        const uint32_t end = static_cast<uint32_t>(highest[attribute]) * vertex_layout::array_stride(attribute) +
                             vertex_layout::array_element_size(vertex_format, attribute);
        spans[attribute] = std::max(spans[attribute], end);
    }
}

// The largest part of each array (by attribute and address) that any draw has read so far.
// aurora keeps an array it was given until the next one differs in address or size, so the
// arrays are always given at that largest size: a model's meshes share one array, and with
// each draw's own span the array would be uploaded again for every mesh (8 MiB a frame on
// the file select screen, more than aurora holds).
std::unordered_map<uint64_t, uint32_t> g_array_extents;

// Tells aurora where each used array is and how much of it the draws read.
void publish_arrays(const ArraySpans& spans) {
    for (uint32_t attribute = 0; attribute < vertex_layout::ARRAY_COUNT; ++attribute) {
        if (spans[attribute] == 0) {
            continue;
        }
        const uint32_t address = vertex_layout::array_address(attribute);
        const uint32_t stride = vertex_layout::array_stride(attribute);
        uint32_t& extent = g_array_extents[(uint64_t{attribute} << 32) | address];
        extent = std::max(extent, spans[attribute]);
        const uint8_t* data = guest_memory::host_pointer(address, extent);
        if (data == nullptr) {
            extent = spans[attribute];  // the memory past it is gone: start over from this draw
            data = guest_memory::host_pointer(address, extent);
        }
        if (data == nullptr || stride > LARGEST_ARRAY_STRIDE) {
            runtime_log::warning("gx", "array %u at 0x%08X (stride %u, %u bytes) cannot be given to aurora", attribute,
                                 address, stride, spans[attribute]);
            continue;
        }
        GXSetArray(static_cast<GXAttr>(attribute), data, extent, static_cast<u8>(stride), false);
    }
}

// Walks a display list from the game's files for the arrays its draws and its indexed
// matrix loads read. Returns false when a command is not understood.
bool find_display_list_spans(const uint8_t* list, uint32_t size, ArraySpans& spans) {
    uint32_t offset = 0;
    while (offset < size) {
        const uint8_t command = list[offset++];
        if (command == COMMAND_NOP || command == COMMAND_INVALIDATE_VERTEX_CACHE) {
            continue;
        }
        if (command >= FIRST_DRAW_COMMAND && command <= LAST_DRAW_COMMAND) {
            if (offset + 2 > size) {
                return false;
            }
            const uint32_t vertex_format = command & VERTEX_FORMAT_MASK;
            const uint32_t vertex_count = read_big_endian16(list + offset);
            const uint32_t bytes = vertex_count * vertex_layout::vertex_size(vertex_format);
            offset += 2;
            if (offset + bytes > size) {
                return false;
            }
            vertex_layout::HighestIndices highest;
            highest.fill(-1);
            vertex_layout::find_highest_indices(vertex_format, list + offset, vertex_count, highest);
            add_vertex_spans(vertex_format, highest, spans);
            offset += bytes;
            continue;
        }
        switch (command & PRIMITIVE_MASK) {
            case COMMAND_LOAD_CP_REGISTER:
                offset += 5;
                continue;
            case COMMAND_LOAD_XF_REGISTERS: {
                if (offset + 4 > size) {
                    return false;
                }
                const uint32_t count = (read_big_endian32(list + offset) >> 16) + 1;
                offset += 4 + 4 * count;
                continue;
            }
            case COMMAND_CALL_DISPLAY_LIST:
                offset += 8;
                continue;
            default:
                break;
        }
        if (command >= COMMAND_LOAD_INDEXED_A && command <= COMMAND_LOAD_INDEXED_D && (command & 0x07) == 0) {
            if (offset + 4 > size) {
                return false;
            }
            // index (16 bits), length - 1 in words (4 bits), XF address (12 bits)
            const uint32_t value = read_big_endian32(list + offset);
            const uint32_t index = value >> 16;
            const uint32_t length = (((value >> 12) & 0x0Fu) + 1u) * 4u;
            const uint32_t array = vertex_layout::POSITION_MATRIX_ARRAY + (command - COMMAND_LOAD_INDEXED_A) / 8u;
            spans[array] = std::max(spans[array], index * vertex_layout::array_stride(array) + length);
            offset += 4;
            continue;
        }
        if (command == COMMAND_LOAD_BP_REGISTER) {
            offset += 4;
            continue;
        }
        runtime_log::warning("gx", "display list command 0x%02X at offset %u is not understood", command, offset - 1);
        return false;
    }
    return true;
}

// The arrays that the primitives of a recorded display list read, in the vertex layout
// that the list runs with. A primitive whose vertices do not fit that layout is left out
// (aurora reports the list as it reads it).
void add_recorded_spans(const std::vector<RecordedPrimitive>& primitives, ArraySpans& spans) {
    for (const RecordedPrimitive& primitive : primitives) {
        const uint32_t bytes = primitive.vertex_count * vertex_layout::vertex_size(primitive.vertex_format);
        if (bytes != primitive.vertices.size()) {
            continue;
        }
        vertex_layout::HighestIndices highest;
        highest.fill(-1);
        vertex_layout::find_highest_indices(primitive.vertex_format, primitive.vertices.data(), primitive.vertex_count,
                                            highest);
        add_vertex_spans(primitive.vertex_format, highest, spans);
    }
}

// Hands bytes that are not vertices of a primitive drawn right away to aurora's command
// FIFO (or to the display list it is recording), as they are.
void write_commands(const uint8_t* bytes, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        GXCmd1u8(bytes[i]);
    }
}

// The size of the command at list[offset] (its first byte included), or 0 when it is not understood.
uint32_t command_size(const uint8_t* list, uint32_t offset, uint32_t size) {
    const uint8_t command = list[offset];
    if (command == COMMAND_NOP || command == COMMAND_INVALIDATE_VERTEX_CACHE) {
        return 1;
    }
    if (command >= FIRST_DRAW_COMMAND && command <= LAST_DRAW_COMMAND) {
        if (offset + 3 > size) {
            return 0;
        }
        return 3 + read_big_endian16(list + offset + 1) * vertex_layout::vertex_size(command & VERTEX_FORMAT_MASK);
    }
    switch (command & PRIMITIVE_MASK) {
        case COMMAND_LOAD_CP_REGISTER:
            return 6;
        case COMMAND_LOAD_XF_REGISTERS:
            return offset + 5 > size ? 0 : 5 + 4 * ((read_big_endian32(list + offset + 1) >> 16) + 1);
        case COMMAND_CALL_DISPLAY_LIST:
            return 9;
        default:
            break;
    }
    if (command >= COMMAND_LOAD_INDEXED_A && command <= COMMAND_LOAD_INDEXED_D && (command & 0x07) == 0) {
        return 5;
    }
    if (command == COMMAND_LOAD_BP_REGISTER) {
        return 5;
    }
    return 0;
}

// Copies a display list with every nested GX_CMD_CALL_DL replaced by the bytes of the list it
// calls (aurora skips nested calls: it cannot read guest memory). MP5 builds such lists for its
// models. Returns false when the list has no nested call (nothing to copy) or is not understood.
bool flatten_nested_calls(const uint8_t* list, uint32_t size, std::vector<uint8_t>& out, int depth) {
    bool nested = false;
    uint32_t offset = 0;
    while (offset < size) {
        const uint32_t length = command_size(list, offset, size);
        if (length == 0 || offset + length > size) {
            static int logged = 0;
            if (logged++ < 8) {
                runtime_log::warning("gx", "flatten: command 0x%02X at offset %u of %u not understood", list[offset],
                                     offset, size);
            }
            out.insert(out.end(), list + offset, list + size);  // as it is: aurora reports what it cannot read
            return nested;
        }
        if ((list[offset] & PRIMITIVE_MASK) == COMMAND_CALL_DISPLAY_LIST && depth < 8) {
            const uint32_t address = read_big_endian32(list + offset + 1);
            const uint32_t called_size = read_big_endian32(list + offset + 5);
            const uint8_t* called = guest_memory::host_pointer(address & 0x01FFFFFFu, called_size);
            if (called != nullptr) {
                nested = true;
                flatten_nested_calls(called, called_size, out, depth + 1);
                offset += length;
                continue;
            }
            runtime_log::warning("gx", "nested display list at 0x%08X (%u bytes) is not in memory", address,
                                 called_size);
        }
        out.insert(out.end(), list + offset, list + offset + length);
        offset += length;
    }
    return nested;
}

}  // namespace

void begin_primitive(uint32_t primitive, uint32_t vertex_format, uint32_t vertex_count) {
    finish_primitive();
    g_primitive.open = true;
    g_primitive.primitive = primitive;
    g_primitive.vertex_format = vertex_format & VERTEX_FORMAT_MASK;
    g_primitive.vertex_count = vertex_count;
    g_primitive.vertices.clear();
    if (g_recording.active) {
        // In a display list the vertices are only bytes: the GPU reads them with the
        // vertex layout of the moment the list runs, which the game may not have set yet
        // (it records the lists of its models when it loads them). aurora writes the draw
        // command, after any state the game changed before it; the vertices follow.
        g_primitive.expected_bytes = 0;
        GXBegin(static_cast<GXPrimitive>(primitive), static_cast<GXVtxFmt>(g_primitive.vertex_format),
                static_cast<u16>(vertex_count));
        return;
    }
    g_primitive.expected_bytes = vertex_count * vertex_layout::vertex_size(g_primitive.vertex_format);
}

// A display list call that the game writes to the pipe itself (the SDK's inline
// GXFastCallDisplayList, which MP5's model drawing uses): the command byte, then the list's address
// and size. Gathered here and run as GXCallDisplayList, since aurora cannot read guest memory.
struct PipeCall {
    bool active = false;
    uint8_t bytes[8]{};
    uint32_t count = 0;
};
PipeCall g_pipe_call;

void write_to_pipe(const uint8_t* bytes, uint32_t size) {
    if (!g_primitive.open) {
        if (g_pipe_call.active) {
            while (size > 0 && g_pipe_call.count < sizeof(g_pipe_call.bytes)) {
                g_pipe_call.bytes[g_pipe_call.count++] = *bytes++;
                --size;
            }
            if (g_pipe_call.count == sizeof(g_pipe_call.bytes)) {
                g_pipe_call.active = false;
                call_display_list(read_big_endian32(g_pipe_call.bytes) & 0x01FFFFFFu,
                                  read_big_endian32(g_pipe_call.bytes + 4));
            }
            if (size > 0) {
                write_to_pipe(bytes, size);
            }
            return;
        }
        if (size == 1 && bytes[0] == COMMAND_CALL_DISPLAY_LIST) {
            g_pipe_call = {.active = true};
            return;
        }
        // Not vertex data: a command that the game writes by itself. aurora's command
        // processor reads it like the GPU would.
        write_commands(bytes, size);
        return;
    }
    g_primitive.vertices.insert(g_primitive.vertices.end(), bytes, bytes + size);
    if (!g_recording.active && g_primitive.expected_bytes != 0 &&
        g_primitive.vertices.size() >= g_primitive.expected_bytes) {
        finish_primitive();
    }
}

void finish_primitive() {
    if (!g_primitive.open) {
        return;
    }
    g_primitive.open = false;
    if (g_recording.active) {
        write_commands(g_primitive.vertices.data(), g_primitive.vertices.size());
        GXEnd();
        g_recording.primitives.push_back(
            {g_primitive.vertex_format, g_primitive.vertex_count, std::move(g_primitive.vertices)});
        g_primitive.vertices = {};
        return;
    }
    if (g_primitive.expected_bytes == 0 || g_primitive.vertices.size() != g_primitive.expected_bytes) {
        runtime_log::warning("gx", "a primitive of %u vertices got %zu bytes instead of %u; it is not drawn",
                             g_primitive.vertex_count, g_primitive.vertices.size(), g_primitive.expected_bytes);
        return;
    }
    vertex_layout::HighestIndices highest;
    highest.fill(-1);
    vertex_layout::find_highest_indices(g_primitive.vertex_format, g_primitive.vertices.data(),
                                        g_primitive.vertex_count, highest);
    ArraySpans spans{};
    add_vertex_spans(g_primitive.vertex_format, highest, spans);
    publish_arrays(spans);
    const bool full_screen_layer = widescreen::begin_full_screen_layer(
        g_primitive.vertex_format, g_primitive.vertices.data(), g_primitive.vertex_count);
    aurora::gx::fifo::submit_raw_draw(static_cast<GXPrimitive>(g_primitive.primitive),
                                      static_cast<GXVtxFmt>(g_primitive.vertex_format), g_primitive.vertices.data(),
                                      static_cast<uint16_t>(g_primitive.vertex_count), g_primitive.expected_bytes);
    if (full_screen_layer) widescreen::end_full_screen_layer();
}

void begin_display_list(uint32_t guest_address, uint32_t size) {
    finish_primitive();
    g_recording.active = true;
    g_recording.guest_address = guest_address;
    g_recording.primitives.clear();
    GXBeginDisplayList(guest_memory::host_pointer(guest_address, size), size);
}

uint32_t end_display_list() {
    finish_primitive();
    const uint32_t size = GXEndDisplayList();
    g_recording.active = false;
    const uint8_t* list = guest_memory::host_pointer(g_recording.guest_address, size);
    if (list != nullptr) {
        g_recorded_display_lists[g_recording.guest_address] = {size, fingerprint(list, size),
                                                               std::move(g_recording.primitives)};
    }
    g_recording.primitives = {};
    return size;
}

void call_display_list(uint32_t guest_address, uint32_t size) {
    finish_primitive();
    const uint8_t* list = guest_memory::host_pointer(guest_address, size);
    if (list == nullptr) {
        runtime_log::warning("gx", "display list at 0x%08X (%u bytes) is not in memory", guest_address, size);
        return;
    }
    // The arrays a list reads depend only on its bytes and the vertex layout; walking a list for
    // them on every call was a measurable share of a board's frame, so the answer is kept.
    const uint64_t list_hash = XXH3_64bits(list, size);
    const uint64_t layout = vertex_layout::signature();
    const uint64_t cache_key = (uint64_t{guest_address} << 32) | size;
    if (const auto cached = g_span_cache.find(cache_key);
        cached != g_span_cache.end() && cached->second.list_hash == list_hash && cached->second.layout == layout) {
        publish_arrays(cached->second.spans);
        GXCallDisplayList(list, size);
        return;
    }
    ArraySpans spans{};
    const auto recorded = g_recorded_display_lists.find(guest_address);
    if (recorded != g_recorded_display_lists.end() &&
        (recorded->second.size != size || recorded->second.fingerprint != fingerprint(list, size))) {
        g_recorded_display_lists.erase(recorded);  // its memory holds another list now
        find_display_list_spans(list, size, spans);
    } else if (recorded != g_recorded_display_lists.end()) {
        add_recorded_spans(recorded->second.primitives, spans);
    } else {
        find_display_list_spans(list, size, spans);
    }
    // Nested calls inside the list: hand aurora one list with their bytes in place, whose arrays
    // are found by walking it whole.
    static std::vector<uint8_t> flattened;
    flattened.clear();
    if (flatten_nested_calls(list, size, flattened, 0)) {
        find_display_list_spans(flattened.data(), static_cast<uint32_t>(flattened.size()), spans);
        publish_arrays(spans);
        GXCallDisplayList(flattened.data(), static_cast<uint32_t>(flattened.size()));
        return;
    }
    g_span_cache[cache_key] = {list_hash, layout, spans};
    publish_arrays(spans);
    GXCallDisplayList(list, size);
}

}  // namespace gx_draw
