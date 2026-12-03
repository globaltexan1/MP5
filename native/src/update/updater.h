#pragma once
// Updates from GitHub (docs/RELEASE_PLAN.md, "Updates tab and automatic updates"): asks the
// repository's newest release, downloads its zip into <folder>/update/, and the game then starts
// again with --apply-update, which puts the new files in the folder (setup/setup_screen.h).
// Everything runs on a thread of its own; the menu and the game only read status().

#include <cstdint>
#include <filesystem>
#include <string>

namespace updater {

enum class State {
    NOT_SET_UP,   // no repository yet (version.h)
    IDLE,         // not checked since the game started
    CHECKING,
    UP_TO_DATE,
    AVAILABLE,    // a newer version, not downloaded (the player turned automatic updates off)
    DOWNLOADING,
    READY,        // downloaded: the game closes and updates (ready_to_apply)
    FAILED,
};

struct Status {
    State state = State::IDLE;
    std::string newest;        // the newest release's version ("0.2.0")
    std::string notes;         // its release notes
    std::string error;         // FAILED: why
    std::string last_checked;  // "2026-12-02 14:02", or empty
    uint64_t downloaded = 0, total = 0;
};

Status status();
const char* current_version();

// Asks GitHub (on its own thread; nothing happens while one is running). With `download`, a newer
// version is downloaded at once, and the game updates as soon as it may (ready_to_apply).
void check(bool download);
// Downloads the version a check found (State::AVAILABLE).
void download();

// At start: checks when the player wants it (settings). The game only tells the player
// (download = false: a badge on the Updates tab and a notice); the first-launch setup, which has
// nothing built yet, downloads what it finds (download = true).
void check_at_launch(bool download);

// "Version 0.1.5 is available" once a check finds a newer version (age: seconds since), for the
// on-screen notice; "" before.
std::string notice(double* age_seconds = nullptr);

// A downloaded update is waiting and the game may close for it now (not in an online match).
bool ready_to_apply();
// Where the download is kept: <folder>/update/download.zip.
std::filesystem::path download_path();

// Version strings "1.2.3" (a leading v is ignored): <0, 0, >0.
int compare_versions(const std::string& a, const std::string& b);

}  // namespace updater
