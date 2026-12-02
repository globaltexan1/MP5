// Which build of the game this is, the same on every PC that runs the same release: online play
// only lets players with the same id play together.
//
// It is a hash of the program's code and data as they are in the exe file (.text, .rdata, .data,
// .pdata, .tls) and the version, never the link time: every player builds their own exe from the
// release kit, so link times differ while the code is byte-identical (memory
// kit-exe-must-match-dev-exe; the dev build matches too).
#pragma once

#include <cstdint>

namespace build_id {

// Computed once (reads ~120 MB of the exe, usually from the file cache), then cached.
uint64_t get();

}  // namespace build_id
