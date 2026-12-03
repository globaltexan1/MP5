// Windows Firewall and online play (Online tab, PC Settings menu).
//
// Windows asks about the firewall the first time the game listens on the network, and its prompt
// ticks only Private networks. On a network Windows calls Public (the usual choice for a new
// Wi-Fi or Ethernet), or after Cancel (which makes block rules), other players cannot reach this
// game: friends cannot join its lobby, and joining theirs may fail.
//
// - status(): read without admin rights through the firewall's own API (INetFwPolicy2): which
//   network types are in use now, and whether an enabled inbound rule for this exe allows (or
//   blocks) UDP on each of them. Checked on a thread of its own, again every few seconds while
//   asked for.
// - allow(): one Windows admin prompt (Yes) starts this same exe with --firewall-allow, which
//   removes every rule for this exe (Windows' Private-only ones and the block rules Cancel makes)
//   and adds one inbound UDP allow rule for it on every network type (run_allow). Only this exe,
//   only UDP: what the game's own traffic uses. The rule names the exe's path, so it stays across
//   updates; a moved folder is a new path and shows Blocked again.
#pragma once

#include <string>

namespace netplay::firewall {

enum class State {
    CHECKING,      // not known yet
    ALLOWED,       // an allow rule covers every network type in use
    FIREWALL_OFF,  // Windows Firewall is off on the networks in use (or another firewall replaces it)
    BLOCKED,       // no allow rule (or a block rule) on a network type in use: allow() fixes it
    BLOCK_ALL,     // Windows is set to block every incoming connection on it: only the player can change that
    ASKING,        // allow() is waiting for the admin prompt and the rule
    UNKNOWN,       // the firewall could not be read
};

struct Status {
    State state = State::CHECKING;
    std::string networks;  // the network types it is about ("Public", "Public and Private")
    std::string note;      // why the last allow() did not work ("" = nothing to say)
};

// The latest check; starts a new one when the last is more than a few seconds old.
Status status();

// The value shown in the Online tab's "Windows Firewall" row.
std::string status_text(const Status& s);

// Asks Windows (one admin prompt) to allow this game; status() follows. False if it is already
// asking.
bool allow();

// In the elevated copy started by allow() (main.cpp --firewall-allow): the rules. Returns the exit
// code (0 = the allow rule is in).
int run_allow();

}  // namespace netplay::firewall
