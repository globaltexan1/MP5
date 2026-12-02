// ObjCullCheck (hsfdraw.c), native: whether a model's mesh is in view, so it is drawn.
//
// ObjCullCheck nativo: si la malla de un modelo está a la vista.
//
// The game tests each mesh's bounding sphere against the camera's view with the camera's own
// aspect ratio (4:3). In 16:9 (widescreen.h) the picture shows a third more at the sides, and
// meshes there were dropped: characters and scenery vanished at the left and right edges. Here
// the sides of the view are widened by 4/3 when widescreen is on; everything else is the game's
// test as the decomp has it (the shadow camera is square and stays as it is).

#include "graphics/guest_values.h"
#include "graphics/widescreen.h"
#include "guest_memory.h"
#include "native_functions.h"
#include "runtime_log.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>

namespace {

constexpr uint32_t SCALE_BUF = 0x801FD9D0;        // HuVecF scaleBuf[96] (hsfdraw.c)
constexpr uint32_t MTX_IDX = 0x80288790;          // s16 MTXIdx
constexpr uint32_t HU3D_CAMERA = 0x80224AF0;      // HU3DCAMERA Hu3DCamera[16]
constexpr uint32_t HU3D_CAMERA_SIZE = 0x58;       // fov +0, near +4, far +8, aspect +0xC
constexpr uint32_t HU3D_CAMERA_NO = 0x802887BA;   // s16 Hu3DCameraNo
constexpr uint32_t HU3D_SHADOW = 0x802887C0;      // HU3DSHADOW* (fov +0xC, near +0x10, far +0x14)
constexpr uint32_t SHADOW_MODEL_DRAW = 0x802887C4;  // BOOL shadowModelDrawF
constexpr uint32_t MESH_MIN = 0x64;               // HSFOBJECT: mesh.mesh.min, then max (+0x70)
constexpr uint32_t MESH_MAX = 0x70;
constexpr float WIDESCREEN_SIDES = (16.f / 9.f) / (4.f / 3.f);

// Testing: MP5_WS_CULL_43_FLAG=<file> keeps the game's 4:3 test while that file exists (checked
// every few thousand calls), to compare both in one run.
bool keep_43() {
    static const char* flag = std::getenv("MP5_WS_CULL_43_FLAG");
    if (flag == nullptr) return false;
    static unsigned calls = 0;
    static bool keep = false;
    if (calls++ % 4096 == 0) keep = std::filesystem::exists(flag);
    return keep;
}

float read_float(uint32_t address) { return std::bit_cast<float>(guest_memory::read32(address)); }

double degrees_tangent(float degrees) {
    const double radians = degrees * 0.5 * 3.14159265358979323846 / 180.0;
    return std::sin(radians) / std::cos(radians);
}

// BOOL ObjCullCheck(HSFDATA* hsf, HSFOBJECT* objPtr, Mtx mtx)
uint32_t ObjCullCheckNative(uint32_t hsf, uint32_t object, uint32_t matrix_address) {
    (void)hsf;
    float fov, near_z, far_z, aspect;
    const bool shadow = guest_memory::read32(SHADOW_MODEL_DRAW) != 0;
    if (!shadow) {
        const int camera_no = static_cast<int16_t>(guest_memory::read16(HU3D_CAMERA_NO));
        const uint32_t camera = HU3D_CAMERA + static_cast<uint32_t>(camera_no) * HU3D_CAMERA_SIZE;
        fov = read_float(camera);
        near_z = read_float(camera + 4);
        far_z = read_float(camera + 8);
        aspect = read_float(camera + 0xC);
        if (widescreen::enabled() && !keep_43()) aspect *= WIDESCREEN_SIDES;
    } else {
        const uint32_t shadow_data = guest_memory::read32(HU3D_SHADOW);
        fov = read_float(shadow_data + 0xC);
        near_z = read_float(shadow_data + 0x10);
        far_z = read_float(shadow_data + 0x14);
        aspect = 1.f;
    }
    const float min[3] = {read_float(object + MESH_MIN), read_float(object + MESH_MIN + 4),
                          read_float(object + MESH_MIN + 8)};
    const float max[3] = {read_float(object + MESH_MAX), read_float(object + MESH_MAX + 4),
                          read_float(object + MESH_MAX + 8)};
    const int index = static_cast<int16_t>(guest_memory::read16(MTX_IDX)) - 1;
    const uint32_t scale_entry = SCALE_BUF + static_cast<uint32_t>(index) * 12u;
    const float scale = std::max({read_float(scale_entry), read_float(scale_entry + 4), read_float(scale_entry + 8)});
    const float half[3] = {(max[0] - min[0]) * 0.5f, (max[1] - min[1]) * 0.5f, (max[2] - min[2]) * 0.5f};
    const float centre[3] = {half[0] + min[0], half[1] + min[1], half[2] + min[2]};
    // The centre through the object's matrix (row-major 3x4): MTXConcat(mtx, trans(centre)).
    const auto m = guest_values::read_floats<12>(matrix_address);
    const float x = m[0] * centre[0] + m[1] * centre[1] + m[2] * centre[2] + m[3];
    const float y = m[4] * centre[0] + m[5] * centre[1] + m[6] * centre[2] + m[7];
    const float z = -(m[8] * centre[0] + m[9] * centre[1] + m[10] * centre[2] + m[11]);
    const float radius = scale * std::sqrt(half[0] * half[0] + half[1] * half[1] + half[2] * half[2]);
    if (z + radius < near_z || z - radius > far_z) return 0;
    const float camera_h = static_cast<float>(degrees_tangent(fov) * z);
    const float camera_w = camera_h * aspect;
    const bool shown = std::abs(x) < radius + std::abs(camera_w) && std::abs(y) < radius + std::abs(camera_h);
    // Testing: MP5_WS_CULL_STATS=1 logs, every 120 frames' worth of calls, how many meshes only the
    // widened test keeps (the ones the game's 4:3 test hid at the screen's sides).
    static const bool stats = std::getenv("MP5_WS_CULL_STATS") != nullptr;
    if (stats && !shadow) {
        static unsigned checked = 0, rescued = 0;
        ++checked;
        const float old_w = camera_h * (aspect / (widescreen::enabled() ? WIDESCREEN_SIDES : 1.f));
        if (shown && !(std::abs(x) < radius + std::abs(old_w))) ++rescued;
        if (checked % 200000 == 0) {
            runtime_log::info("cull", "meshes checked %u, kept only by the 16:9 test %u", checked, rescued);
        }
    }
    return shown ? 1 : 0;
}
PPC_NATIVE_OVERRIDE(80015544, ObjCullCheckNative, uint32_t, (uint32_t hsf, uint32_t object, uint32_t matrix_address),
                    (hsf, object, matrix_address));

}  // namespace
