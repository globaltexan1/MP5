// Actions the PC Settings menu (and test runs) ask of the game itself, run on the game's thread
// between two frames, where calling the game's own functions is safe.
//
// Acciones que el menú de PC le pide al propio juego, ejecutadas en el hilo del juego entre dos
// cuadros.
#pragma once

namespace game_actions {

// Unlock everything on the save in use: the game's own developer function GWSaveCompleteSet
// (all mini-games, Bowser's board, Very Hard, Super Duel parts, points and wins). Kept by the
// game the next time it saves. MP5_UNLOCK_ALL=1 does it once by itself when the mode menu opens.
void request_unlock_everything();
bool unlock_done();

// From aurora_host's present_frame, on the game's thread, after the menu closed.
void run_pending();

}  // namespace game_actions
