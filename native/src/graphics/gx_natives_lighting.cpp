// The GX functions of lighting and color channels, replaced by aurora's. Addresses from
// config/G4AEE9/symbols.txt.
//
// Las funciones de GX de iluminación y canales de color, reemplazadas por las de aurora.
//
// A light is a GXLightObj that the game keeps in its memory, usually a local on its stack.
// The SDK's GXInitLight* functions (translated, as on the console) fill it in the game's
// layout, and GXLoadLightObjImm reads it from there into aurora. MP5 leaves fields unset
// for some lights (a directional light never sets its angle terms), and on the console
// those are whatever the stack held: reading the game's own memory keeps that behaviour.
// (A host copy per address kept other leftovers: a specular light's terms carried into the
// next directional light, which then lit nothing: dark characters, grey eyes.)

#include "graphics/guest_values.h"
#include "graphics/gx_draw.h"
#include "guest_memory.h"
#include "native_functions.h"

#include <dolphin/gx.h>

namespace {

// The SDK's GXLightObj (__GXLightObjInt), big-endian.
constexpr uint32_t LIGHT_COLOR = 0x0C;          // GXColor
constexpr uint32_t LIGHT_ANGLE_TERMS = 0x10;    // a0, a1, a2
constexpr uint32_t LIGHT_DISTANCE_TERMS = 0x1C; // k0, k1, k2
constexpr uint32_t LIGHT_POSITION = 0x28;       // x, y, z
constexpr uint32_t LIGHT_DIRECTION = 0x34;      // stored negated, as GXInitLightDir leaves it

// GXLoadLightObjImm(GXLightObj* light, GXLightID slot)
void GXLoadLightObjImmNative(uint32_t light_address, uint32_t slot) {
    gx_draw::finish_primitive();
    const auto a = guest_values::read_floats<3>(light_address + LIGHT_ANGLE_TERMS);
    const auto k = guest_values::read_floats<3>(light_address + LIGHT_DISTANCE_TERMS);
    const auto position = guest_values::read_floats<3>(light_address + LIGHT_POSITION);
    const auto direction = guest_values::read_floats<3>(light_address + LIGHT_DIRECTION);
    GXLightObj light{};
    GXInitLightColor(&light, guest_values::read_color(light_address + LIGHT_COLOR));
    GXInitLightAttn(&light, a[0], a[1], a[2], k[0], k[1], k[2]);
    GXInitLightPos(&light, position[0], position[1], position[2]);
    GXInitLightDir(&light, -direction[0], -direction[1], -direction[2]);  // it negates them back
    GXLoadLightObjImm(&light, static_cast<GXLightID>(slot));
}
PPC_NATIVE_OVERRIDE_VOID(80155370, GXLoadLightObjImmNative, (uint32_t light_address, uint32_t slot),
                         (light_address, slot));

// GXSetChanAmbColor(GXChannelID channel, GXColor color)
void GXSetChanAmbColorNative(uint32_t channel, uint32_t color_address) {
    gx_draw::finish_primitive();
    GXSetChanAmbColor(static_cast<GXChannelID>(channel), guest_values::read_color(color_address));
}
PPC_NATIVE_OVERRIDE_VOID(801553EC, GXSetChanAmbColorNative, (uint32_t channel, uint32_t color_address),
                         (channel, color_address));

// GXSetChanMatColor(GXChannelID channel, GXColor color)
void GXSetChanMatColorNative(uint32_t channel, uint32_t color_address) {
    gx_draw::finish_primitive();
    GXSetChanMatColor(static_cast<GXChannelID>(channel), guest_values::read_color(color_address));
}
PPC_NATIVE_OVERRIDE_VOID(801554DC, GXSetChanMatColorNative, (uint32_t channel, uint32_t color_address),
                         (channel, color_address));

// GXSetNumChans(u8 count)
void GXSetNumChansNative(uint32_t count) {
    gx_draw::finish_primitive();
    GXSetNumChans(static_cast<u8>(count));
}
PPC_NATIVE_OVERRIDE_VOID(801555CC, GXSetNumChansNative, (uint32_t count), (count));

// GXSetChanCtrl(GXChannelID channel, GXBool enable, GXColorSrc ambient_source,
// GXColorSrc material_source, u32 lights, GXDiffuseFn diffuse, GXAttnFn attenuation)
void GXSetChanCtrlNative(uint32_t channel, uint32_t enable, uint32_t ambient_source, uint32_t material_source,
                         uint32_t lights, uint32_t diffuse, uint32_t attenuation) {
    gx_draw::finish_primitive();
    GXSetChanCtrl(static_cast<GXChannelID>(channel), static_cast<GXBool>(enable),
                  static_cast<GXColorSrc>(ambient_source), static_cast<GXColorSrc>(material_source), lights,
                  static_cast<GXDiffuseFn>(diffuse), static_cast<GXAttnFn>(attenuation));
}
PPC_NATIVE_OVERRIDE_VOID(80155608, GXSetChanCtrlNative,
                         (uint32_t channel, uint32_t enable, uint32_t ambient_source, uint32_t material_source,
                          uint32_t lights, uint32_t diffuse, uint32_t attenuation),
                         (channel, enable, ambient_source, material_source, lights, diffuse, attenuation));

}  // namespace
