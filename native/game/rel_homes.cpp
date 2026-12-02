// The game side of the build (docs/RELEASE_PLAN.md): the REL table written from the player's disc.
#include "os/rel_homes.h"

namespace rel_homes {
namespace {
#define MP5_REL(name, fingerprint, home, span, bss, count, ...) {name, fingerprint, home, span, bss, count, __VA_ARGS__},
constexpr RelHome REL_HOMES[] = {
#include "rel_homes.inc"
};
#undef MP5_REL
}  // namespace

const RelHome* const TABLE = REL_HOMES;
const size_t COUNT = sizeof(REL_HOMES) / sizeof(REL_HOMES[0]);
const uint32_t END = MP5_REL_HOMES_END;

}  // namespace rel_homes
extern "C" const bool MP5_GAME_LINKED = true;
