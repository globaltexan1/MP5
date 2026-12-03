// The Online tab's service (PC Settings menu): who you are, your friends, the players found on
// this network, and lobbies (docs/NETPLAY_PLAN.md).
//
// - Identity: a name and a friend code (MP5-XXXX-XXXX, made once), kept with the friends list in
//   <player folder>/online.ini.
// - Discovery: while the service runs, each game says "I'm here" (name, code, build, lobby open?)
//   once a second on UDP ports 52100-52107 of this network (broadcast, and this PC), and listens.
// - Internet: friends anywhere are found through the lobby server (server/lobby, Cloudflare
//   Worker at mp5-lobby.mp5-lobby.workers.dev; MP5_LOBBY_SERVER=<url> or "off" changes it). The
//   game checks in every 15 s (2 s while a lobby is open or joining) with its code, name, build,
//   lobby state and the internet address of its lobby socket, which it learns from a public STUN
//   server (stun.l.google.com). To join, both games send packets to each other's address at once
//   (hole punching), and the match then reuses the same socket port, so the opening stays open.
// - Lobby: the host lists who joined; a guest asks to join and follows the host's list. Starting
//   the match restarts both games into an online session (main.cpp --host / --join).
// The service starts the first time the Online tab is opened (only then does Windows ask about the
// firewall), runs on its own thread, and stops in a session.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace netplay::lobby {

struct Friend {
    std::string code;
    std::string name;
};

// A player whose game answered on this network.
struct Seen {
    std::string code;
    std::string name;
    std::string address;  // IPv4
    uint16_t port = 0;    // its discovery port
    bool lobby_open = false;
    unsigned lobby_players = 0;
    bool same_build = true;
    bool internet = false;  // found through the lobby server (not this network)
};

struct Member {
    std::string code;
    std::string name;
    int ping_ms = -1;  // -1: not measured yet
};

enum class Role { NONE, HOSTING, JOINED, JOINING };

struct View {
    std::string my_name;
    std::string my_code;
    std::vector<Friend> friends;
    std::vector<Seen> seen;          // on this network now (friends or not)
    Role role = Role::NONE;
    std::string lobby_host_name;     // JOINED / JOINING
    std::vector<Member> members;     // the lobby's players, host first
    std::string notice;              // the last thing that happened ("Lobby is full", ...)
    std::string server_state;        // "Connected to the online server", ...
};

// Starts the service (once); safe to call every frame.
void start();
// The game is closing: says goodbye to the lobby server (best effort).
void stop();
View view();

void set_name(const std::string& name);
// Adds a friend by code ("MP5-7KQ2-9XHD"; spaces and case are ignored). False if not a code.
bool add_friend(const std::string& code, const std::string& name = "");
void remove_friend(const std::string& code);

void host_lobby();
void close_lobby();
void join(const std::string& code);  // a player seen on this network with an open lobby
// Joins the lobby at a typed address: "100.101.102.103" (port 52100), "<ip>:<port>" or a PC name
// (a Tailscale or ZeroTier address works like a home network). "" when the join began, else why not.
std::string join_address(const std::string& text);
// This PC's IPv4 addresses for "Join by address" (Tailscale's 100.x first), and the lobby port when
// it is not 52100. "" if none.
std::string my_addresses();
void leave();

// Host: starts the match (both games restart into the session). False if nobody joined.
bool start_match();

// The match has started: true once, with the command-line options this game must restart with
// ("--join - --host 52200 --delay 3" or "--host 0 --join 192.168.1.5:52200"). aurora_host polls it
// each frame and in the menu, then restarts the game.
bool take_restart(std::string& extra_options);

// Each frame: the MP5_LOBBY_TEST switch (tests only; does nothing without it).
void test_frame();

// Normalises typed text into a friend code, or "" if it is not one.
std::string normalise_code(const std::string& text);

}  // namespace netplay::lobby
