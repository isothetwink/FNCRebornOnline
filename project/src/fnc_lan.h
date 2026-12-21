// FNC Reborn - LAN play (Xbox LIVE over the local network). See fnc_lan.cpp.

#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace fnc_lan {

bool Enabled();
// This PC's address as other players see it.
std::string Address();
// The name this PC plays under: fnc_lan_name, else the profile's.
std::string Name();
uint64_t PlayerId();
// Which copy of the game this is on this PC (1 for the first).
int CopyNumber();
// With two copies on one PC, only the window in front takes the controller.
bool ShouldBlankInput();
// fnc_lan_discovery_port: UDP to find games, and TCP for the shared EA stand-in.
int DiscoveryPort();
// This copy's id on the network.
uint64_t InstanceId();
// An IPv4 address (network order) as text.
std::string IpText(uint32_t ip);

// A copy of the game, on this PC or another, that runs the EA stand-in
// (fnc_blaze.cpp) for the network.
struct EaServer {
  uint32_t ip = 0;        // network order; 127.0.0.1 for a copy on this PC
  uint16_t port = 0;      // TCP
  uint64_t instance = 0;  // that copy's InstanceId()
  int64_t since = 0;      // when it started (Unix seconds)
  uint32_t players = 0;   // signed in to it
};
// Asks the network (the LAN, fnc_lan_peers and the other copies on this PC)
// which copies run the EA stand-in. Waits at most `wait` for answers.
std::vector<EaServer> FindEaServers(std::chrono::milliseconds wait);

}  // namespace fnc_lan
