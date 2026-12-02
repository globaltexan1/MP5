// The game side of the build when there is no game yet (docs/RELEASE_PLAN.md): the exe that ships
// on GitHub. It runs the setup (select the disc, build the game in this folder).
#include "guest_memory.h"
#include "os/rel_homes.h"

extern "C" void InitializeDataSections() {}
extern "C" const bool MP5_GAME_LINKED = false;

namespace rel_homes {
const RelHome* const TABLE = nullptr;
const size_t COUNT = 0;
const uint32_t END = guest_memory::REL_HOMES_BASE;
}  // namespace rel_homes
