// Online play over UDP (Windows' own sockets): the handshake that starts a session and the
// lockstep input exchange that keeps every PC's game the same (docs/NETPLAY_PLAN.md, milestone 4).
//
// The host listens on a port; a guest joins it. Before the game boots:
//   guest -> HELLO (build id, disc id)        host checks both, refuses a different build
//   host  -> WELCOME (session settings, the guest's player number, the input delay, card size)
//   host  -> CARD chunks (the host's memory card), each acknowledged by the guest
//   guest -> READY; host -> START; both boot.
// Then, once per game frame (the game's PADRead), each PC sends its controller for the frame
// `delay` frames ahead (with the frames before it again, in case a packet is lost) and waits until
// it has every player's input for this frame. Every PC hands the game the same four controllers
// on the same frame, so the games stay identical. Every 8 frames each PC also sends a hash of game
// memory; a different hash is reported as a desync.
//
// Players (2-4): the host is controller 1, the guests 2-4 in the order they joined. Guests talk only
// to the host, which passes every player's input on to the others at once. A player who leaves
// keeps an idle controller from a frame the host decides (the same on every PC).
#pragma once

#include "netplay/session.h"

#include <cstdint>
#include <dolphin/pad.h>
#include <filesystem>
#include <string>  // take_disconnect
#include <vector>

namespace netplay {

struct ConnectOptions {
    bool host = false;
    uint16_t port = 0;        // host: the port to listen on; guest: the host's port
    std::string address;      // guest: the host's address ("127.0.0.1", a LAN address, ...)
    unsigned delay = 3;       // host: input delay in frames (3 = 50 ms)
    std::string disc_id;      // the disc's 6-character ID (GP5E01)
    uint16_t bind_port = 0;   // guest: its own port (the lobby's: the way through its router)
    std::vector<std::string> peers;  // host: where its guests are ("ip:port"): it sends there too
    unsigned players = 0;     // host: wait for this many players in all (0: one per peer, else 2)
};

// Blocks until the session is set up (host: waits for a guest). On success fills the host's
// session settings and the folder holding the host's memory card (the host's own; a received copy
// on a guest). False (with the reason logged) if it failed.
bool connect(const ConnectOptions& options, session::Settings& settings,
             std::filesystem::path& card_folder);

bool connected();
unsigned local_player();  // 0 host, 1-3 guests: also the controller port this PC plays on
unsigned player_count();  // players in the match (1 when not online)

// In the game's PADRead, once this PC's controller is final (statuses[0]): replaces the four
// statuses with every player's input for this frame, waiting for the others' if needed.
void exchange(PADStatus statuses[PAD_CHANMAX], uint32_t& rumble_ports);
// Rollback (MP5_NETPLAY_ROLLBACK): once per frame boundary (aurora_host present_frame, also while
// replaying): keeps the frame in the rollback ring and goes back when a guess turned out wrong.
void frame_boundary();
// The match's frame (input reads so far; set back by a rollback), and the newest frame every
// input of which is real (no guesses).
uint64_t current_frame();
// How many frames this PC guesses ahead (6; MP5_NETPLAY_ROLLBACK=n, 0 = lockstep).
unsigned rollback_window();
uint64_t confirmed_frame();

// While this PC's game is paused (PC Settings menu): keeps the connection alive and tells the
// others why the game waits.
void keep_alive(bool paused);

// This PC leaves the match (the game is closing): tells the others at once, so they do not wait.
void leave();

// The other player left or stopped answering: true once, with the message to show ("Host
// disconnected"). The game then offers Reset / Quit (pc_settings_menu::show_disconnect).
bool take_disconnect(std::string& title, std::string& text);

// A short notice for the screen ("Player 3 left the match") and how old it is; empty if none.
std::string last_message(double* age_seconds = nullptr);

// The controller on this PC that plays `port`'s rumble: 0, or -1 for another player's port.
int local_controller_for_port(unsigned port);

}  // namespace netplay
