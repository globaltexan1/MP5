// See widescreen.h.

#include "graphics/widescreen.h"

#include "graphics/gx_draw.h"
#include "graphics/vertex_layout.h"
#include "guest_memory.h"
#include "runtime_log.h"

#include <aurora/aurora.h>
#include <dolphin/gx.h>

#include <algorithm>
#include <cstdlib>
#include <array>
#include <bit>
#include <cstdint>
#include <unordered_set>
#include <vector>
#include <cstdio>
#include <string>
#include <cmath>

namespace widescreen {
namespace {

constexpr float NARROWING = (4.f / 3.f) / (16.f / 9.f);  // 3/4

bool g_enabled = false;
bool g_hud_at_edges = true;
bool g_screen_viewport = true;  // the viewport is part of the screen (not square)
std::array<float, 16> g_projection{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
int g_type = GX_ORTHOGRAPHIC;
bool g_have_projection = false;
float g_viewport_left = 0.f;
float g_viewport_width = 640.f;
constexpr float FULL_SCREEN_VIEWPORT_WIDTH = 600.f;  // the game's framebuffer is 640 wide

// Screen transitions (wipe.c): drawn last in the frame over the whole 640x480 framebuffer, with
// their own projections. A colour fade and the wipes that put a copy of the screen back
// (cross-fade, dissolve, wave, view shift) must cover the whole 16:9 screen, so their projection
// is sent as it is: the colour has no shape to stretch, and the copy holds the 16:9 picture.
// The star and Bowser wipes keep the narrowing (their cut-out keeps its shape); their surround
// is drawn 3x the screen's size, so it already reaches past the 16:9 edges.
constexpr uint32_t WIPE_DATA = 0x8022D958;  // WIPEWORK wipeData: type +0x38, mode +0x39
constexpr int WIPE_TYPE_MASK = 0x7F, WIPE_TYPE_VIEWSHIFT = 4, WIPE_TYPE_STAR = 7, WIPE_TYPE_KOOPA = 9;
constexpr int WIPE_MODE_DUMMY = 0, WIPE_MODE_IN = 1, WIPE_MODE_OUT = 2;

bool near(float a, float b) { return std::abs(a - b) <= 1e-4f * std::max(1.f, std::abs(b)); }

bool is_wipe_projection() {
    const uint32_t word = guest_memory::read32(WIPE_DATA + 0x38);
    const int type = static_cast<int>(word >> 24) & WIPE_TYPE_MASK;
    const int mode = static_cast<int>(word >> 16) & 0xFF;
    if (mode == WIPE_MODE_DUMMY) return false;
    const auto& m = g_projection;
    if (g_type == GX_ORTHOGRAPHIC) {
        // WipeGXInit: MTXOrtho(0, 480, 0, 640, 0, 10).
        const bool wipe_ortho = near(m[0], 2.f / 640.f) && near(m[3], -1.f) && near(m[5], -2.f / 480.f) &&
                                near(m[7], 1.f) && near(m[10], -0.1f) && near(m[11], -1.f);
        if (!wipe_ortho) return false;
        const bool shape_wipe = (type == WIPE_TYPE_STAR || type == WIPE_TYPE_KOOPA) &&
                                (mode == WIPE_MODE_IN || mode == WIPE_MODE_OUT);
        return !shape_wipe;
    }
    // WipeViewShift: MTXPerspective(20, 640/480, 100, 3000), drawn in tiles of the screen.
    return type == WIPE_TYPE_VIEWSHIFT && near(m[5] / m[0], 640.f / 480.f) && near(m[10], -100.f / 2900.f) &&
           near(m[11], -300000.f / 2900.f);
}

void send_projection() {
    std::array<float, 16> m = g_projection;
    if (g_enabled && g_screen_viewport && !is_wipe_projection()) {
        for (int column = 0; column < 4; ++column) m[column] *= NARROWING;
    }
    GXSetProjection(static_cast<const void*>(m.data()), static_cast<GXProjectionType>(g_type));
}

// The HUD at the screen's edges: MP5 places its 2D panels from tables in main.dol's data, in a
// 576-wide 2D space. In 16:9 that space shows 96 more at each side (576/6), so panels on the left
// half move 96 left and those on the right half 96 right. The tables' own values are kept to put
// them back. (Board player panels, on and off screen, 4-player and team layouts.)
struct HudTable {
    uint32_t address;
    int entries;  // HuVec2f {x, y}
};
constexpr HudTable HUD_TABLES[] = {
    {0x801C9D18, 4}, {0x801C9D38, 4}, {0x801C9D58, 2}, {0x801C9D68, 2},
};
constexpr float HUD_SPACE_WIDTH = 576.f;
constexpr float HUD_SHIFT = HUD_SPACE_WIDTH / 6.f;
std::vector<float> g_hud_original;  // x of every entry, in table order

void apply_hud(bool wide) {
    if (g_hud_original.empty()) {
        for (const HudTable& t : HUD_TABLES) {
            for (int i = 0; i < t.entries; ++i) {
                g_hud_original.push_back(std::bit_cast<float>(guest_memory::read32(t.address + i * 8)));
            }
        }
    }
    size_t k = 0;
    for (const HudTable& t : HUD_TABLES) {
        for (int i = 0; i < t.entries; ++i, ++k) {
            const float x = g_hud_original[k];
            const float shift = !wide ? 0.f : x < HUD_SPACE_WIDTH / 2 ? -HUD_SHIFT : HUD_SHIFT;
            guest_memory::write32(t.address + i * 8, std::bit_cast<uint32_t>(x + shift));
        }
    }
}

}  // namespace

void set_enabled(bool enabled) {
    if (g_enabled == enabled) return;
    g_enabled = enabled;
    runtime_log::info("graphics", "widescreen %s", enabled ? "on" : "off");
    apply_hud(enabled && g_hud_at_edges);
    apply_to_aurora();
    if (g_have_projection) {
        gx_draw::finish_primitive();
        send_projection();
    }
}

bool enabled() { return g_enabled; }

void set_hud_at_edges(bool at_edges) {
    g_hud_at_edges = at_edges;
    apply_hud(g_enabled && g_hud_at_edges);
}

void apply_to_aurora() { AuroraSetViewportPolicy(g_enabled ? AURORA_VIEWPORT_16_9 : AURORA_VIEWPORT_FIT); }

void set_viewport(float left, float width, float height) {
    if (std::getenv("MP5_WS_VIEWPORT_DEBUG")) {  // distinct viewports, per overlay
        static std::vector<std::string> seen;
        char line[128];
        std::snprintf(line, sizeof line, "ovl %d viewport left %.0f width %.0f height %.0f",
                      static_cast<int32_t>(guest_memory::read32(0x80288860)), left, width, height);
        if (seen.size() < 200 && std::find(seen.begin(), seen.end(), line) == seen.end()) {
            seen.emplace_back(line);
            runtime_log::info("wsview", "%s", line);
        }
    }
    g_viewport_left = left;
    g_viewport_width = width;
    const bool screen = std::abs(width - height) > 0.5f;
    if (screen != g_screen_viewport) {
        g_screen_viewport = screen;
        if (g_enabled && g_have_projection) send_projection();
    }
}

void set_projection(const float matrix[16], int type) {
    for (int i = 0; i < 16; ++i) g_projection[i] = matrix[i];
    g_type = type;
    g_have_projection = true;
    send_projection();
}

void set_projection_numbers(const float p[7]) {
    std::array<float, 16> m{};
    if (p[0] == 0.f) {  // perspective
        m[0] = p[1]; m[2] = p[2]; m[5] = p[3]; m[6] = p[4]; m[10] = p[5]; m[11] = p[6]; m[14] = -1.f;
    } else {
        m[0] = p[1]; m[3] = p[2]; m[5] = p[3]; m[7] = p[4]; m[10] = p[5]; m[11] = p[6]; m[15] = 1.f;
    }
    set_projection(m.data(), p[0] == 0.f ? GX_PERSPECTIVE : GX_ORTHOGRAPHIC);
}

void game_projection_numbers(float p[7]) {
    const auto& m = g_projection;
    if (g_type == GX_PERSPECTIVE) {
        p[0] = 0.f; p[1] = m[0]; p[2] = m[2]; p[3] = m[5]; p[4] = m[6]; p[5] = m[10]; p[6] = m[11];
    } else {
        p[0] = 1.f; p[1] = m[0]; p[2] = m[3]; p[3] = m[5]; p[4] = m[7]; p[5] = m[10]; p[6] = m[11];
    }
}

bool has_projection() { return g_have_projection; }

namespace {
// Backdrops that only cover the 4:3 screen: octagon-shaped scenery whose angled edges show as
// black corners at 16:9. In 16:9 each is made 4/3 bigger across the screen (x and y alike, so
// nothing stretches; the octagons' edges reach the 16:9 corners at about 1.19x). The game sets
// these models' scale once when it creates them and never again, so it is written every frame
// while their overlay runs (back to 1 in 4:3). Model IDs live in the RELs' .bss at their fixed
// homes (build/rel-pack/homes.json, rel_homes.inc).
constexpr uint32_t OM_CUR_OVL = 0x80288860;  // omcurovl
constexpr uint32_t HU3D_DATA = 0x801FE2F0;   // HU3DMODEL Hu3DData[512]
constexpr uint32_t HU3D_MODEL_SIZE = 0x134;
constexpr uint32_t HU3D_MODEL_SCALE = 0xE4;  // HuVecF scale (Hu3DModelScaleSet)
constexpr uint32_t HU3D_MODEL_HSF = 0xC4;    // HSFDATA* (0 while the slot is free)
constexpr uint32_t HU3D_MODEL_LAYER = 0x06;  // s16 layerNo
constexpr int HU3D_MODEL_MAX = 512;
constexpr float BACKDROP_SCALE = 4.f / 3.f;

// Title screen (bootDll, overlay 1): titleMdlId[2] = TITLE_HSF_back; titleMdlId is s16[4] at
// .bss + 0xC. Until BootTitleCreate runs the IDs are the .bss's zeros: all four must be valid
// and different.
constexpr int OVL_BOOT = 1;
constexpr uint32_t BOOT_TITLE_MODEL_IDS = 0x81827C58 + 0xC;
// The mode screens of the Dream Depot (Party, Mini-Game, Bonus, Story) share one framework: a
// swirl tunnel behind the guide star, sys->model->mdlId[1] (MDMODEL_STAGE; MdModelCreate stores
// it at +2 and mdlId[0] last). sys = &sysWork in the REL's .bss; the SYS layouts differ, so the
// offset of SYS.model is per overlay (the lwz before each REL's call to MdModelCreate; Party's
// 0xC4 matches the decomp). Read with build/rel_dis.py. The tunnel is one the camera looks into:
// only x and y grow, its depth stays.
struct ModeScreen {
    int overlay;            // ovl_table.h index
    uint32_t sys;           // address of `sys` (REL .bss at its home + offset)
    uint32_t model_offset;  // SYS.model
};
constexpr ModeScreen MODE_SCREENS[] = {
    {93, 0x823869E8 + 0x3E8, 0xC0},  // mdminidll: Mini-Game Mode
    {94, 0x823A3CD0 + 0x204, 0x70},  // mdomakedll: Bonus Mode
    {96, 0x824216D8 + 0x2F8, 0xC4},  // mdpartydll: Party Mode
    {98, 0x8246E670 + 0x11C, 0x90},  // mdstorydll: Story Mode
};

bool valid_model(int id) { return id >= 0 && id < HU3D_MODEL_MAX; }

// A pointer the game holds to its data: main memory, or a REL's .bss in the REL pack above it
// (0x81800000-0x82880000, build/rel-pack/homes.json), as sysP is (&sysWork).
bool valid_pointer(uint32_t address) {
    constexpr uint32_t GUEST_DATA_END = 0x82880000;
    return guest_memory::is_cached_main_memory(address) || (address >= 0x81800000u && address < GUEST_DATA_END);
}

void set_model_scale(int id, float x, float y, float z) {
    const uint32_t scale = HU3D_DATA + static_cast<uint32_t>(id) * HU3D_MODEL_SIZE + HU3D_MODEL_SCALE;
    guest_memory::write32(scale, std::bit_cast<uint32_t>(x));
    guest_memory::write32(scale + 4, std::bit_cast<uint32_t>(y));
    guest_memory::write32(scale + 8, std::bit_cast<uint32_t>(z));
}

int title_backdrop() {
    const uint32_t first = guest_memory::read32(BOOT_TITLE_MODEL_IDS);
    const uint32_t second = guest_memory::read32(BOOT_TITLE_MODEL_IDS + 4);
    const int ids[4] = {static_cast<int16_t>(first >> 16), static_cast<int16_t>(first & 0xFFFF),
                        static_cast<int16_t>(second >> 16), static_cast<int16_t>(second & 0xFFFF)};
    for (int i = 0; i < 4; ++i) {
        if (!valid_model(ids[i])) return -1;
        for (int j = 0; j < i; ++j) {
            if (ids[i] == ids[j]) return -1;
        }
    }
    return ids[2];
}

// Screens whose backdrop is every layer-0 model of their overlay (found by listing the live
// models, MP5_WS_MODEL_DEBUG): scaled across (x, y) by just enough to reach the 16:9 edges.
struct LayerZeroBackdrop {
    int overlay;
    float scale;
};
constexpr LayerZeroBackdrop LAYER_ZERO_BACKDROPS[] = {
    {100, 1.2f},  // mgfreedll: Mini-Game Mode's Free Play list (sky and sea, 1.19x of 4:3 wide)
};

void scale_layer_zero_models(float s) {
    for (int id = 0; id < HU3D_MODEL_MAX; ++id) {
        const uint32_t entry = HU3D_DATA + static_cast<uint32_t>(id) * HU3D_MODEL_SIZE;
        if (guest_memory::read32(entry + HU3D_MODEL_HSF) == 0) continue;
        if (static_cast<int16_t>(guest_memory::read16(entry + HU3D_MODEL_LAYER)) != 0) continue;
        set_model_scale(id, s, s, 1.f);
    }
}

int mode_screen_backdrop(const ModeScreen& screen) {
    const uint32_t sys = guest_memory::read32(screen.sys);
    if (!valid_pointer(sys)) return -1;
    const uint32_t model = guest_memory::read32(sys + screen.model_offset);
    if (!valid_pointer(model)) return -1;
    // The work is allocated frames before MdModelCreate fills it (not cleared): mdlId[0] (stored
    // after the stage) and mdlId[1] must be valid and different, and the stage a live layer-0
    // model.
    const uint32_t ids = guest_memory::read32(model);
    const int first = static_cast<int16_t>(ids >> 16), stage = static_cast<int16_t>(ids & 0xFFFF);
    if (!valid_model(first) || !valid_model(stage) || first == stage) return -1;
    const uint32_t entry = HU3D_DATA + static_cast<uint32_t>(stage) * HU3D_MODEL_SIZE;
    if (guest_memory::read32(entry + HU3D_MODEL_HSF) == 0) return -1;
    if (static_cast<int16_t>(guest_memory::read16(entry + HU3D_MODEL_LAYER)) != 0) return -1;
    return stage;
}
}  // namespace

void update_scene() {
    // MP5_WS_MODEL_DEBUG=1: lists the live models 10 s after each overlay change (finding backdrops).
    if (std::getenv("MP5_WS_MODEL_DEBUG")) {
        static int last = -1, frames = 0;
        const int ovl = static_cast<int32_t>(guest_memory::read32(OM_CUR_OVL));
        if (ovl != last) { last = ovl; frames = 0; }
        if (++frames == 600) {
            for (int id = 0; id < HU3D_MODEL_MAX; ++id) {
                const uint32_t e = HU3D_DATA + static_cast<uint32_t>(id) * HU3D_MODEL_SIZE;
                if (guest_memory::read32(e + HU3D_MODEL_HSF) == 0) continue;
                auto f = [&](uint32_t o) { return std::bit_cast<float>(guest_memory::read32(e + o)); };
                runtime_log::info("wsmodel", "ovl %d id %d layer %d cam %04x attr %08x pos %.0f %.0f %.0f scale %.2f %.2f %.2f",
                                  ovl, id, static_cast<int16_t>(guest_memory::read16(e + HU3D_MODEL_LAYER)),
                                  guest_memory::read16(e + 0x30), guest_memory::read32(e + 0x5C), f(0xCC), f(0xD0), f(0xD4),
                                  f(0xE4), f(0xE8), f(0xEC));
            }
        }
    }
    const float s = g_enabled ? BACKDROP_SCALE : 1.f;
    const int overlay = static_cast<int32_t>(guest_memory::read32(OM_CUR_OVL));
    if (overlay == OVL_BOOT) {
        if (const int id = title_backdrop(); id >= 0) set_model_scale(id, s, s, s);
        return;
    }
    for (const LayerZeroBackdrop& backdrop : LAYER_ZERO_BACKDROPS) {
        if (overlay == backdrop.overlay) {
            scale_layer_zero_models(g_enabled ? backdrop.scale : 1.f);
            return;
        }
    }
    for (const ModeScreen& screen : MODE_SCREENS) {
        if (overlay != screen.overlay) continue;
        if (const int id = mode_screen_backdrop(screen); id >= 0) set_model_scale(id, s, s, 1.f);
        return;
    }
}

namespace {
// Position matrices by slot (GX_PNMTX0..9 are 0, 3, ..., 27), as the game loaded them.
std::array<std::array<float, 12>, 10> g_position_matrices = [] {
    std::array<std::array<float, 12>, 10> all{};
    for (auto& m : all) m = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    return all;
}();
unsigned g_current_matrix = 0;
std::array<std::array<unsigned, 2>, 8> g_texture_sizes{};
std::array<unsigned, 8> g_texture_images{};
bool g_copy_source_full = false;
std::unordered_set<unsigned> g_screen_copies;  // guest images holding a copy of the whole screen
bool g_layer_widened = false;
constexpr float FULL_SCREEN_EDGE = 0.99f;  // clip space: covers -1..1 within rounding
constexpr unsigned LAYER_MAX_VERTICES = 8;
constexpr unsigned FILL_TEXTURE_MAX = 16;  // texels each way
constexpr float SCREEN_COPY_EDGE_Y = 0.85f;  // a screen copy may leave thin bands top and bottom
}  // namespace

void note_position_matrix(unsigned slot, const float matrix[12]) {
    if (slot % 3 == 0 && slot / 3 < g_position_matrices.size()) {
        std::copy(matrix, matrix + 12, g_position_matrices[slot / 3].begin());
    }
}

void note_current_matrix(unsigned id) { g_current_matrix = id & 0x3F; }

void note_texture(unsigned map, unsigned width, unsigned height, unsigned image_address) {
    if (map < g_texture_sizes.size()) {
        g_texture_sizes[map] = {width, height};
        g_texture_images[map] = image_address;
    }
}

void note_copy_source(int width) { g_copy_source_full = width >= static_cast<int>(FULL_SCREEN_VIEWPORT_WIDTH); }

void note_copy_destination(unsigned image_address) {
    if (g_copy_source_full) {
        g_screen_copies.insert(image_address);
    } else {
        g_screen_copies.erase(image_address);
    }
}

bool begin_full_screen_layer(unsigned vertex_format, const unsigned char* vertices, unsigned vertex_count) {
    if (!g_enabled || !g_screen_viewport || g_viewport_width < FULL_SCREEN_VIEWPORT_WIDTH ||
        vertex_count < 3 || vertex_count > LAYER_MAX_VERTICES) {
        return false;
    }
    const bool textured = vertex_layout::has_texture_coordinates();
    if (g_current_matrix % 3 != 0 || g_current_matrix / 3 >= g_position_matrices.size()) return false;
    float positions[LAYER_MAX_VERTICES][3];
    if (!vertex_layout::read_direct_positions(vertex_format, vertices, vertex_count, positions, LAYER_MAX_VERTICES)) {
        return false;
    }
    const auto& mv = g_position_matrices[g_current_matrix / 3];
    const auto& pr = g_projection;
    float min_x = 1e9f, max_x = -1e9f, min_y = 1e9f, max_y = -1e9f;
    for (unsigned v = 0; v < vertex_count; ++v) {
        const float* p = positions[v];
        const float ex = mv[0] * p[0] + mv[1] * p[1] + mv[2] * p[2] + mv[3];
        const float ey = mv[4] * p[0] + mv[5] * p[1] + mv[6] * p[2] + mv[7];
        const float ez = mv[8] * p[0] + mv[9] * p[1] + mv[10] * p[2] + mv[11];
        // Clip space with the game's own projection; a perspective one divides by w = -z.
        const float cw = pr[12] * ex + pr[13] * ey + pr[14] * ez + pr[15];
        if (!(cw > 1e-6f)) return false;  // at or behind the eye
        const float cx = (pr[0] * ex + pr[1] * ey + pr[2] * ez + pr[3]) / cw;
        const float cy = (pr[4] * ex + pr[5] * ey + pr[6] * ez + pr[7]) / cw;
        min_x = std::min(min_x, cx); max_x = std::max(max_x, cx);
        min_y = std::min(min_y, cy); max_y = std::max(max_y, cy);
    }
    if (std::getenv("MP5_WS_LAYER_DEBUG")) {  // distinct full-screen-sized quads, per overlay
        static std::vector<std::string> seen;
        char line[160];
        std::snprintf(line, sizeof line, "ovl %d tex %d (%ux%u) type %d n %u x %.2f..%.2f y %.2f..%.2f",
                      static_cast<int32_t>(guest_memory::read32(OM_CUR_OVL)), textured, g_texture_sizes[0][0],
                      g_texture_sizes[0][1], g_type, vertex_count, min_x, max_x, min_y, max_y);
        if (max_x - min_x > 1.5f && seen.size() < 300 && std::find(seen.begin(), seen.end(), line) == seen.end()) {
            seen.emplace_back(line);
            runtime_log::info("wslayer", "%s", line);
        }
    }
    // A texture of a few texels stretched over the screen is a flat fill (the 8x8 one MP5's menus
    // dim the scene with); a bigger one is a picture, which keeps 4:3.
    // A copy of the whole screen holds the 16:9 picture: drawn back over (most of) the screen,
    // it lines up when drawn full width.
    const bool screen_copy = textured && g_screen_copies.count(g_texture_images[0]) != 0;
    if (textured && !screen_copy &&
        (g_texture_sizes[0][0] > FILL_TEXTURE_MAX || g_texture_sizes[0][1] > FILL_TEXTURE_MAX)) {
        return false;
    }
    const float edge_y = screen_copy ? SCREEN_COPY_EDGE_Y : FULL_SCREEN_EDGE;
    if (min_x > -FULL_SCREEN_EDGE || max_x < FULL_SCREEN_EDGE || min_y > -edge_y || max_y < edge_y) {
        return false;
    }
    GXSetProjection(static_cast<const void*>(g_projection.data()), static_cast<GXProjectionType>(g_type));
    g_layer_widened = true;
    return true;
}

void end_full_screen_layer() {
    if (!g_layer_widened) return;
    g_layer_widened = false;
    send_projection();
}

void map_copy_source(int& left, int& width) {
    // Only part of a viewport that covers the whole screen (the game's 640-wide framebuffer).
    if (!g_enabled || !g_screen_viewport || g_viewport_width < FULL_SCREEN_VIEWPORT_WIDTH) return;
    if (width >= static_cast<int>(g_viewport_width)) return;
    const float centre = g_viewport_left + g_viewport_width / 2.f;
    const float copy_centre = left + width / 2.f;
    const float new_width = width * NARROWING;
    const float new_centre = centre + (copy_centre - centre) * NARROWING;
    left = static_cast<int>(std::lround(new_centre - new_width / 2.f));
    width = std::max(1, static_cast<int>(std::lround(new_width)));
}

}  // namespace widescreen
