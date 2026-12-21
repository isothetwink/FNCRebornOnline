// FNC Reborn - stand-in for EA's online service (Blaze), for LAN play. See fnc_blaze.cpp.

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace fnc_blaze {

// The port given to the game as its Xbox LIVE title server's (it doesn't connect to it).
int Port();
// The TCP port this copy runs the stand-in on for the network, or 0 if it doesn't.
int HostedPort();
// When this copy started running it (Unix seconds), and how many players are signed in to it.
int64_t HostedSince();
uint32_t Players();
// Where this copy's game finds EA's service, for the options menu.
std::string Status();
std::vector<std::string> Standings();

// The editor exchanges snapshots with the game thread, never guest pointers.
struct Growth {
  int id = 0, xp = 0;
  bool max_athleticism = false;
  std::array<int, 17> skills{};
  // -1 follows the game, 0 unequips, 1..3 select bronze through gold.
  std::array<int, 6> boosts{-1,-1,-1,-1,-1,-1};
};
Growth Boxer(int division);
bool EditBoxer(int division, const Growth& before, const Growth& after);


}  // namespace fnc_blaze
