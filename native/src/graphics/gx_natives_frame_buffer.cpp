// The GX functions that copy the picture out of the GPU (to the screen, or to a texture),
// replaced by aurora's. Copying to the screen (GXCopyDisp) is where a frame ends, so it
// also hands the frame to aurora_host. Addresses from config/G4AEE9/symbols.txt.
//
// Las funciones de GX que copian la imagen fuera de la GPU (a la pantalla o a una
// textura), reemplazadas por las de aurora. Copiar a la pantalla (GXCopyDisp) es donde
// termina un cuadro, así que también le pasa el cuadro a aurora_host.

#include "graphics/aurora_host.h"
#include "graphics/guest_values.h"
#include "graphics/gx_draw.h"
#include "graphics/widescreen.h"
#include "native_functions.h"
#include "settings.h"

#include <dolphin/gx.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace {

constexpr int SAMPLE_POINTS = 12;  // GXSetCopyFilter: u8 sample_pattern[12][2]
constexpr int VERTICAL_TAPS = 7;   // GXSetCopyFilter: u8 vfilter[7]

// GXSetDispCopySrc(u16 left, u16 top, u16 width, u16 height)
void GXSetDispCopySrcNative(uint32_t left, uint32_t top, uint32_t width, uint32_t height) {
    gx_draw::finish_primitive();
    GXSetDispCopySrc(static_cast<u16>(left), static_cast<u16>(top), static_cast<u16>(width), static_cast<u16>(height));
}
PPC_NATIVE_OVERRIDE_VOID(8015442C, GXSetDispCopySrcNative,
                         (uint32_t left, uint32_t top, uint32_t width, uint32_t height), (left, top, width, height));

// GXSetTexCopySrc(u16 left, u16 top, u16 width, u16 height)
void GXSetTexCopySrcNative(uint32_t left, uint32_t top, uint32_t width, uint32_t height) {
    gx_draw::finish_primitive();
    int copy_left = static_cast<int16_t>(left);  // u16 in the game's call; a portrait near the edge can be negative
    int copy_width = static_cast<int>(width);
    widescreen::note_copy_source(copy_width);
    widescreen::map_copy_source(copy_left, copy_width);
    GXSetTexCopySrc(static_cast<u16>(std::max(copy_left, 0)), static_cast<u16>(top), static_cast<u16>(copy_width),
                    static_cast<u16>(height));
}
PPC_NATIVE_OVERRIDE_VOID(801544A8, GXSetTexCopySrcNative,
                         (uint32_t left, uint32_t top, uint32_t width, uint32_t height), (left, top, width, height));

// GXSetDispCopyDst(u16 width, u16 height)
void GXSetDispCopyDstNative(uint32_t width, uint32_t height) {
    gx_draw::finish_primitive();
    GXSetDispCopyDst(static_cast<u16>(width), static_cast<u16>(height));
}
PPC_NATIVE_OVERRIDE_VOID(80154524, GXSetDispCopyDstNative, (uint32_t width, uint32_t height), (width, height));

// GXSetTexCopyDst(u16 width, u16 height, GXTexFmt format, GXBool mipmap)
void GXSetTexCopyDstNative(uint32_t width, uint32_t height, uint32_t format, uint32_t mipmap) {
    gx_draw::finish_primitive();
    GXSetTexCopyDst(static_cast<u16>(width), static_cast<u16>(height), static_cast<GXTexFmt>(format),
                    static_cast<GXBool>(mipmap));
}
PPC_NATIVE_OVERRIDE_VOID(80154558, GXSetTexCopyDstNative,
                         (uint32_t width, uint32_t height, uint32_t format, uint32_t mipmap),
                         (width, height, format, mipmap));

// GXSetDispCopyYScale(f32 scale): returns the number of lines of the copy.
uint32_t GXSetDispCopyYScaleNative(float scale) {
    gx_draw::finish_primitive();
    return GXSetDispCopyYScale(scale);
}
PPC_NATIVE_OVERRIDE(8015493C, GXSetDispCopyYScaleNative, uint32_t, (float scale), (scale));

// GXSetCopyClear(GXColor color, u32 depth)
void GXSetCopyClearNative(uint32_t color_address, uint32_t depth) {
    gx_draw::finish_primitive();
    GXSetCopyClear(guest_values::read_color(color_address), depth);
}
PPC_NATIVE_OVERRIDE_VOID(80154A08, GXSetCopyClearNative, (uint32_t color_address, uint32_t depth),
                         (color_address, depth));

