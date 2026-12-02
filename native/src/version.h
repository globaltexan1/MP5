#pragma once
// This build's version and where its updates come from (docs/RELEASE_PLAN.md, "Updates").

namespace version {

// Compared with the newest GitHub release's tag ("v0.2.0" or "0.2.0"): major.minor.patch.
inline constexpr const char* TEXT = "0.1.1";

// "owner/name" of the GitHub repository whose releases are the updates (the newest release's
// first .zip). MP5_UPDATE_REPO overrides it, and MP5_UPDATE_PRETEND_VERSION the version this
// build compares with (testing an update against the real release).
inline constexpr const char* REPOSITORY = "globaltexan1/MP5";

}  // namespace version
