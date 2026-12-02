// Widescreen: the game's picture on a 16:9 screen without stretching anything.
//
// Pantalla ancha: la imagen del juego en 16:9 sin estirar nada.
//
// aurora draws into a 16:9 framebuffer (AURORA_VIEWPORT_16_9), mapping the game's 640-wide
// screen across it: on its own that stretches everything by 4/3. Every projection of the screen
// is narrowed by 3/4 around the centre of its viewport to make up for it:
// - 3D (perspective): keeps its shape and shows more of the world at the sides.
// - 2D (orthographic: menus, text, the HUD, movies): keeps its shape, in the middle 4:3 of the
//   screen; a screen that is only 2D stays 4:3 with bars at the sides.
// Square viewports are pictures the game draws for itself (shadow and reflection maps, copied to
// textures): they are left alone, and the copy undoes aurora's stretch.
// GXProject (2D marks over 3D points) needs nothing: both layers narrow by the same amount.
#pragma once

namespace widescreen {

// On or off; takes effect at the game's next projection (the PC Settings menu, main.cpp).
void set_enabled(bool enabled);
bool enabled();

// In 16:9, whether the board's player panels go to the screen's corners (or stay in the 4:3 middle).
void set_hud_at_edges(bool at_edges);

// Once a frame (aurora_host.cpp, game thread): scenery that only covers the 4:3 screen made
// bigger in 16:9, evenly (no stretch). The title screen's backdrop is an octagon that just fills
// 4:3 and leaves black corners at 16:9.
void update_scene();

// Full-screen 2D layers (a menu's dimming of the scene behind it): a primitive drawn while the
// game's projection covers the whole screen (2D, or 3D like the depth-clearing quads) and
// carries no texture, or only a tiny one (a flat fill), is drawn without the narrowing, so it
// covers the 16:9 screen as it covered the 4:3 one. A plain colour has no shape to stretch;
// full-screen pictures keep 4:3.
// From the GX natives: the position matrices the game loads and the one it draws with.
void note_position_matrix(unsigned slot, const float matrix[12]);
void note_current_matrix(unsigned id);
// From GXLoadTexObj: the size and guest image address of the texture in each map (GX_TEXMAP0..7).
void note_texture(unsigned map, unsigned width, unsigned height, unsigned image_address);
// From GXSetTexCopySrc / GXCopyTex: copies of the whole screen hold the whole 16:9 picture, so a
// picture drawn from one over the screen (Ice Hockey's setup backdrop, wipes) is drawn full width.
void note_copy_source(int width);
void note_copy_destination(unsigned image_address);
// From gx_draw.cpp, around one immediate primitive: true if it is such a layer, and then the
// projection was switched for it; end_full_screen_layer() puts the narrowing back.
bool begin_full_screen_layer(unsigned vertex_format, const unsigned char* vertices, unsigned vertex_count);
void end_full_screen_layer();

// Called by aurora_host.cpp once aurora runs (and by set_enabled): aurora's framebuffer policy.
void apply_to_aurora();

// From the GX natives: the viewport the game draws to, and each projection it sets (row-major
// 4x4, GX type 0 perspective / 1 orthographic). set_projection sends it to aurora, adjusted.
void set_viewport(float left, float width, float height);
// GXSetTexCopySrc's rectangle as aurora should get it. A copy of part of the screen (the rules
// screen's and file select's portraits, Party Mode's mirrors) is placed where the game's own,
// 4:3 projection puts a 3D point, but the picture there was drawn narrowed by 3/4 around the
// viewport's centre: the rectangle is narrowed the same way, so it holds the same part of the
// picture, square. Whole-screen copies (wipes, pause, water) and copies of a square viewport
// (shadow and reflection maps) are left as they are.
void map_copy_source(int& left, int& width);
void set_projection(const float matrix[16], int type);
// GXSetProjectionv's seven numbers (type, then entries 00, 02/03, 11, 12/13, 22, 23).
void set_projection_numbers(const float numbers[7]);
// The game's own projection, unadjusted, as GXGetProjectionv gives it (the game builds its
// screen positions from it, and those are drawn in 2D, which is narrowed too).
void game_projection_numbers(float numbers[7]);
bool has_projection();

}  // namespace widescreen