// The game's copy filter, kept so the "Sharp picture" setting can switch it live. MP5's NTSC
// interlaced mode sets a deflicker filter (each line = 1/4 above + 1/2 itself + 1/4 below):
// made for CRT TVs, it smears every copy vertically, and at a PC's resolution aurora stretches
// it over several pixel rows. With Sharp picture on, copies go out unfiltered (the SDK's
// neutral taps), as Dolphin's "Disable copy filter" does.
struct CopyFilter {
    bool antialias = false;
    bool vertical_filter = false;
    u8 pattern[SAMPLE_POINTS][2]{};
    u8 taps[VERTICAL_TAPS]{};
};
CopyFilter g_copy_filter;
bool g_copy_filter_set = false;

void apply_copy_filter() {
    g_copy_filter_set = true;
    const bool filter = g_copy_filter.vertical_filter && !settings::current().sharp_picture;
    GXSetCopyFilter(static_cast<GXBool>(g_copy_filter.antialias), g_copy_filter.pattern, static_cast<GXBool>(filter),
                    g_copy_filter.taps);
}

// GXSetCopyFilter(GXBool antialias, u8 sample_pattern[12][2], GXBool vertical_filter,
// u8 vertical_taps[7])
void GXSetCopyFilterNative(uint32_t antialias, uint32_t pattern_address, uint32_t vertical_filter,
                           uint32_t taps_address) {
    gx_draw::finish_primitive();
    u8 pattern[SAMPLE_POINTS][2]{};
    u8 taps[VERTICAL_TAPS]{};
    for (int point = 0; point < SAMPLE_POINTS && pattern_address != 0; ++point) {
        pattern[point][0] = guest_memory::read8(pattern_address + static_cast<uint32_t>(point) * 2u);
        pattern[point][1] = guest_memory::read8(pattern_address + static_cast<uint32_t>(point) * 2u + 1u);
    }
    for (int tap = 0; tap < VERTICAL_TAPS && taps_address != 0; ++tap) {
        taps[tap] = guest_memory::read8(taps_address + static_cast<uint32_t>(tap));
    }
    g_copy_filter = {antialias != 0, vertical_filter != 0};
    std::memcpy(g_copy_filter.pattern, pattern, sizeof pattern);
    std::memcpy(g_copy_filter.taps, taps, sizeof taps);
    apply_copy_filter();
}
PPC_NATIVE_OVERRIDE_VOID(80154A80, GXSetCopyFilterNative,
                         (uint32_t antialias, uint32_t pattern_address, uint32_t vertical_filter,
                          uint32_t taps_address),
                         (antialias, pattern_address, vertical_filter, taps_address));

// GXSetDispCopyGamma(GXGamma gamma)
void GXSetDispCopyGammaNative(uint32_t gamma) {
    gx_draw::finish_primitive();
    GXSetDispCopyGamma(static_cast<GXGamma>(gamma));
}
PPC_NATIVE_OVERRIDE_VOID(80154C88, GXSetDispCopyGammaNative, (uint32_t gamma), (gamma));

// GXCopyDisp(void* destination, GXBool clear): the finished picture goes to the external
// frame buffer that the video interface shows. On the PC aurora keeps it as a texture
// and shows it when the frame ends, which is now.
void GXCopyDispNative(uint32_t destination_address, uint32_t clear) {
    gx_draw::finish_primitive();
    GXCopyDisp(const_cast<void*>(guest_values::host_data(destination_address, 1)), static_cast<GXBool>(clear));
    aurora_host::present_frame();
}
PPC_NATIVE_OVERRIDE_VOID(80154C9C, GXCopyDispNative, (uint32_t destination_address, uint32_t clear),
                         (destination_address, clear));

// GXCopyTex(void* destination, GXBool clear): the picture becomes a texture at that
// address, which the game later reads with GXInitTexObj; aurora matches the two by the
// address.
void GXCopyTexNative(uint32_t destination_address, uint32_t clear) {
    gx_draw::finish_primitive();
    GXCopyTex(const_cast<void*>(guest_values::host_data(destination_address, 1)), static_cast<GXBool>(clear));
    widescreen::note_copy_destination(destination_address);
}
PPC_NATIVE_OVERRIDE_VOID(80154E04, GXCopyTexNative, (uint32_t destination_address, uint32_t clear),
                         (destination_address, clear));

}  // namespace

namespace gx_copy_filter {
// The PC Settings menu changed "Sharp picture": send the game's filter again, from the game's
// thread (the menu runs there, between frames).
void reapply() {
    if (g_copy_filter_set) apply_copy_filter();
}
}  // namespace gx_copy_filter
