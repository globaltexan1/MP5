// GX functions that have to be native because they share hardware registers with other
// natives, or read back state that only aurora holds.
//
// Funciones GX que tienen que ser nativas porque comparten registros con otras nativas.
//
// The SDK keeps a copy of each GPU register in the game's memory and writes the whole
// register whenever one of its fields changes. A translated function therefore writes back
// the game's copy of the register, whose other fields are stale once a native (aurora) has
// set them. Examples: GXSetTevSwapMode rewrites the TEV alpha combiner register (and with it
// the alpha inputs GXSetTevAlphaIn set; the movies came out green), GXSetCurrentMtx the
// matrix index register that also holds the texture matrices, GXSetNumIndStages and
// GXSetCoPlanar the register that GXSetNumTevStages and GXSetCullMode use, GXSetDither the
// blend register. And the getters (GXGetProjectionv, GXGetViewportv) would read the game's
// copy, which the natives never fill. So every one of them goes to aurora.

#include "graphics/guest_values.h"
#include "graphics/gx_draw.h"
#include "graphics/widescreen.h"
#include "guest_memory.h"
#include "native_functions.h"

#include <dolphin/gx.h>

#include <array>
#include <bit>
#include <cstdint>

namespace {

// ---- TEV: swap tables, konstant selection, indirect texturing ----

void GXSetTevSwapModeNative(uint32_t stage, uint32_t ras_sel, uint32_t tex_sel) {
    gx_draw::finish_primitive();
    GXSetTevSwapMode(static_cast<GXTevStageID>(stage), static_cast<GXTevSwapSel>(ras_sel),
                     static_cast<GXTevSwapSel>(tex_sel));
}
PPC_NATIVE_OVERRIDE_VOID(80157214, GXSetTevSwapModeNative, (uint32_t stage, uint32_t ras_sel, uint32_t tex_sel),
                         (stage, ras_sel, tex_sel));

void GXSetTevSwapModeTableNative(uint32_t table, uint32_t red, uint32_t green, uint32_t blue, uint32_t alpha) {
    gx_draw::finish_primitive();
    GXSetTevSwapModeTable(static_cast<GXTevSwapSel>(table), static_cast<GXTevColorChan>(red),
                          static_cast<GXTevColorChan>(green), static_cast<GXTevColorChan>(blue),
                          static_cast<GXTevColorChan>(alpha));
}
PPC_NATIVE_OVERRIDE_VOID(8015725C, GXSetTevSwapModeTableNative,
                         (uint32_t table, uint32_t red, uint32_t green, uint32_t blue, uint32_t alpha),
                         (table, red, green, blue, alpha));

void GXSetTevKColorSelNative(uint32_t stage, uint32_t sel) {
    gx_draw::finish_primitive();
    GXSetTevKColorSel(static_cast<GXTevStageID>(stage), static_cast<GXTevKColorSel>(sel));
}
PPC_NATIVE_OVERRIDE_VOID(8015715C, GXSetTevKColorSelNative, (uint32_t stage, uint32_t sel), (stage, sel));

void GXSetTevKAlphaSelNative(uint32_t stage, uint32_t sel) {
    gx_draw::finish_primitive();
    GXSetTevKAlphaSel(static_cast<GXTevStageID>(stage), static_cast<GXTevKAlphaSel>(sel));
}
PPC_NATIVE_OVERRIDE_VOID(801571B8, GXSetTevKAlphaSelNative, (uint32_t stage, uint32_t sel), (stage, sel));

void GXSetTevDirectNative(uint32_t stage) {
    gx_draw::finish_primitive();
    GXSetTevDirect(static_cast<GXTevStageID>(stage));
}
PPC_NATIVE_OVERRIDE_VOID(80156B5C, GXSetTevDirectNative, (uint32_t stage), (stage));

void GXSetTevIndirectNative(uint32_t stage, uint32_t ind_stage, uint32_t format, uint32_t bias_sel,
                            uint32_t matrix_sel, uint32_t wrap_s, uint32_t wrap_t, uint32_t add_prev,
                            uint32_t utc_lod, uint32_t alpha_sel) {
    gx_draw::finish_primitive();
    GXSetTevIndirect(static_cast<GXTevStageID>(stage), static_cast<GXIndTexStageID>(ind_stage),
                     static_cast<GXIndTexFormat>(format), static_cast<GXIndTexBiasSel>(bias_sel),
                     static_cast<GXIndTexMtxID>(matrix_sel), static_cast<GXIndTexWrap>(wrap_s),
                     static_cast<GXIndTexWrap>(wrap_t), static_cast<GXBool>(add_prev), static_cast<GXBool>(utc_lod),
                     static_cast<GXIndTexAlphaSel>(alpha_sel));
}
PPC_NATIVE_OVERRIDE_VOID(80156724, GXSetTevIndirectNative,
                         (uint32_t stage, uint32_t ind_stage, uint32_t format, uint32_t bias_sel, uint32_t matrix_sel,
                          uint32_t wrap_s, uint32_t wrap_t, uint32_t add_prev, uint32_t utc_lod, uint32_t alpha_sel),
                         (stage, ind_stage, format, bias_sel, matrix_sel, wrap_s, wrap_t, add_prev, utc_lod,
                          alpha_sel));

void GXSetTevIndWarpNative(uint32_t stage, uint32_t ind_stage, uint32_t signed_offsets, uint32_t replace_mode,
                           uint32_t matrix_sel) {
    gx_draw::finish_primitive();
    GXSetTevIndWarp(static_cast<GXTevStageID>(stage), static_cast<GXIndTexStageID>(ind_stage),
                    static_cast<GXBool>(signed_offsets), static_cast<GXBool>(replace_mode),
                    static_cast<GXIndTexMtxID>(matrix_sel));
}
PPC_NATIVE_OVERRIDE_VOID(80156BA4, GXSetTevIndWarpNative,
                         (uint32_t stage, uint32_t ind_stage, uint32_t signed_offsets, uint32_t replace_mode,
                          uint32_t matrix_sel),
                         (stage, ind_stage, signed_offsets, replace_mode, matrix_sel));

void GXSetTevIndTileNative(uint32_t stage, uint32_t ind_stage, uint32_t tile_size_s, uint32_t tile_size_t,
                           uint32_t tile_spacing_s, uint32_t tile_spacing_t, uint32_t format, uint32_t matrix_sel,
                           uint32_t bias_sel, uint32_t alpha_sel) {
    gx_draw::finish_primitive();
    GXSetTevIndTile(static_cast<GXTevStageID>(stage), static_cast<GXIndTexStageID>(ind_stage),
                    static_cast<u16>(tile_size_s), static_cast<u16>(tile_size_t), static_cast<u16>(tile_spacing_s),
                    static_cast<u16>(tile_spacing_t), static_cast<GXIndTexFormat>(format),
                    static_cast<GXIndTexMtxID>(matrix_sel), static_cast<GXIndTexBiasSel>(bias_sel),
                    static_cast<GXIndTexAlphaSel>(alpha_sel));
}
PPC_NATIVE_OVERRIDE_VOID(80156C08, GXSetTevIndTileNative,
                         (uint32_t stage, uint32_t ind_stage, uint32_t tile_size_s, uint32_t tile_size_t,
                          uint32_t tile_spacing_s, uint32_t tile_spacing_t, uint32_t format, uint32_t matrix_sel,
                          uint32_t bias_sel, uint32_t alpha_sel),
                         (stage, ind_stage, tile_size_s, tile_size_t, tile_spacing_s, tile_spacing_t, format,
                          matrix_sel, bias_sel, alpha_sel));

// GXSetIndTexMtx(GXIndTexMtxID id, f32 offset[2][3], s8 scale_exp)
void GXSetIndTexMtxNative(uint32_t matrix_id, uint32_t offset_address, uint32_t scale_exp) {
    gx_draw::finish_primitive();
    const auto values = guest_values::read_floats<6>(offset_address);
    f32 offset[2][3] = {{values[0], values[1], values[2]}, {values[3], values[4], values[5]}};
    GXSetIndTexMtx(static_cast<GXIndTexMtxID>(matrix_id), offset, static_cast<s8>(scale_exp));
}
PPC_NATIVE_OVERRIDE_VOID(80156790, GXSetIndTexMtxNative,
                         (uint32_t matrix_id, uint32_t offset_address, uint32_t scale_exp),
                         (matrix_id, offset_address, scale_exp));

void GXSetIndTexCoordScaleNative(uint32_t ind_stage, uint32_t scale_s, uint32_t scale_t) {
    gx_draw::finish_primitive();
    GXSetIndTexCoordScale(static_cast<GXIndTexStageID>(ind_stage), static_cast<GXIndTexScale>(scale_s),
                          static_cast<GXIndTexScale>(scale_t));
}
PPC_NATIVE_OVERRIDE_VOID(80156908, GXSetIndTexCoordScaleNative,
                         (uint32_t ind_stage, uint32_t scale_s, uint32_t scale_t), (ind_stage, scale_s, scale_t));

void GXSetIndTexOrderNative(uint32_t ind_stage, uint32_t tex_coord, uint32_t tex_map) {
    gx_draw::finish_primitive();
    GXSetIndTexOrder(static_cast<GXIndTexStageID>(ind_stage), static_cast<GXTexCoordID>(tex_coord),
                     static_cast<GXTexMapID>(tex_map));
}
PPC_NATIVE_OVERRIDE_VOID(80156A4C, GXSetIndTexOrderNative, (uint32_t ind_stage, uint32_t tex_coord, uint32_t tex_map),
                         (ind_stage, tex_coord, tex_map));

void GXSetNumIndStagesNative(uint32_t count) {
    gx_draw::finish_primitive();
    GXSetNumIndStages(static_cast<u8>(count));
}
PPC_NATIVE_OVERRIDE_VOID(80156B38, GXSetNumIndStagesNative, (uint32_t count), (count));

// ---- Pixel engine and rasterizer ----

void GXSetZTextureNative(uint32_t operation, uint32_t format, uint32_t bias) {
    gx_draw::finish_primitive();
    GXSetZTexture(static_cast<GXZTexOp>(operation), static_cast<GXTexFmt>(format), bias);
}
PPC_NATIVE_OVERRIDE_VOID(80157320, GXSetZTextureNative, (uint32_t operation, uint32_t format, uint32_t bias),
                         (operation, format, bias));

void GXSetDitherNative(uint32_t dither) {
    gx_draw::finish_primitive();
    GXSetDither(static_cast<GXBool>(dither));
}
PPC_NATIVE_OVERRIDE_VOID(80157AA0, GXSetDitherNative, (uint32_t dither), (dither));

void GXSetDstAlphaNative(uint32_t enable, uint32_t alpha) {
    gx_draw::finish_primitive();
    GXSetDstAlpha(static_cast<GXBool>(enable), static_cast<u8>(alpha));
}
PPC_NATIVE_OVERRIDE_VOID(80157ACC, GXSetDstAlphaNative, (uint32_t enable, uint32_t alpha), (enable, alpha));

void GXSetCoPlanarNative(uint32_t enable) {
    gx_draw::finish_primitive();
    GXSetCoPlanar(static_cast<GXBool>(enable));
}
PPC_NATIVE_OVERRIDE_VOID(80154290, GXSetCoPlanarNative, (uint32_t enable), (enable));

void GXSetLineWidthNative(uint32_t width, uint32_t tex_offsets) {
    gx_draw::finish_primitive();
    GXSetLineWidth(static_cast<u8>(width), static_cast<GXTexOffset>(tex_offsets));
}
PPC_NATIVE_OVERRIDE_VOID(80154184, GXSetLineWidthNative, (uint32_t width, uint32_t tex_offsets),
                         (width, tex_offsets));

void GXSetScissorBoxOffsetNative(int32_t x_offset, int32_t y_offset) {
    gx_draw::finish_primitive();
    GXSetScissorBoxOffset(x_offset, y_offset);
}
PPC_NATIVE_OVERRIDE_VOID(80158404, GXSetScissorBoxOffsetNative, (int32_t x_offset, int32_t y_offset),
                         (x_offset, y_offset));

void GXSetFieldMaskNative(uint32_t odd_mask, uint32_t even_mask) {
    gx_draw::finish_primitive();
    GXSetFieldMask(static_cast<GXBool>(odd_mask), static_cast<GXBool>(even_mask));
}
PPC_NATIVE_OVERRIDE_VOID(80157B08, GXSetFieldMaskNative, (uint32_t odd_mask, uint32_t even_mask),
                         (odd_mask, even_mask));

void GXSetFieldModeNative(uint32_t field_mode, uint32_t half_aspect_ratio) {
    gx_draw::finish_primitive();
    GXSetFieldMode(static_cast<GXBool>(field_mode), static_cast<GXBool>(half_aspect_ratio));
}
PPC_NATIVE_OVERRIDE_VOID(80157B40, GXSetFieldModeNative, (uint32_t field_mode, uint32_t half_aspect_ratio),
                         (field_mode, half_aspect_ratio));

// ---- Transform: matrix index, and the state the game reads back ----

void GXSetCurrentMtxNative(uint32_t id) {
    gx_draw::finish_primitive();
    GXSetCurrentMtx(id);
    widescreen::note_current_matrix(id);
}
PPC_NATIVE_OVERRIDE_VOID(80158150, GXSetCurrentMtxNative, (uint32_t id), (id));

// GXSetProjectionv(const f32* p): the projection type (as a float) and six entries.
void GXSetProjectionvNative(uint32_t values_address) {
    gx_draw::finish_primitive();
    const auto values = guest_values::read_floats<7>(values_address);
    widescreen::set_projection_numbers(values.data());
}
PPC_NATIVE_OVERRIDE_VOID(80157FDC, GXSetProjectionvNative, (uint32_t values_address), (values_address));

void GXGetProjectionvNative(uint32_t values_address) {
    std::array<f32, 7> values{};
    if (widescreen::has_projection()) {
        widescreen::game_projection_numbers(values.data());
    } else {
        GXGetProjectionv(values.data());
    }
    for (size_t i = 0; i < values.size(); ++i) {
        guest_values::write_float(values_address + static_cast<uint32_t>(i) * 4, values[i]);
    }
}
PPC_NATIVE_OVERRIDE_VOID(80158068, GXGetProjectionvNative, (uint32_t values_address), (values_address));

void GXGetViewportvNative(uint32_t values_address) {
    std::array<f32, 6> values{};
    GXGetViewportv(values.data());
    for (size_t i = 0; i < values.size(); ++i) {
        guest_values::write_float(values_address + static_cast<uint32_t>(i) * 4, values[i]);
    }
}
PPC_NATIVE_OVERRIDE_VOID(80158368, GXGetViewportvNative, (uint32_t values_address), (values_address));

// ---- Texture coordinates, copies, and waiting for the GPU ----

void GXSetTexCoordScaleManuallyNative(uint32_t coordinate, uint32_t enable, uint32_t scale_s, uint32_t scale_t) {
    gx_draw::finish_primitive();
    GXSetTexCoordScaleManually(static_cast<GXTexCoordID>(coordinate), static_cast<GXBool>(enable),
                               static_cast<u16>(scale_s), static_cast<u16>(scale_t));
}
PPC_NATIVE_OVERRIDE_VOID(80156138, GXSetTexCoordScaleManuallyNative,
                         (uint32_t coordinate, uint32_t enable, uint32_t scale_s, uint32_t scale_t),
                         (coordinate, enable, scale_s, scale_t));

void GXEnableTexOffsetsNative(uint32_t coordinate, uint32_t line_enable, uint32_t point_enable) {
    gx_draw::finish_primitive();
    GXEnableTexOffsets(static_cast<GXTexCoordID>(coordinate), static_cast<GXBool>(line_enable),
                       static_cast<GXBool>(point_enable));
}
PPC_NATIVE_OVERRIDE_VOID(80154204, GXEnableTexOffsetsNative,
                         (uint32_t coordinate, uint32_t line_enable, uint32_t point_enable),
                         (coordinate, line_enable, point_enable));

void GXSetCopyClampNative(uint32_t clamp) {
    gx_draw::finish_primitive();
    GXSetCopyClamp(static_cast<GXFBClamp>(clamp));
}
PPC_NATIVE_OVERRIDE_VOID(801546AC, GXSetCopyClampNative, (uint32_t clamp), (clamp));

// GXSetDrawDone and GXWaitDrawDone: the two halves of GXDrawDone. The SDK's would wait for
// the GPU's finish interrupt; aurora's GXDrawDone does the whole wait.
void GXSetDrawDoneNative() { gx_draw::finish_primitive(); }
PPC_NATIVE_OVERRIDE_VOID(80153AFC, GXSetDrawDoneNative, (), ());

void GXWaitDrawDoneNative() { GXDrawDone(); }
PPC_NATIVE_OVERRIDE_VOID(80153B94, GXWaitDrawDoneNative, (), ());

}  // namespace
