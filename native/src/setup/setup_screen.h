#pragma once
// The portable folder's own setup and updating (docs/RELEASE_PLAN.md), in the game's window and
// the menu's style (pc_settings_menu::draw_status_screen):
//
//   first launch   the release's exe has no game (MP5_GAME_LINKED false): select the disc image,
//                  check it is Mario Party 5 (USA), copy its files into game-data/disc, build the
//                  game in the folder, start it. The disc image is not needed after that.
//   --apply-update the game closed itself for a downloaded update (update/updater.h): put the new
//                  files in the folder (never user/ or game-data/), build again, start the game.

namespace setup {

// Where the disc's files are kept in the folder: <folder>/game-data/disc (sys/ and files/).
const char* const DISC_FOLDER = "game-data/disc";

int run_first_launch();
int run_apply_update();

// Removes what an earlier update left behind (the replaced files in update/old).
void clean_up_after_update();

}  // namespace setup
