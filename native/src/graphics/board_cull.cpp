// MBCameraCullCheck (board/camera.c), native: whether a point on the board (a space, a capsule on
// it) is in front of the board camera, so it is drawn.
//
// MBCameraCullCheck nativo: si un punto del tablero está delante de la cámara.
//
// The game keeps a point when the angle between the camera's direction and the point is at most
// the camera's (vertical) field of view: a cone that holds the 4:3 picture's corners with a few
// degrees to spare. In 16:9 the picture's corners are further out, and spaces near the sides
// blinked in and out as the camera moved (placing an item, scrolling the map). In 16:9 the cone
// grows by how much further the corners are; everything else is the decomp's test.

#include "graphics/widescreen.h"
#include "guest_memory.h"
#include "native_functions.h"
#include "runtime_log.h"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace {

constexpr uint32_t CAMERA_WORK = 0x8024C190u;  // MBCAMERA cameraWork
constexpr uint32_t CAMERA_FOV = 0x04, CAMERA_ASPECT = 0x10, CAMERA_POS = 0x2C, CAMERA_TARGET = 0x44;
constexpr float FAR_LIMIT = 25000.0f;
constexpr double DEGREES = 3.14159265358979323846 / 180.0;
constexpr double WIDESCREEN_SIDES = (16.0 / 9.0) / (4.0 / 3.0);

float f32(uint32_t address) { return std::bit_cast<float>(guest_memory::read32(address)); }

struct Vec3 {
    double x, y, z;
};
Vec3 read_vec(uint32_t address) { return {f32(address), f32(address + 4), f32(address + 8)}; }
Vec3 sub(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
double length(const Vec3& v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }
Vec3 normal(const Vec3& v) {
    const double l = length(v);
    return l > 0 ? Vec3{v.x / l, v.y / l, v.z / l} : v;
}

// The angle from the centre of the picture to its corner, for a vertical field of view and aspect.
double corner_degrees(double fov, double aspect) {
    return std::atan(std::tan(fov * 0.5 * DEGREES) * std::sqrt(1.0 + aspect * aspect)) / DEGREES;
}

// BOOL MBCameraCullCheck(HuVecF* pos, float radius)
uint32_t MBCameraCullCheckNative(uint32_t pos_address, float radius) {
    const uint32_t camera = CAMERA_WORK;
    if ((guest_memory::read8(camera) & 0x80u) == 0) return 0;  // dispOn
    const Vec3 eye = read_vec(camera + CAMERA_POS);
    const Vec3 dir = normal(sub(read_vec(camera + CAMERA_TARGET), eye));
    const Vec3 to_point = sub(read_vec(pos_address), eye);
    if (FAR_LIMIT < length(to_point) - radius * 2.0) return 0;
    const Vec3 to_point_dir = normal(to_point);
    const double dot = std::abs(dir.x * to_point_dir.x + dir.y * to_point_dir.y + dir.z * to_point_dir.z);
    double limit = f32(camera + CAMERA_FOV);
    if (widescreen::enabled()) {
        const double aspect = f32(camera + CAMERA_ASPECT);
        limit += corner_degrees(limit, aspect * WIDESCREEN_SIDES) - corner_degrees(limit, aspect);
    }
    const bool shown = dot >= std::cos(limit * DEGREES);
    // MP5_BOARD_CULL_STATS=1: counts points drawn only thanks to the 16:9 cone (testing).
    static const bool stats = std::getenv("MP5_BOARD_CULL_STATS") != nullptr;
    if (stats) {
        static unsigned checked = 0, rescued = 0;
        ++checked;
        if (shown && dot < std::cos(f32(camera + CAMERA_FOV) * DEGREES)) ++rescued;
        if (checked % 20000 == 0) runtime_log::info("boardcull", "checked %u, drawn only by the 16:9 cone %u", checked, rescued);
    }
    return shown ? 1 : 0;
}
PPC_NATIVE_OVERRIDE(80092C7C, MBCameraCullCheckNative, uint32_t, (uint32_t pos_address, float radius),
                    (pos_address, radius));

}  // namespace
