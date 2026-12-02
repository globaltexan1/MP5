// A sampling profiler for performance work (MP5_PROFILE=<seconds>); see profiler_windows.cpp.
#pragma once

namespace profiler {

// Starts the sampler in the background when MP5_PROFILE is set; does nothing otherwise.
void start_if_requested();

}  // namespace profiler
