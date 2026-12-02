// The GX functions of textures and color tables (TLUTs), replaced by aurora's. Addresses
// from config/G4AEE9/symbols.txt.
//
// Las funciones de GX de texturas y tablas de colores (TLUT), reemplazadas por las de
// aurora.
//
// The game keeps a GXTexObj of 32 bytes and a GXTlutObj of 12 in its memory; aurora's are
// larger on the PC (64 and 40 bytes), so each game object gets an aurora object kept
// here, found by the game object's address. The images and tables stay in the game's
// memory: aurora reads them from there, in the console's formats.

#include "graphics/guest_values.h"
#include "save_state.h"
#include "graphics/gx_draw.h"
#include "graphics/widescreen.h"
#include "native_functions.h"

#include <dolphin/gx.h>
#include <xxhash.h>

#include <array>
#include <unordered_map>

namespace {

std::unordered_map<uint32_t, GXTexObj> g_textures;
std::unordered_map<uint32_t, uint32_t> g_texture_images;  // texture object -> guest image address
std::unordered_map<uint32_t, GXTlutObj> g_color_tables;

// For save states: how each texture object and color table was last set up, to set it up the same
// way after a load (the objects themselves hold aurora's IDs of this run).
struct TextureRecipe {
    uint32_t ci = 0;  // GXInitTexObjCI
    uint32_t image = 0, width = 0, height = 0, format = 0, wrap_s = 0, wrap_t = 0, mipmap = 0, color_table = 0;
    uint32_t has_lod = 0, minification = 0, magnification = 0;
    float min_lod = 0, max_lod = 0, lod_bias = 0;
    uint32_t bias_clamp = 0, edge_lod = 0, max_anisotropy = 0;
};
struct ColorTableRecipe {
    uint32_t colors = 0, format = 0, entries = 0;
};
std::unordered_map<uint32_t, TextureRecipe> g_texture_recipes;
std::unordered_map<uint32_t, ColorTableRecipe> g_color_table_recipes;

// aurora gives every GXInitTexObj a new object ID and keeps a cache entry per ID until it
// has gone unused for 600 frames, walking them all each frame. MP5 initializes its texture
// objects again for every material of every frame (mostly one stack local, for one texture
// after another), so the IDs piled up by the thousand (a third of the game thread's time on a
// board) and the 32-bit counter would have run out, which aurora treats as fatal, after about
// a day of play. So an initialization with the same image and parameters as an earlier one
// gets that one's ID, as if the game had kept the object. (aurora still checks the image's
// contents for changes.)
struct TextureInit {
    uint32_t image, width, height, format, wrap_s, wrap_t, mipmap, color_table;
    bool operator==(const TextureInit&) const = default;
};
struct TextureInitHash {
    size_t operator()(const TextureInit& init) const { return XXH3_64bits(&init, sizeof(init)); }
};
std::unordered_map<TextureInit, uint32_t, TextureInitHash> g_texture_ids;

// GXTexObj_'s layout in aurora (lib/gfx/texture.hpp), up to the object's ID.
struct AuroraTexObjPrefix {
    u32 mode0, mode1, image0, image3;
    const void* user_data;
    const void* data;
    u32 width, height, format;
    GXTlut tlut;
    u32 id;
};
static_assert(sizeof(AuroraTexObjPrefix) <= sizeof(GXTexObj));

void keep_texture_id(GXTexObj& texture, const TextureInit& init) {
    auto& id = reinterpret_cast<AuroraTexObjPrefix&>(texture).id;
    id = g_texture_ids.try_emplace(init, id).first->second;
}

// aurora works out the size of an image from its format; the address only has to be
// ordinary memory.
const void* image_data(uint32_t image_address) { return guest_values::host_data(image_address, 1); }

// GXInitTexObj(GXTexObj* texture, void* image, u16 width, u16 height, GXTexFmt format,
// GXTexWrapMode wrap_s, GXTexWrapMode wrap_t, GXBool mipmap)
void GXInitTexObjNative(uint32_t texture_address, uint32_t image_address, uint32_t width, uint32_t height,
                        uint32_t format, uint32_t wrap_s, uint32_t wrap_t, uint32_t mipmap) {
    GXTexObj& texture = g_textures[texture_address];
    GXInitTexObj(&texture, image_data(image_address), static_cast<u16>(width), static_cast<u16>(height),
                 static_cast<GXTexFmt>(format), static_cast<GXTexWrapMode>(wrap_s),
                 static_cast<GXTexWrapMode>(wrap_t), static_cast<GXBool>(mipmap));
    keep_texture_id(texture,
                    {image_address, width, height, format, wrap_s, wrap_t, mipmap, UINT32_MAX});
    g_texture_images[texture_address] = image_address;
    g_texture_recipes[texture_address] = {0, image_address, width, height, format, wrap_s, wrap_t, mipmap, 0};
}
PPC_NATIVE_OVERRIDE_VOID(801558E4, GXInitTexObjNative,
                         (uint32_t texture_address, uint32_t image_address, uint32_t width, uint32_t height,
                          uint32_t format, uint32_t wrap_s, uint32_t wrap_t, uint32_t mipmap),
                         (texture_address, image_address, width, height, format, wrap_s, wrap_t, mipmap));

// GXInitTexObjCI(GXTexObj* texture, void* image, u16 width, u16 height, GXCITexFmt format,
// GXTexWrapMode wrap_s, GXTexWrapMode wrap_t, GXBool mipmap, u32 color_table): the ninth
// argument comes from the stack.
void GXInitTexObjCINative(uint32_t texture_address, uint32_t image_address, uint32_t width, uint32_t height,
                          uint32_t format, uint32_t wrap_s, uint32_t wrap_t, uint32_t mipmap, uint32_t color_table) {
    GXTexObj& texture = g_textures[texture_address];
    GXInitTexObjCI(&texture, image_data(image_address), static_cast<u16>(width), static_cast<u16>(height),
                   static_cast<GXCITexFmt>(format), static_cast<GXTexWrapMode>(wrap_s),
                   static_cast<GXTexWrapMode>(wrap_t), static_cast<GXBool>(mipmap), color_table);
    keep_texture_id(texture,
                    {image_address, width, height, format, wrap_s, wrap_t, mipmap, color_table});
    g_texture_images[texture_address] = image_address;
    g_texture_recipes[texture_address] = {1, image_address, width, height, format, wrap_s, wrap_t, mipmap, color_table};
}
PPC_NATIVE_OVERRIDE_VOID(80155B30, GXInitTexObjCINative,
                         (uint32_t texture_address, uint32_t image_address, uint32_t width, uint32_t height,
                          uint32_t format, uint32_t wrap_s, uint32_t wrap_t, uint32_t mipmap, uint32_t color_table),
                         (texture_address, image_address, width, height, format, wrap_s, wrap_t, mipmap, color_table));

// GXInitTexObjLOD(GXTexObj* texture, GXTexFilter minification, GXTexFilter magnification,
// f32 min_lod, f32 max_lod, f32 lod_bias, GXBool bias_clamp, GXBool edge_lod,
// GXAnisotropy max_anisotropy)
void GXInitTexObjLODNative(uint32_t texture_address, uint32_t minification, uint32_t magnification, float min_lod,
                           float max_lod, float lod_bias, uint32_t bias_clamp, uint32_t edge_lod,
                           uint32_t max_anisotropy) {
    GXInitTexObjLOD(&g_textures[texture_address], static_cast<GXTexFilter>(minification),
                    static_cast<GXTexFilter>(magnification), min_lod, max_lod, lod_bias,
                    static_cast<GXBool>(bias_clamp), static_cast<GXBool>(edge_lod),
                    static_cast<GXAnisotropy>(max_anisotropy));
    TextureRecipe& recipe = g_texture_recipes[texture_address];
    recipe.has_lod = 1;
    recipe.minification = minification;
    recipe.magnification = magnification;
    recipe.min_lod = min_lod;
    recipe.max_lod = max_lod;
    recipe.lod_bias = lod_bias;
    recipe.bias_clamp = bias_clamp;
    recipe.edge_lod = edge_lod;
    recipe.max_anisotropy = max_anisotropy;
}
PPC_NATIVE_OVERRIDE_VOID(80155B78, GXInitTexObjLODNative,
                         (uint32_t texture_address, uint32_t minification, uint32_t magnification, float min_lod,
                          float max_lod, float lod_bias, uint32_t bias_clamp, uint32_t edge_lod,
                          uint32_t max_anisotropy),
                         (texture_address, minification, magnification, min_lod, max_lod, lod_bias, bias_clamp,
                          edge_lod, max_anisotropy));

// GXLoadTexObj(GXTexObj* texture, GXTexMapID map)
void GXLoadTexObjNative(uint32_t texture_address, uint32_t map) {
    gx_draw::finish_primitive();
    GXTexObj& texture = g_textures[texture_address];
    GXLoadTexObj(&texture, static_cast<GXTexMapID>(map));
    widescreen::note_texture(map, GXGetTexObjWidth(&texture), GXGetTexObjHeight(&texture),
                             g_texture_images[texture_address]);
}
PPC_NATIVE_OVERRIDE_VOID(80155E78, GXLoadTexObjNative, (uint32_t texture_address, uint32_t map),
                         (texture_address, map));

// GXInitTlutObj(GXTlutObj* table, void* colors, GXTlutFmt format, u16 entries)
// Like texture objects (see keep_texture_id), a color table initialized again with the same
// parameters keeps its previous ID.
struct AuroraTlutObjPrefix {
    u32 tlut, load_tlut0;
    u16 entries;
    const void* data;
    GXTlutFmt format;
    u32 id;
};
static_assert(sizeof(AuroraTlutObjPrefix) <= sizeof(GXTlutObj));
std::unordered_map<uint64_t, uint32_t> g_color_table_ids;  // (colors, format, entries) -> ID

void GXInitTlutObjNative(uint32_t table_address, uint32_t colors_address, uint32_t format, uint32_t entries) {
    GXTlutObj& table = g_color_tables[table_address];
    GXInitTlutObj(&table, image_data(colors_address), static_cast<GXTlutFmt>(format), static_cast<u16>(entries));
    auto& id = reinterpret_cast<AuroraTlutObjPrefix&>(table).id;
    const uint64_t key = (uint64_t{colors_address} << 32) | (format << 16) | (entries & 0xFFFFu);
    id = g_color_table_ids.try_emplace(key, id).first->second;
    g_color_table_recipes[table_address] = {colors_address, format, entries};
}
PPC_NATIVE_OVERRIDE_VOID(80155ECC, GXInitTlutObjNative,
                         (uint32_t table_address, uint32_t colors_address, uint32_t format, uint32_t entries),
                         (table_address, colors_address, format, entries));

// GXLoadTlut(GXTlutObj* table, u32 slot)
void GXLoadTlutNative(uint32_t table_address, uint32_t slot) {
    gx_draw::finish_primitive();
    GXLoadTlut(&g_color_tables[table_address], slot);
}
PPC_NATIVE_OVERRIDE_VOID(80155F04, GXLoadTlutNative, (uint32_t table_address, uint32_t slot), (table_address, slot));

// GXInvalidateTexAll(void): the game tells the GPU that images in memory changed.
void GXInvalidateTexAllNative() {
    gx_draw::finish_primitive();
    GXInvalidateTexAll();
}
PPC_NATIVE_OVERRIDE_VOID(801560C8, GXInvalidateTexAllNative, (), ());

// Save states: the recipes are saved; a load sets every object up again from them.
SAVE_STATE_MODULE(
    gx_textures,
    [](save_state::Writer& w) {
        const uint32_t tables = static_cast<uint32_t>(g_color_table_recipes.size());
        w.value(tables);
        for (const auto& [address, recipe] : g_color_table_recipes) {
            w.value(address);
            w.value(recipe);
        }
        const uint32_t textures = static_cast<uint32_t>(g_texture_recipes.size());
        w.value(textures);
        for (const auto& [address, recipe] : g_texture_recipes) {
            w.value(address);
            w.value(recipe);
        }
    },
    [](save_state::Reader& r) {
        auto table_recipes = std::move(g_color_table_recipes);
        auto texture_recipes = std::move(g_texture_recipes);
        g_color_tables.clear();
        g_color_table_recipes.clear();
        g_textures.clear();
        g_texture_images.clear();
        g_texture_recipes.clear();
        uint32_t tables = 0;
        r.value(tables);
        for (uint32_t i = 0; i < tables && r.ok(); ++i) {
            uint32_t address = 0;
            ColorTableRecipe recipe;
            r.value(address);
            r.value(recipe);
            GXInitTlutObjNative(address, recipe.colors, recipe.format, recipe.entries);
        }
        uint32_t textures = 0;
        r.value(textures);
        for (uint32_t i = 0; i < textures && r.ok(); ++i) {
            uint32_t address = 0;
            TextureRecipe recipe;
            r.value(address);
            r.value(recipe);
            if (recipe.ci) {
                GXInitTexObjCINative(address, recipe.image, recipe.width, recipe.height, recipe.format, recipe.wrap_s,
                                     recipe.wrap_t, recipe.mipmap, recipe.color_table);
            } else if (recipe.width != 0) {
                GXInitTexObjNative(address, recipe.image, recipe.width, recipe.height, recipe.format, recipe.wrap_s,
                                   recipe.wrap_t, recipe.mipmap);
            }
            if (recipe.has_lod) {
                GXInitTexObjLODNative(address, recipe.minification, recipe.magnification, recipe.min_lod,
                                      recipe.max_lod, recipe.lod_bias, recipe.bias_clamp, recipe.edge_lod,
                                      recipe.max_anisotropy);
            }
        }
    });

}  // namespace
