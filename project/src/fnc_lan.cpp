// FNC Reborn - LAN play through the game's own Xbox LIVE menus.
//
// Ported from the Blitz: The League II recomp's LAN layer (blitz_lan.cpp).
//
// The game only knows Xbox LIVE. This file stands in for the LIVE service on the
// local network, by replacing the runtime's versions of the exports the game uses:
//
//  * identity: the signed-in profile counts as signed in to LIVE with Gold
//    membership and every privilege (XamUserGetSigninState, XamUserCheckPrivilege,
//    XamUserGetMembershipTierFromXUID), with a XUID of its own per install;
//  * address: XNetGetTitleXnAddr hands out this PC's LAN address as an online
//    XNADDR, and the XNet address calls translate XNADDR <-> IP directly, so the
//    game's own sockets (VDP, which the runtime carries as UDP) reach the other PC;
//  * sessions: the XSession calls the game's XAM library sends as XMsg requests to
//    app 0xFB (create B0010, delete B0011, join B0012, leave B0013, start B0014,
//    end B0015, search B0016 / B001C, modify B0018, arbitration B001A, search by
//    id B001B, read stats B0021, write stats B0025, flush stats B0026) are
//    answered here. A hosted session is announced on the LAN (UDP broadcast,
//    fnc_lan_discovery_port); a search asks the LAN and returns what answers,
//    with the host's contexts, properties and QoS data, the way LIVE matchmaking
//    would;
//  * QoS: XNetQosListen keeps the host's data for the announcement, and
//    XNetQosLookup answers at once with it (and the LAN round-trip time);
//  * in a match: the link always reports up, stats reads return empty rows,
//    the string check passes and nobody is muted, so a ranked fight can start
//    and play through; the time base never repeats a value (see the end).
//
// Fight Night's XAM library is the same code as Blitz's (its XSession wrappers
// match instruction for instruction), so the buffer layouts are the same. The
// two game functions hooked here were found by matching them to Blitz's:
//   sub_82CC5E28  XStringVerify wrapper   (Blitz sub_827EC310)
//   sub_82C62B98  QueryPerformanceCounter (Blitz sub_82493698)

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <tuple>
#include <string>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>
#include <rex/kernel/xboxkrnl/error.h>
#include <rex/kernel/xboxkrnl/threading.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xsocket.h>
#include <rex/system/xthread.h>
#include <rex/system/xmemory.h>

#include "fnc_blaze.h"
#include "fnc_lan.h"

REXCVAR_DEFINE_BOOL(fnc_lan_play, true, "Game",
                    "Xbox LIVE over your local network: the game's Xbox LIVE menus find and join games "
                    "hosted by other copies on the same LAN (no Microsoft or EA service is used)");
REXCVAR_DEFINE_STRING(fnc_lan_name, "", "Game",
                      "LAN play: your name, shown to other players (empty: your profile's name)");
REXCVAR_DEFINE_STRING(fnc_lan_address, "", "Game",
                      "LAN play: this PC's address to give other players (empty: picked automatically)");
REXCVAR_DEFINE_STRING(fnc_lan_peers, "", "Game",
                      "LAN play: extra addresses to look for games at, comma separated (for networks that "
                      "block broadcasts, or VPN LANs such as Radmin or ZeroTier)");
REXCVAR_DEFINE_INT32(fnc_lan_discovery_port, 14350, "Game", "LAN play: UDP port used to find games");

uint64_t LanXuid();  // below: this install's LAN player

extern "C" {
void __imp__sub_82CC5E28(PPCContext& __restrict ctx, uint8_t* base);
void __imp__sub_82C62B98(PPCContext& __restrict ctx, uint8_t* base);
}

namespace {
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using Export = void (*)(PPCContext&, u8*);
using Clock = std::chrono::steady_clock;

// The runtime's own version of an export this file replaces.
Export FindOriginal(const char* name) {
  for (const char* dll : {"rexruntime.dll", "rexxam.dll", "rexkernel.dll"}) {
    if (HMODULE m = GetModuleHandleA(dll))
      if (auto p = GetProcAddress(m, name)) return reinterpret_cast<Export>(p);
  }
  REXLOG_WARN("[FNC-LAN] runtime export {} not found", name);
  return nullptr;
}

bool Enabled() { return REXCVAR_GET(fnc_lan_play); }
int DiscoveryPort() { return std::clamp<int>(REXCVAR_GET(fnc_lan_discovery_port), 1024, 65000); }

// ---- guest memory helpers -------------------------------------------------
inline u8* Host(u8* base, u32 a) { return base + a + (a >= 0xE0000000u ? 0x1000u : 0u); }
u32 Load32(u8* base, u32 a) { u32 v; std::memcpy(&v, Host(base, a), 4); return __builtin_bswap32(v); }
u16 Load16(u8* base, u32 a) { u16 v; std::memcpy(&v, Host(base, a), 2); return __builtin_bswap16(v); }
u8 Load8(u8* base, u32 a) { return *Host(base, a); }
u64 Load64(u8* base, u32 a) { return (u64(Load32(base, a)) << 32) | Load32(base, a + 4); }
void Store32(u8* base, u32 a, u32 v) { v = __builtin_bswap32(v); std::memcpy(Host(base, a), &v, 4); }
void Store16(u8* base, u32 a, u16 v) { v = __builtin_bswap16(v); std::memcpy(Host(base, a), &v, 2); }
void Store8(u8* base, u32 a, u8 v) { *Host(base, a) = v; }
void Store64(u8* base, u32 a, u64 v) { Store32(base, a, u32(v >> 32)); Store32(base, a + 4, u32(v)); }
void Read(u8* base, u32 a, void* out, size_t n) { std::memcpy(out, Host(base, a), n); }
void Write(u8* base, u32 a, const void* in, size_t n) { std::memcpy(Host(base, a), in, n); }
void Zero(u8* base, u32 a, size_t n) { std::memset(Host(base, a), 0, n); }

u32 GuestAlloc(u32 size) {
  auto* mem = rex::system::kernel_memory();
  return mem ? mem->SystemHeapAlloc(size) : 0;
}
void GuestFree(u32 addr) {
  auto* mem = rex::system::kernel_memory();
  if (mem && addr) mem->SystemHeapFree(addr);
}

// Runs one of the runtime's exports with the given arguments, keeping ctx.
u32 CallExport(PPCContext& ctx, u8* base, Export f, std::initializer_list<u64> args) {
  if (!f) return 0xFFFFFFFF;
  const PPCContext saved = ctx;
  u64* regs[] = {&ctx.r3.u64, &ctx.r4.u64, &ctx.r5.u64, &ctx.r6.u64, &ctx.r7.u64, &ctx.r8.u64};
  size_t i = 0;
  for (u64 a : args) *regs[i++] = a;
  f(ctx, base);
  const u32 r = ctx.r3.u32;
  ctx = saved;
  return r;
}

// ---- wire structures -------------------------------------------------------
constexpr size_t kXnAddr = 36;       // ina, inaOnline, wPortOnline, abEnet[6], abOnline[20]
constexpr size_t kSessionInfo = 60;  // XNKID, XNADDR, XNKEY
constexpr size_t kSearchResult = 92;
constexpr u32 kResultBudget = 1326;  // per result, as the XAM library sizes its buffer
constexpr u32 kContextGameType = 0x0000800A;

struct Property {
  u32 id = 0;
  std::vector<u8> data;  // raw value: 4/8 bytes for numbers, bytes for strings and binary
};

struct Advert {
  u64 instance = 0;
  std::array<u8, kSessionInfo> info{};
  u32 flags = 0, maxPublic = 0, maxPrivate = 0, filledPublic = 0, filledPrivate = 0;
  bool started = false;
  std::vector<std::pair<u32, u32>> contexts;
  std::vector<Property> properties;
  std::vector<u8> qos;
  sockaddr_in from{};
  Clock::time_point seen{};
  u32 rttMs = 1;
};

struct Session {
  bool host = false;
  u32 flags = 0, maxPublic = 0, maxPrivate = 0, filledPublic = 0, filledPrivate = 0;
  bool started = false;
  std::array<u8, kSessionInfo> info{};
  std::vector<u64> members;  // XUIDs that joined, local and remote
};

std::mutex g_mutex;
std::map<u32, Session> g_sessions;                    // by session object address
std::map<u32, u32> g_contexts;                        // the local user's contexts
std::map<u32, std::vector<u8>> g_properties;          // the local user's properties
std::map<u64, std::vector<u8>> g_qosData;             // by session id (XNKID as u64)
std::map<u32, std::array<u8, kXnAddr>> g_peerAddrs;   // ina (network order) -> XNADDR
// Where each other copy's packets really come from (instance -> ina): a PC on
// several networks (a VPN LAN, a second adapter) may give an address in its
// XNADDR that this PC can't reach, so game traffic goes where it answered from.
std::map<u64, u32> g_observed;
std::map<u64, Advert> g_heard;                        // by session id

u64 g_instance = 0;
constexpr u16 kGamePort = 1000;   // the game's VDP port
constexpr int kMaxCopies = 8;     // copies of the game on one PC

// Which copy of the game this is on this PC (0 for the first). Each copy keeps a
// named mutex; a later copy takes the next free number, and with it its own game
// port (1000 + n), discovery port and LIVE XUID, so two copies can play each other.
int CopyIndex() {
  static const int index = [] {
    for (int i = 0; i < kMaxCopies; ++i) {
      char name[64];
      std::snprintf(name, sizeof name, "Local\\FncLanCopy%d", i);
      HANDLE h = CreateMutexA(nullptr, FALSE, name);
      if (h && GetLastError() != ERROR_ALREADY_EXISTS) return i;  // keep it open
      if (h) CloseHandle(h);
    }
    return kMaxCopies - 1;
  }();
  return index;
}
u16 GamePort() { return u16(kGamePort + CopyIndex()); }

// True when another copy of the game runs on this PC (checked every 2 s).
bool OtherCopyRunning() {
  static std::atomic<u64> checkedAt{0};
  static std::atomic<bool> other{false};
  const u64 now = GetTickCount64();
  if (now - checkedAt.load() < 2000) return other.load();
  checkedAt.store(now);
  bool found = false;
  for (int i = 0; i < kMaxCopies && !found; ++i) {
    if (i == CopyIndex()) continue;
    char name[64];
    std::snprintf(name, sizeof name, "Local\\FncLanCopy%d", i);
    if (HANDLE h = OpenMutexA(SYNCHRONIZE, FALSE, name)) { found = true; CloseHandle(h); }
  }
  other.store(found);
  return found;
}

// Another copy on this PC has the same IP, so the game can't tell it apart by
// address. It sees such a copy as 10.254.<port>: game traffic to that address goes
// to the corresponding local socket, and traffic from this PC's other copies arrives from it.
bool IsVirtual(u32 inaNet) {
  const u8* b = reinterpret_cast<const u8*>(&inaNet);
  const int port = (b[2] << 8) | b[3];
  return b[0] == 10 && b[1] == 254 && port >= kGamePort && port < kGamePort + kMaxCopies;
}
u32 VirtualFor(u16 port) {
  const u8 b[4] = {10, 254, u8(port >> 8), u8(port)};
  u32 v; std::memcpy(&v, b, 4); return v;
}
u16 VirtualPort(u32 inaNet) {
  const u8* b = reinterpret_cast<const u8*>(&inaNet);
  return u16((b[2] << 8) | b[3]);
}
std::array<u8, kXnAddr> g_xnaddr{};
std::atomic<u32> g_ina{0};  // network order
std::atomic<bool> g_started{false};
SOCKET g_listen = INVALID_SOCKET, g_local = INVALID_SOCKET, g_query = INVALID_SOCKET;
std::mutex g_queryMutex;  // g_query is shared by searches and announcements

u64 Random64() {
  static std::mt19937_64 rng{std::random_device{}() ^ u64(GetTickCount64()) ^ GetCurrentProcessId()};
  static std::mutex m;
  std::lock_guard lock(m);
  return rng();
}

u64 KidOf(const u8* info) { u64 v; std::memcpy(&v, info, 8); return v; }

std::string IpString(u32 inaNet) {
  char s[32];
  const u8* b = reinterpret_cast<const u8*>(&inaNet);
  std::snprintf(s, sizeof s, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
  return s;
}

std::vector<u32> PeerAddresses();

// The address of an up adapter on the same network as one of fnc_lan_peers
// (a VPN LAN such as Radmin 26.x or Tailscale 100.x), or 0.
u32 AddressTowardPeers() {
  const auto peers = PeerAddresses();
  if (peers.empty()) return 0;
  ULONG size = 32 * 1024;
  std::vector<u8> buf(size);
  auto* list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
  if (GetAdaptersAddresses(AF_INET, 0, nullptr, list, &size) != NO_ERROR) return 0;
  for (u32 peer : peers)
    for (auto* a = list; a; a = a->Next) {
      if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
      for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
        if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
        const u32 ip = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr;
        const u8 bits = u->OnLinkPrefixLength;
        if (bits == 0 || bits >= 32 || ip == peer) continue;
        const u32 mask = ~(0xFFFFFFFFu >> bits);
        if ((ntohl(ip) & mask) == (ntohl(peer) & mask)) return ip;
      }
    }
  return 0;
}

// This PC's LAN address: fnc_lan_address, else the adapter on the same network
// as an address in fnc_lan_peers (a VPN LAN), else the adapter Windows routes
// internet traffic through (not a VPN LAN such as Radmin, which also has a
// gateway), else the first up IPv4 adapter with a gateway, else any up IPv4
// adapter that isn't loopback.
u32 PickAddress() {
  const std::string want = REXCVAR_GET(fnc_lan_address);
  if (!want.empty()) {
    in_addr a{};
    if (inet_pton(AF_INET, want.c_str(), &a) == 1) return a.s_addr;
  }
  if (const u32 vpn = AddressTowardPeers()) return vpn;
  DWORD best = 0;
  in_addr internet{};
  inet_pton(AF_INET, "8.8.8.8", &internet);
  const bool haveBest = GetBestInterface(internet.s_addr, &best) == NO_ERROR;
  ULONG size = 32 * 1024;
  std::vector<u8> buf(size);
  auto* list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
  if (GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS, nullptr, list, &size) != NO_ERROR)
    return htonl(INADDR_LOOPBACK);
  if (haveBest)
    for (auto* a = list; a; a = a->Next) {
      if (a->IfIndex != best || a->OperStatus != IfOperStatusUp) continue;
      for (auto* u = a->FirstUnicastAddress; u; u = u->Next)
        if (u->Address.lpSockaddr->sa_family == AF_INET)
          return reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr;
    }
  u32 fallback = 0;
  for (auto* a = list; a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
      if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
      const u32 ip = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr;
      if (a->FirstGatewayAddress) return ip;
      if (!fallback) fallback = ip;
    }
  }
  return fallback ? fallback : htonl(INADDR_LOOPBACK);
}

// Every IPv4 address of this PC's adapters, loopback included.
std::vector<u32> OwnAddresses() {
  std::vector<u32> out{htonl(INADDR_LOOPBACK)};
  ULONG size = 32 * 1024;
  std::vector<u8> buf(size);
  auto* list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
  if (GetAdaptersAddresses(AF_INET, 0, nullptr, list, &size) != NO_ERROR) return out;
  for (auto* a = list; a; a = a->Next)
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next)
      if (u->Address.lpSockaddr->sa_family == AF_INET)
        out.push_back(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
  return out;
}

// Directed broadcast addresses of every up IPv4 adapter, plus 255.255.255.255.
std::vector<u32> BroadcastAddresses() {
  std::vector<u32> out{INADDR_BROADCAST};
  ULONG size = 32 * 1024;
  std::vector<u8> buf(size);
  auto* list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
  if (GetAdaptersAddresses(AF_INET, 0, nullptr, list, &size) != NO_ERROR) return out;
  for (auto* a = list; a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
      if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
      const u32 ip = ntohl(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
      const u32 mask = u->OnLinkPrefixLength >= 32 ? 0xFFFFFFFFu
                                                   : ~(0xFFFFFFFFu >> u->OnLinkPrefixLength);
      const u32 bc = htonl(ip | ~mask);
      if (std::find(out.begin(), out.end(), bc) == out.end()) out.push_back(bc);
    }
  }
  return out;
}

std::vector<u32> PeerAddresses() {
  std::vector<u32> out;
  const std::string s = REXCVAR_GET(fnc_lan_peers);
  size_t p = 0;
  while (p <= s.size()) {
    size_t q = s.find_first_of(",; ", p);
    if (q == std::string::npos) q = s.size();
    std::string item = s.substr(p, q - p);
    in_addr a{};
    if (!item.empty() && inet_pton(AF_INET, item.c_str(), &a) == 1) out.push_back(a.s_addr);
    p = q + 1;
  }
  return out;
}

// The other copies' own discovery ports on this PC.
std::vector<sockaddr_in> LocalCopies() {
  std::vector<sockaddr_in> out;
  const int port = DiscoveryPort();
  for (int i = 0; i < kMaxCopies; ++i) {
    if (i == CopyIndex()) continue;
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_port = htons(u16(port + 1 + i));
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    out.push_back(to);
  }
  return out;
}

// Everywhere a query or an announcement goes: the LAN broadcast addresses, the
// extra peers, and the other copies on this PC.
std::vector<sockaddr_in> Destinations() {
  std::vector<sockaddr_in> dests = LocalCopies();
  const u16 port = htons(u16(DiscoveryPort()));
  std::vector<u32> targets = BroadcastAddresses();
  for (u32 p : PeerAddresses()) targets.push_back(p);
  for (u32 t : targets) {
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_port = port; to.sin_addr.s_addr = t;
    dests.push_back(to);
  }
  return dests;
}

// ---- discovery packets -----------------------------------------------------
// Little-endian, our own format. "FNCQ": a query. "FNCA": one advertised session.
// "FNCE": who runs the EA stand-in? "FNCS": this copy does {u32 TCP port, u64
// since, u32 players}.
constexpr u32 kMagicQuery = 0x51434E46, kMagicAdvert = 0x41434E46, kVersion = 1;
constexpr u32 kMagicEaQuery = 0x45434E46, kMagicEaServer = 0x53434E46;

std::mutex g_nameMutex;
std::string g_profileName;  // this PC's player's profile gamertag, once read

// The name this PC's player goes by: fnc_lan_name, else the profile's.
std::string LocalName() {
  std::string name = REXCVAR_GET(fnc_lan_name);
  if (!name.empty()) return name.substr(0, 15);
  std::lock_guard lock(g_nameMutex);
  return g_profileName;
}

struct Writer {
  std::vector<u8> b;
  void u32_(u32 v) { b.insert(b.end(), reinterpret_cast<u8*>(&v), reinterpret_cast<u8*>(&v) + 4); }
  void u64_(u64 v) { b.insert(b.end(), reinterpret_cast<u8*>(&v), reinterpret_cast<u8*>(&v) + 8); }
  void bytes(const void* p, size_t n) { b.insert(b.end(), (const u8*)p, (const u8*)p + n); }
};
struct Reader {
  const u8* p; size_t n; bool ok = true;
  bool take(void* out, size_t k) {
    if (!ok || k > n) { ok = false; return false; }
    std::memcpy(out, p, k); p += k; n -= k; return true;
  }
  u32 u32_() { u32 v = 0; take(&v, 4); return v; }
  u64 u64_() { u64 v = 0; take(&v, 8); return v; }
};

// Call with g_mutex held.
std::vector<u8> EncodeAdvertLocked(const Session& s) {
  Writer w;
  w.u32_(kMagicAdvert); w.u32_(kVersion); w.u64_(g_instance);
  w.bytes(s.info.data(), s.info.size());
  w.u32_(s.flags); w.u32_(s.maxPublic); w.u32_(s.maxPrivate);
  w.u32_(s.filledPublic); w.u32_(s.filledPrivate); w.u32_(s.started ? 1 : 0);
  w.u32_(u32(g_contexts.size()));
  for (auto& [id, v] : g_contexts) { w.u32_(id); w.u32_(v); }
  w.u32_(u32(g_properties.size()));
  for (auto& [id, v] : g_properties) { w.u32_(id); w.u32_(u32(v.size())); w.bytes(v.data(), v.size()); }
  auto q = g_qosData.find(KidOf(s.info.data()));
  const size_t qn = q == g_qosData.end() ? 0 : q->second.size();
  w.u32_(u32(qn));
  if (qn) w.bytes(q->second.data(), qn);
  return w.b;
}

std::optional<Advert> DecodeAdvert(const u8* p, size_t n) {
  Reader r{p, n};
  if (r.u32_() != kMagicAdvert || r.u32_() != kVersion) return std::nullopt;
  Advert a;
  a.instance = r.u64_();
  r.take(a.info.data(), a.info.size());
  a.flags = r.u32_(); a.maxPublic = r.u32_(); a.maxPrivate = r.u32_();
  a.filledPublic = r.u32_(); a.filledPrivate = r.u32_(); a.started = r.u32_() != 0;
  u32 nc = r.u32_();
  if (nc > 64) return std::nullopt;
  for (u32 i = 0; i < nc && r.ok; ++i) { u32 id = r.u32_(); u32 v = r.u32_(); a.contexts.push_back({id, v}); }
  u32 np = r.u32_();
  if (np > 64) return std::nullopt;
  for (u32 i = 0; i < np && r.ok; ++i) {
    Property pr; pr.id = r.u32_();
    u32 len = r.u32_();
    if (len > 1024) return std::nullopt;
    pr.data.resize(len); r.take(pr.data.data(), len);
    a.properties.push_back(std::move(pr));
  }
  u32 qn = r.u32_();
  if (qn > 2048) return std::nullopt;
  a.qos.resize(qn); r.take(a.qos.data(), qn);
  if (!r.ok) return std::nullopt;
  return a;
}

std::vector<u32> g_own;  // this PC's addresses, set before the network threads start

// Remembers where another copy's packet came from (not for copies on this PC,
// which the 10.254 stand-ins handle).
void NoteFrom(u64 who, const sockaddr_in& from) {
  const u32 ina = from.sin_addr.s_addr;
  if (!who || !ina || std::find(g_own.begin(), g_own.end(), ina) != g_own.end()) return;
  std::lock_guard lock(g_mutex);
  auto [it, added] = g_observed.try_emplace(who, ina);
  if (!added && it->second == ina) return;
  it->second = ina;
  REXLOG_INFO("[FNC-LAN] player {:016x} reached at {}", who, IpString(ina));
}

void SendAdverts(SOCKET s, const sockaddr_in& to) {
  std::vector<std::vector<u8>> packets;
  {
    std::lock_guard lock(g_mutex);
    for (auto& [obj, sess] : g_sessions)
      if (sess.host) packets.push_back(EncodeAdvertLocked(sess));
  }
  for (auto& p : packets)
    sendto(s, reinterpret_cast<const char*>(p.data()), int(p.size()), 0,
           reinterpret_cast<const sockaddr*>(&to), sizeof to);
}

void SendEaServer(SOCKET s, const sockaddr_in& to) {
  const int port = fnc_blaze::HostedPort();
  if (!port) return;
  Writer w;
  w.u32_(kMagicEaServer); w.u32_(kVersion); w.u64_(g_instance);
  w.u32_(u32(port)); w.u64_(u64(fnc_blaze::HostedSince())); w.u32_(fnc_blaze::Players());
  sendto(s, reinterpret_cast<const char*>(w.b.data()), int(w.b.size()), 0, reinterpret_cast<const sockaddr*>(&to),
         sizeof to);
}

// Answers queries on the discovery port (shared with other copies on this PC), and
// on this copy's own port (discovery port + 1 + copy) that the copies here query.
void ListenLoop(SOCKET sock) {
  std::vector<u8> buf(4096);
  for (;;) {
    sockaddr_in from{}; int fl = sizeof from;
    const int n = recvfrom(sock, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0,
                           reinterpret_cast<sockaddr*>(&from), &fl);
    if (n < 0) {
      const int e = WSAGetLastError();
      if (e == WSAENOTSOCK || e == WSAEINTR) return;
      continue;
    }
    if (n >= 16) {
      Reader r{buf.data(), size_t(n)};
      const u32 magic = r.u32_();
      if (r.u32_() != kVersion) continue;
      const u64 who = r.u64_();
      if (who == g_instance) continue;
      NoteFrom(who, from);
      if (magic == kMagicQuery) SendAdverts(sock, from);
      else if (magic == kMagicEaQuery) SendEaServer(sock, from);
    }
  }
}

bool StartNetwork() {
  if (g_started.load()) return true;
  static std::mutex m;
  std::lock_guard lock(m);
  if (g_started.load()) return true;
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  g_instance = Random64();
  const u32 ina = PickAddress();
  g_ina.store(ina);
  g_own = OwnAddresses();
  // XNADDR: ina and inaOnline are this PC's LAN address; abEnet and abOnline carry
  // this copy's instance id so two copies on one PC still differ.
  g_xnaddr.fill(0);
  std::memcpy(&g_xnaddr[0], &ina, 4);
  std::memcpy(&g_xnaddr[4], &ina, 4);
  g_xnaddr[8] = u8(GamePort() >> 8); g_xnaddr[9] = u8(GamePort());  // 1000 + copy
  g_xnaddr[10] = 0x00; g_xnaddr[11] = 0x1D;  // abEnet: 00 1D + 4 instance bytes
  std::memcpy(&g_xnaddr[12], &g_instance, 4);
  std::memcpy(&g_xnaddr[16], &g_instance, 8);
  const int port = DiscoveryPort();
  g_listen = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  BOOL on = TRUE;
  setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof on);
  setsockopt(g_listen, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof on);
  sockaddr_in any{}; any.sin_family = AF_INET; any.sin_port = htons(u16(port));
  if (bind(g_listen, reinterpret_cast<sockaddr*>(&any), sizeof any) != 0)
    REXLOG_WARN("[FNC-LAN] discovery port {} unavailable ({}); games here can't be found",
                port, WSAGetLastError());
  g_query = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  setsockopt(g_query, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof on);
  sockaddr_in eph{}; eph.sin_family = AF_INET;
  bind(g_query, reinterpret_cast<sockaddr*>(&eph), sizeof eph);
  DWORD timeout = 100;
  setsockopt(g_query, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof timeout);
  g_local = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  sockaddr_in own{}; own.sin_family = AF_INET; own.sin_port = htons(u16(port + 1 + CopyIndex()));
  own.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(g_local, reinterpret_cast<sockaddr*>(&own), sizeof own) != 0)
    REXLOG_WARN("[FNC-LAN] local discovery port {} unavailable ({})", port + 1 + CopyIndex(), WSAGetLastError());
  std::thread(ListenLoop, g_listen).detach();
  std::thread(ListenLoop, g_local).detach();
  g_started.store(true);
  REXLOG_INFO("[FNC-LAN] LAN play ready, this PC is {} (discovery port {}), copy {} on this PC, game port {}",
              IpString(ina), port, CopyIndex() + 1, GamePort());
  return true;
}

// The address the game uses for a peer's XNADDR: its IP, or for another copy on
// this PC the 10.254.<port> stand-in. Call with g_mutex held.
u32 GameInaLocked(const std::array<u8, kXnAddr>& xna) {
  u32 ina; std::memcpy(&ina, xna.data(), 4);
  u64 who; std::memcpy(&who, xna.data() + 16, 8);
  if (auto it = g_observed.find(who); who && it != g_observed.end()) ina = it->second;
  const u16 port = u16((xna[8] << 8) | xna[9]);
  if ((ina == g_ina.load() || ina == htonl(INADDR_LOOPBACK)) && port && port != GamePort()) return VirtualFor(port);
  return ina;
}

// Asks the LAN for hosted sessions and collects answers for `wait`.
std::vector<Advert> Discover(std::chrono::milliseconds wait) {
  StartNetwork();
  std::lock_guard qlock(g_queryMutex);
  Writer w; w.u32_(kMagicQuery); w.u32_(kVersion); w.u64_(g_instance);
  const auto t0 = Clock::now();
  for (auto& to : Destinations())
    sendto(g_query, reinterpret_cast<const char*>(w.b.data()), int(w.b.size()), 0,
           reinterpret_cast<const sockaddr*>(&to), sizeof to);
  std::map<u64, Advert> found;
  std::vector<u8> buf(4096);
  while (Clock::now() - t0 < wait) {
    sockaddr_in from{}; int fl = sizeof from;
    const int n = recvfrom(g_query, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0,
                           reinterpret_cast<sockaddr*>(&from), &fl);
    if (n <= 0) continue;
    auto a = DecodeAdvert(buf.data(), size_t(n));
    if (!a || a->instance == g_instance) continue;
    NoteFrom(a->instance, from);
    a->from = from;
    a->seen = Clock::now();
    a->rttMs = std::max<u32>(1, u32(std::chrono::duration_cast<std::chrono::milliseconds>(a->seen - t0).count()));
    found[KidOf(a->info.data())] = std::move(*a);
  }
  std::vector<Advert> out;
  std::lock_guard lock(g_mutex);
  for (auto& [kid, a] : found) {
    // The host's XNADDR says where to send game traffic; remember it for
    // XNetInAddrToXnAddr when its packets arrive.
    std::array<u8, kXnAddr> xna{};
    std::memcpy(xna.data(), a.info.data() + 8, kXnAddr);
    g_peerAddrs[GameInaLocked(xna)] = xna;
    g_heard[kid] = a;
    out.push_back(a);
  }
  return out;
}

void Announce() {
  // A new or changed hosted session: tell whoever is searching right now.
  if (!g_started.load()) return;
  std::lock_guard qlock(g_queryMutex);
  for (auto& to : Destinations()) SendAdverts(g_query, to);
}

// ---- leaderboard rows ------------------------------------------------------
// XUSER_STATS_READ_RESULTS {n views, views*}; XUSER_STATS_VIEW {id, total rows,
// n rows, rows*}; XUSER_STATS_ROW {xuid, rank, pad, i64 rating, gamertag[16],
// n columns, columns*}; XUSER_STATS_COLUMN {u16 id, pad, XUSER_DATA}, the data
// being {type, pad, value} with a string as {cb, wchar*} (big-endian UTF-16).
// A spec is XUSER_STATS_SPEC {view, n columns, u16 ids[64]}, 136 bytes.
// No stats are kept on the LAN: every player reads as a fresh account.
constexpr u16 kColumnRank = 65535, kColumnGamertag = 65533;
constexpr u32 kSpecSize = 136, kRowSize = 48, kColumnSize = 24, kNameBytes = 36;

std::string DisplayName(u64 xuid) {
  if (xuid == LanXuid()) {
    std::string n = LocalName();
    if (!n.empty()) return n.substr(0, 15);
  }
  char t[24];
  std::snprintf(t, sizeof t, "Player %04X", unsigned(xuid & 0xFFFF));
  return t;
}

// Specs are read through a host pointer (big-endian, as in guest memory).
u32 SpecU32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
u16 SpecU16(const u8* p) { return u16((p[0] << 8) | p[1]); }
u32 SpecColumns(const u8* spec) { return std::min<u32>(SpecU32(spec + 4), 64); }
u16 SpecColumn(const u8* spec, u32 c) { return SpecU16(spec + 8 + 2 * c); }

u32 RowBytes(const u8* spec) {
  const u32 n = SpecColumns(spec);
  u32 size = kRowSize + kColumnSize * n;
  for (u32 c = 0; c < n; ++c)
    if (SpecColumn(spec, c) == kColumnGamertag) size += kNameBytes;
  return size;
}

// Writes one row for `xuid` at `row` (kRowSize bytes), its columns and strings at
// `tail`; returns the new tail.
u32 WriteRow(u8* base, u32 row, u32 tail, const u8* spec, u64 xuid, u32 rank) {
  const u32 n = SpecColumns(spec);
  const std::string name = DisplayName(xuid);
  Zero(base, row, kRowSize);
  Store64(base, row, xuid);
  Store32(base, row + 8, rank);
  Write(base, row + 24, name.data(), name.size());
  Store32(base, row + 40, n);
  Store32(base, row + 44, n ? tail : 0);
  const u32 cols = tail;
  tail += kColumnSize * n;
  for (u32 c = 0; c < n; ++c) {
    const u32 col = cols + kColumnSize * c;
    const u16 id = SpecColumn(spec, c);
    Zero(base, col, kColumnSize);
    Store16(base, col, id);
    if (id == kColumnRank) {
      Store8(base, col + 8, 1);
      Store32(base, col + 16, rank);
    } else if (id == kColumnGamertag) {
      Store8(base, col + 8, 4);
      Zero(base, tail, kNameBytes);
      for (size_t i = 0; i < name.size(); ++i) Store16(base, tail + 2 * u32(i), u8(name[i]));
      Store32(base, col + 16, u32(name.size() + 1) * 2);
      Store32(base, col + 20, tail);
      tail += kNameBytes;
    } else {
      Store8(base, col + 8, 2);  // int64 zero
    }
  }
  return tail;
}

// Fills XUSER_STATS_READ_RESULTS at `out` with one row per player in each view.
u32 WriteStatsResults(u8* base, u32 out, u32 cb, const u8* specs, u32 ns, const std::vector<u64>& players) {
  const u32 nrows = u32(players.size());
  u32 need = 8 + 16 * ns;
  for (u32 v = 0; v < ns; ++v) need += nrows * RowBytes(specs + kSpecSize * v);
  if (!out || cb < need) return 122;  // ERROR_INSUFFICIENT_BUFFER
  Zero(base, out, need);
  Store32(base, out, ns);
  Store32(base, out + 4, ns ? out + 8 : 0);
  u32 tail = out + 8 + 16 * ns;
  for (u32 v = 0; v < ns; ++v) {
    const u8* spec = specs + kSpecSize * v;
    const u32 view = out + 8 + 16 * v;
    Store32(base, view, SpecU32(spec));
    Store32(base, view + 4, nrows);
    Store32(base, view + 8, nrows);
    Store32(base, view + 12, nrows ? tail : 0);
    const u32 rows = tail;
    tail += kRowSize * nrows;
    for (u32 i = 0; i < nrows; ++i) tail = WriteRow(base, rows + kRowSize * i, tail, spec, players[i], i + 1);
  }
  return 0;
}

// ---- XSession handling -----------------------------------------------------
u32 SessionObject(u8* base, u32 buffer) { return Load32(base, buffer); }

bool Matches(const Advert& a, const std::vector<std::pair<u32, u32>>& want) {
  if (a.filledPublic >= a.maxPublic && a.maxPublic) return false;
  for (auto& [id, v] : want) {
    if (id != kContextGameType) continue;
    for (auto& [hid, hv] : a.contexts)
      if (hid == id && hv != v) return false;
  }
  return true;
}

// Writes search results the way XSessionSearch returns them: header, result array,
// then each result's contexts and properties.
u32 WriteResults(u8* base, u32 out, u32 cb, const std::vector<Advert>& list, u32 maxResults) {
  const u32 n = std::min<u32>(u32(list.size()), maxResults);
  if (!out || cb < 8) return 122;
  u32 count = 0;
  u32 results = out + 8;
  u32 tail = results + n * kSearchResult;
  const u32 end = out + cb;
  if (tail > end) return 122;
  for (u32 i = 0; i < n; ++i) {
    const Advert& a = list[i];
    const u32 need = u32(a.contexts.size()) * 8 + u32(a.properties.size()) * 24 + 1024;
    if (tail + std::min<u32>(need, kResultBudget) > end && tail + 8 > end) break;
    const u32 r = results + count * kSearchResult;
    Write(base, r, a.info.data(), kSessionInfo);
    Store32(base, r + 60, a.maxPublic > a.filledPublic ? a.maxPublic - a.filledPublic : 0);
    Store32(base, r + 64, a.maxPrivate > a.filledPrivate ? a.maxPrivate - a.filledPrivate : 0);
    Store32(base, r + 68, a.filledPublic);
    Store32(base, r + 72, a.filledPrivate);
    // contexts
    u32 ctxs = 0;
    if (!a.contexts.empty() && tail + a.contexts.size() * 8 <= end) {
      ctxs = tail;
      for (auto& [id, v] : a.contexts) { Store32(base, tail, id); Store32(base, tail + 4, v); tail += 8; }
    }
    // properties: XUSER_PROPERTY {id, pad, XUSER_DATA{type, pad[7], union 8}}
    u32 props = 0, nprops = 0;
    if (!a.properties.empty() && tail + a.properties.size() * 24 <= end) {
      props = tail;
      u32 data = tail + u32(a.properties.size()) * 24;
      for (auto& p : a.properties) {
        const u32 e = props + nprops * 24;
        Zero(base, e, 24);
        const u8 type = u8((p.id >> 28) & 0xF);
        Store32(base, e, p.id);
        Store8(base, e + 8, type);
        if (type == 4 || type == 6) {  // unicode / binary: cbData + pointer
          const u32 len = u32(p.data.size());
          if (data + ((len + 3) & ~3u) > end) continue;
          Write(base, data, p.data.data(), len);
          Store32(base, e + 16, len);
          Store32(base, e + 20, data);
          data += (len + 3) & ~3u;
        } else {
          Write(base, e + 16, p.data.data(), std::min<size_t>(p.data.size(), 8));
        }
        ++nprops;
      }
      tail = data;
    }
    Store32(base, r + 76, nprops);
    Store32(base, r + 80, ctxs ? u32(a.contexts.size()) : 0);
    Store32(base, r + 84, props);
    Store32(base, r + 88, ctxs);
    ++count;
  }
  Store32(base, out, count);
  Store32(base, out + 4, count ? results : 0);
  return 0;
}

// DIAG: counts the Xbox sessions made, so each match's first packets are logged.
std::atomic<u32> g_diagGen{0};

// Returns true when the request was answered here; result in *status.
bool HandleSession(u8* base, u32 msg, u32 buf, u32 len, u32& status) {
  (void)len;
  status = 0;
  switch (msg) {
    case 0xB0010: {  // XSessionCreate {obj, flags, public, private, user, info*, nonce*}
      const u32 obj = SessionObject(base, buf), flags = Load32(base, buf + 4);
      const u32 info = Load32(base, buf + 20), nonce = Load32(base, buf + 24);
      StartNetwork();
      Session s;
      s.host = flags & 1;
      s.flags = flags;
      s.maxPublic = Load32(base, buf + 8);
      s.maxPrivate = Load32(base, buf + 12);
      if (s.host) {
        u64 kid = Random64();
        reinterpret_cast<u8*>(&kid)[0] = 0x80 | (reinterpret_cast<u8*>(&kid)[0] & 0x0F);  // online peer
        std::memcpy(s.info.data(), &kid, 8);
        std::memcpy(s.info.data() + 8, g_xnaddr.data(), kXnAddr);
        for (int i = 0; i < 2; ++i) { u64 k = Random64(); std::memcpy(s.info.data() + 44 + 8 * i, &k, 8); }
        if (info) Write(base, info, s.info.data(), kSessionInfo);
      } else if (info) {
        Read(base, info, s.info.data(), kSessionInfo);
        std::array<u8, kXnAddr> xna{};
        std::memcpy(xna.data(), s.info.data() + 8, kXnAddr);
        std::lock_guard lock(g_mutex);
        g_peerAddrs[GameInaLocked(xna)] = xna;
      }
      if (nonce) Store64(base, nonce, Random64());
      {
        std::lock_guard lock(g_mutex);
        g_sessions[obj] = s;
      }
      g_diagGen.fetch_add(1);
      REXLOG_INFO("[FNC-LAN] session created ({}), flags {:#x}, slots {}+{}", s.host ? "host" : "joining",
                  flags, s.maxPublic, s.maxPrivate);
      if (s.host) Announce();
      return true;
    }
    case 0xB0011: {  // XSessionDelete {obj}
      std::lock_guard lock(g_mutex);
      const u32 obj = SessionObject(base, buf);
      REXLOG_INFO("[FNC-LAN] session {:08X} deleted ({} left)", obj, g_sessions.size() - g_sessions.count(obj));
      g_sessions.erase(obj);
      return true;
    }
    case 0xB0012:    // XSessionJoinLocal / JoinRemote {obj, count, xuids/indices, privates}
    case 0xB0013: {  // XSessionLeaveLocal / LeaveRemote {obj, count, ...}
      std::lock_guard lock(g_mutex);
      auto it = g_sessions.find(SessionObject(base, buf));
      if (it == g_sessions.end()) return true;
      const u32 count = Load32(base, buf + 4);
      const u32 privs = Load32(base, buf + 16);
      const u32 xuidList = Load32(base, buf + 8);
      REXLOG_INFO("[FNC-LAN] session {} {} ({} player(s))", msg == 0xB0012 ? "join" : "leave",
                  xuidList ? "remote" : "local", count);
      auto& members = it->second.members;
      for (u32 i = 0; i < count && i < 16; ++i) {
        const bool priv = privs && Load32(base, privs + 4 * i);
        u32& slot = priv ? it->second.filledPrivate : it->second.filledPublic;
        if (msg == 0xB0012) ++slot; else if (slot) --slot;
        // Local users are given by index; this LAN play only has user 0 online.
        const u64 x = xuidList ? Load64(base, xuidList + 8 * i) : LanXuid();
        auto at = std::find(members.begin(), members.end(), x);
        if (msg == 0xB0012 && at == members.end()) members.push_back(x);
        if (msg == 0xB0013 && at != members.end()) members.erase(at);
      }
      return true;
    }
    case 0xB0014:    // XSessionStart
    case 0xB0015: {  // XSessionEnd
      std::lock_guard lock(g_mutex);
      auto it = g_sessions.find(SessionObject(base, buf));
      if (it != g_sessions.end()) it->second.started = msg == 0xB0014;
      REXLOG_INFO("[FNC-LAN] session {}", msg == 0xB0014 ? "started" : "ended");
      return true;
    }
    case 0xB0018: {  // XSessionModify {obj, flags, public, private}
      {
        std::lock_guard lock(g_mutex);
        auto it = g_sessions.find(SessionObject(base, buf));
        if (it != g_sessions.end()) {
          it->second.maxPublic = Load32(base, buf + 8);
          it->second.maxPrivate = Load32(base, buf + 12);
        }
      }
      Announce();
      return true;
    }
    case 0xB0016:    // XSessionSearch {proc, user, num, u16 props, u16 ctxs, props*, ctxs*, cb, results*}
    case 0xB001C: {  // XSessionSearchEx: the same, with the user count after it
      const u32 num = Load32(base, buf + 8);
      const u32 nctx = Load16(base, buf + 14);
      const u32 ctxs = Load32(base, buf + 20);
      const u32 cb = Load32(base, buf + 24), out = Load32(base, buf + 28);
      std::vector<std::pair<u32, u32>> want;
      for (u32 i = 0; i < nctx && ctxs && i < 32; ++i)
        want.push_back({Load32(base, ctxs + 8 * i), Load32(base, ctxs + 8 * i + 4)});
      auto all = Discover(std::chrono::milliseconds(700));
      std::vector<Advert> list;
      for (auto& a : all) if (Matches(a, want)) list.push_back(a);
      std::sort(list.begin(), list.end(), [](const Advert& x, const Advert& y) { return x.rttMs < y.rttMs; });
      status = WriteResults(base, out, cb, list, num ? num : 1);
      REXLOG_INFO("[FNC-LAN] search found {} game(s) on the LAN ({} answered)", list.size(), all.size());
      return true;
    }
    case 0xB001B: {  // XSessionSearchByID {user, kid(8), cb, results*}
      u64 kid; Read(base, buf + 4, &kid, 8);
      const u32 cb = Load32(base, buf + 12), out = Load32(base, buf + 16);
      auto all = Discover(std::chrono::milliseconds(500));
      std::vector<Advert> list;
      for (auto& a : all) if (KidOf(a.info.data()) == kid) list.push_back(a);
      status = WriteResults(base, out, cb, list, 1);
      return true;
    }
    case 0xB001A: {  // XSessionArbitrationRegister {obj, flags, nonce(8), ?, cb, results*}
      // LIVE answers with every machine registered for the session and its users.
      // Here each member counts as its own trusted machine (machine id from its
      // XUID), so every player in the session is listed. Nobody verifies results.
      const u32 cb = Load32(base, buf + 20), out = Load32(base, buf + 24);
      std::vector<u64> members;
      {
        std::lock_guard lock(g_mutex);
        auto it = g_sessions.find(SessionObject(base, buf));
        if (it != g_sessions.end()) members = it->second.members;
      }
      if (std::find(members.begin(), members.end(), LanXuid()) == members.end())
        members.insert(members.begin(), LanXuid());
      // {count, registrants*}, registrants {u64 machine, trust, users count, users*} (24 bytes), xuids
      const u32 n = u32(members.size());
      const u32 need = 8 + 24 * n + 8 * n;
      if (!out || cb < need) { status = 122; return true; }
      Zero(base, out, need);
      Store32(base, out, n);
      Store32(base, out + 4, out + 8);
      for (u32 i = 0; i < n; ++i) {
        const u32 r = out + 8 + 24 * i, x = out + 8 + 24 * n + 8 * i;
        Store64(base, r, 0xFA00000000000000ull | (members[i] & 0x0000FFFFFFFFFFFFull));
        Store32(base, r + 8, 1);
        Store32(base, r + 12, 1);
        Store32(base, r + 16, x);
        Store64(base, x, members[i]);
      }
      REXLOG_INFO("[FNC-LAN] arbitration registered {} player(s)", n);
      return true;
    }
    case 0xB0021: {  // XUserReadStats {title, xuids n, xuids*, specs n, specs*, cb, results*}
      // One row per player asked for in each view. The game builds a match's
      // ratings from them, so every player needs a row.
      const u32 nx = Load32(base, buf + 4), xuids = Load32(base, buf + 8);
      const u32 ns = Load32(base, buf + 12), specs = Load32(base, buf + 16);
      const u32 cb = Load32(base, buf + 20), out = Load32(base, buf + 24);
      if (nx > 100 || ns > 64 || !specs) { status = 87; return true; }
      std::vector<u8> specCopy(kSpecSize * ns);
      Read(base, specs, specCopy.data(), specCopy.size());
      std::vector<u64> players;
      for (u32 i = 0; i < nx && xuids; ++i) players.push_back(Load64(base, xuids + 8 * i));
      status = WriteStatsResults(base, out, cb, specCopy.data(), ns, players);
      return true;
    }
    case 0xB0025:    // XSessionWriteStats: nothing is kept on the LAN
    case 0xB0026:    // XSessionFlushStats
      return true;
    default:
      return false;
  }
}

void CaptureUserData(u8* base, u32 msg, u32 buf) {
  if (msg == 0xB0006) {  // XUserSetContextEx {user, pad, xuid(8), id, value}
    std::lock_guard lock(g_mutex);
    g_contexts[Load32(base, buf + 16)] = Load32(base, buf + 20);
  } else if (msg == 0xB0007) {  // XUserSetPropertyEx {user, pad, xuid(8), id, cb, pv}
    const u32 id = Load32(base, buf + 16), cb = Load32(base, buf + 20), pv = Load32(base, buf + 24);
    if (!pv || cb > 1024) return;
    std::vector<u8> v(cb);
    Read(base, pv, v.data(), cb);
    std::lock_guard lock(g_mutex);
    g_properties[id] = std::move(v);
  }
}

// This PC's player's gamertag, read once from the profile. A second copy on this
// PC plays the same profile, so it gets a number to tell the two apart.
void EnsureLocalName(PPCContext& ctx, u8* base) {
  static std::atomic<bool> done{false};
  if (done.exchange(true)) return;
  std::string name;
  static const Export getName = FindOriginal("__imp__XamUserGetName");
  if (const u32 buf = getName ? GuestAlloc(32) : 0) {
    Zero(base, buf, 32);
    if (CallExport(ctx, base, getName, {0, buf, 16}) == 0) {
      const char* s = reinterpret_cast<const char*>(Host(base, buf));
      name.assign(s, strnlen(s, 16));
    }
    GuestFree(buf);
  }
  if (name.empty()) name = "LAN Player";
  if (CopyIndex() > 0) name = name.substr(0, 13) + " " + std::to_string(CopyIndex() + 1);
  {
    std::lock_guard lock(g_nameMutex);
    g_profileName = name;
  }
  REXLOG_INFO("[FNC-LAN] playing as {} ({:016x})", LocalName(), LanXuid());
}

// Finishes an overlapped call at once: XOVERLAPPED {status, length, context,
// event, routine, routine context, extended error}.
void CompleteOverlapped(PPCContext& ctx, u8* base, u32 ov, u32 status, u32 length) {
  Store32(base, ov, status);
  Store32(base, ov + 4, length);
  Store32(base, ov + 24, status);
  if (const u32 event = Load32(base, ov + 12)) {
    static const Export setEvent = FindOriginal("__imp__NtSetEvent");
    CallExport(ctx, base, setEvent, {event, 0});
  }
}

// Leaderboard enumerators (XUserCreateStatsEnumeratorBy*): handles of our own,
// each returning one empty page.
constexpr u32 kEnumHandleBase = 0xF7C70000;
std::mutex g_enumMutex;
std::map<u32, bool> g_enums;  // handle -> already read
u32 g_nextEnum = 1;

// Logs each distinct (kind, app, message) passed to the runtime once.
void LogOnce(const char* kind, u32 app, u32 msg, u32 result) {
  static std::mutex m;
  static std::set<std::tuple<std::string, u32, u32>> seen;
  {
    std::lock_guard lock(m);
    if (!seen.insert({kind, app, msg}).second) return;
  }
  REXLOG_INFO("[FNC-LAN] {} app {:#x} msg {:#x} passed to the runtime -> {:#x}", kind, app, msg, result);
}

u32 StartIO(PPCContext& ctx, u8* base, Export original) {
  const u32 app = ctx.r3.u32, msg = ctx.r4.u32, ov = ctx.r5.u32, buf = ctx.r6.u32, len = ctx.r7.u32;
  if (Enabled() && app == 0xFB) {
    EnsureLocalName(ctx, base);
    CaptureUserData(base, msg, buf);
    u32 status = 0;
    if (HandleSession(base, msg, buf, len, status)) {
      if (ov) {
        static const Export complete = FindOriginal("__imp__XMsgCompleteIORequest");
        CallExport(ctx, base, complete, {ov, status, 0, 0});
        return 0x3E5;  // ERROR_IO_PENDING, as the game expects for an overlapped call
      }
      return status;
    }
  }
  if (original) original(ctx, base);
  LogOnce("XMsg", app, msg, ctx.r3.u32);
  return ctx.r3.u32;
}
}  // namespace

// Every install of the runtime has the same default profile XUID, so two players
// on a LAN would look like one person. LAN play hands out an online-style XUID
// (0009xxxxxxxxxxxx) made once per install and kept in lan-xuid.txt next to the
// exe. The game's saves don't hold the XUID, so they are unaffected.
u64 LanXuid() {
  static const u64 xuid = [] {
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string path = exe;
    path = path.substr(0, path.find_last_of("\\/") + 1) + "lan-xuid";
    if (CopyIndex() > 0) path += "-" + std::to_string(CopyIndex() + 1);
    path += ".txt";
    u64 v = 0;
    if (FILE* f = std::fopen(path.c_str(), "r")) {
      unsigned long long x = 0;
      if (std::fscanf(f, "%llx", &x) == 1) v = x;
      std::fclose(f);
    }
    if ((v >> 48) != 0x0009) {
      v = 0x0009000000000000ull | (Random64() & 0x0000FFFFFFFFFFFFull);
      if (FILE* f = std::fopen(path.c_str(), "w")) { std::fprintf(f, "%016llx\n", (unsigned long long)v); std::fclose(f); }
    }
    return v;
  }();
  return xuid;
}

namespace fnc_lan {
bool Enabled() { return ::Enabled(); }
std::string Address() {
  if (!g_started.load()) return IpString(PickAddress());
  return IpString(g_ina.load());
}
std::string Name() { return LocalName(); }
uint64_t PlayerId() { return LanXuid(); }
int CopyNumber() { return CopyIndex() + 1; }
bool ShouldBlankInput() {
  if (!Enabled() || !OtherCopyRunning()) return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  return pid != GetCurrentProcessId();
}
int DiscoveryPort() { return ::DiscoveryPort(); }
uint64_t InstanceId() {
  StartNetwork();
  return g_instance;
}
std::string IpText(uint32_t ip) { return IpString(ip); }

std::vector<EaServer> FindEaServers(std::chrono::milliseconds wait) {
  std::vector<EaServer> out;
  if (!::Enabled()) return out;
  StartNetwork();
  std::lock_guard qlock(g_queryMutex);
  Writer w;
  w.u32_(kMagicEaQuery); w.u32_(kVersion); w.u64_(g_instance);
  for (auto& to : Destinations())
    sendto(g_query, reinterpret_cast<const char*>(w.b.data()), int(w.b.size()), 0,
           reinterpret_cast<const sockaddr*>(&to), sizeof to);
  // Copies on this PC and the LAN answer within milliseconds: once one has, the
  // others get a little longer, not the whole wait.
  auto deadline = Clock::now() + wait;
  std::vector<u8> buf(1024);
  while (Clock::now() < deadline) {
    sockaddr_in from{}; int fl = sizeof from;
    const int n = recvfrom(g_query, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0,
                           reinterpret_cast<sockaddr*>(&from), &fl);
    if (n < 32) continue;
    Reader r{buf.data(), size_t(n)};
    if (r.u32_() != kMagicEaServer || r.u32_() != kVersion) continue;
    EaServer e;
    e.instance = r.u64_();
    e.port = u16(r.u32_());
    e.since = int64_t(r.u64_());
    e.players = r.u32_();
    if (!r.ok || e.instance == g_instance || !e.port) continue;
    NoteFrom(e.instance, from);
    e.ip = from.sin_addr.s_addr;
    if (std::find(g_own.begin(), g_own.end(), e.ip) != g_own.end()) e.ip = htonl(INADDR_LOOPBACK);
    if (std::none_of(out.begin(), out.end(), [&](const EaServer& x) { return x.instance == e.instance; }))
      out.push_back(e);
    deadline = std::min(deadline, Clock::now() + std::chrono::milliseconds(150));
  }
  return out;
}
}  // namespace fnc_lan

// ---- exports ---------------------------------------------------------------
extern "C" REX_FUNC(__imp__XamContentCreateEnumerator) {
  static const Export original = FindOriginal("__imp__XamContentCreateEnumerator");
  // FNC scans shared DLC (0xFE) and then each player. The SDK stores
  // Marketplace content only in shared storage and repeats it for every user.
  if (ctx.r5.u32 == 2 && ctx.r3.u32 < 4 && ctx.r9.u32) {
    std::lock_guard lock(g_enumMutex);
    const u32 handle = kEnumHandleBase + (g_nextEnum++ & 0xFFFF);
    g_enums[handle] = false;
    if (ctx.r8.u32) Store32(base, ctx.r8.u32, ctx.r7.u32 * 0x134);
    Store32(base, ctx.r9.u32, handle);
    ctx.r3.u64 = 0;
    return;
  }
  if (original) original(ctx, base);
  else ctx.r3.u64 = 87;
}

extern "C" REX_FUNC(__imp__XMsgStartIORequest) {
  static const Export original = FindOriginal("__imp__XMsgStartIORequest");
  ctx.r3.u64 = StartIO(ctx, base, original);
}
extern "C" REX_FUNC(__imp__XMsgStartIORequestEx) {
  static const Export original = FindOriginal("__imp__XMsgStartIORequestEx");
  ctx.r3.u64 = StartIO(ctx, base, original);
}
extern "C" REX_FUNC(__imp__XMsgInProcessCall) {
  static const Export original = FindOriginal("__imp__XMsgInProcessCall");
  // XLiveBase 0x5800E, the mute list query {user, pad, xuid, BOOL muted}: nobody
  // is muted on the LAN. A game asks every frame while a match connects.
  if (Enabled() && ctx.r3.u32 == 0xFC && ctx.r4.u32 == 0x5800E && ctx.r5.u32) {
    Store32(base, ctx.r5.u32 + 16, 0);
    ctx.r3.u64 = 0;
    return;
  }
  // XLiveBase 0x58007, XOnlineGetServiceInfo(service id, XONLINE_SERVICE_INFO*
  // {id, IN_ADDR, u16 port, u16}): where a title's own servers (an LSP) are
  // reached. EA's service (0x45410004) is the stand-in on this PC (fnc_blaze).
  if (Enabled() && ctx.r3.u32 == 0xFC && ctx.r4.u32 == 0x58007 && ctx.r6.u32) {
    const u32 service = ctx.r5.u32, info = ctx.r6.u32;
    Zero(base, info, 12);
    Store32(base, info, service);
    const u8 loopback[4] = {127, 0, 0, 1};
    Write(base, info + 4, loopback, 4);
    const u16 port = __builtin_bswap16(u16(fnc_blaze::Port()));
    Write(base, info + 8, &port, 2);
    REXLOG_INFO("[FNC-LAN] service {:08X} is the EA stand-in, 127.0.0.1:{}", service, fnc_blaze::Port());
    ctx.r3.u64 = 0;
    return;
  }
  const u32 app = ctx.r3.u32, msg = ctx.r4.u32;
  if (original) original(ctx, base);
  LogOnce("InProcess", app, msg, ctx.r3.u32);
}

// The name chosen in the menu (fnc_lan_name), or the profile's with the copy
// number on a second copy, wherever the game asks for the gamertag.
// (user, char* buffer, size)
extern "C" REX_FUNC(__imp__XamUserGetName) {
  static const Export original = FindOriginal("__imp__XamUserGetName");
  const std::string name = Enabled() ? LocalName() : std::string();
  const u32 buf = ctx.r4.u32, size = ctx.r5.u32;
  if (name.empty() || !buf || !size || ctx.r3.u32 != 0) { if (original) original(ctx, base); return; }
  const size_t n = std::min<size_t>({name.size(), size_t(size - 1), size_t(15)});
  Zero(base, buf, size);
  Write(base, buf, name.data(), n);
  ctx.r3.u64 = 0;
}

// Signed in to LIVE: whoever is signed in locally.
extern "C" REX_FUNC(__imp__XamUserGetSigninState) {
  static const Export original = FindOriginal("__imp__XamUserGetSigninState");
  if (original) original(ctx, base);
  if (Enabled() && ctx.r3.u32 == 1) ctx.r3.u64 = 2;
}
extern "C" REX_FUNC(__imp__XamUserCheckPrivilege) {  // (user, privilege, BOOL* result)
  static const Export original = FindOriginal("__imp__XamUserCheckPrivilege");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  if (ctx.r5.u32) Store32(base, ctx.r5.u32, 1);
  ctx.r3.u64 = 0;
}
extern "C" REX_FUNC(__imp__XamUserGetMembershipTierFromXUID) {
  static const Export original = FindOriginal("__imp__XamUserGetMembershipTierFromXUID");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  ctx.r3.u64 = 6;  // Gold
}
extern "C" REX_FUNC(__imp__XamUserGetXUID) {  // (user, type mask, u64* xuid)
  static const Export original = FindOriginal("__imp__XamUserGetXUID");
  const PPCContext in = ctx;
  if (original) original(ctx, base);
  if (Enabled() && ctx.r3.u32 == 0 && in.r5.u32 && (in.r4.u32 & 2)) Store64(base, in.r5.u32, LanXuid());
}

extern "C" REX_FUNC(__imp__NetDll_XNetGetTitleXnAddr) {  // (caller, XNADDR*) -> flags
  static const Export original = FindOriginal("__imp__NetDll_XNetGetTitleXnAddr");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  StartNetwork();
  static std::atomic<int> logged{3};
  if (logged.fetch_sub(1) > 0) REXLOG_INFO("[FNC-LAN] XNetGetTitleXnAddr from {:08X}", u32(ctx.lr));
  if (ctx.r4.u32) Write(base, ctx.r4.u32, g_xnaddr.data(), kXnAddr);
  ctx.r3.u64 = 0x02 | 0x04 | 0x20 | 0x40 | 0x80;  // ethernet, static, gateway, dns, online
}
extern "C" REX_FUNC(__imp__NetDll_XNetGetConnectStatus) {
  static const Export original = FindOriginal("__imp__NetDll_XNetGetConnectStatus");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  ctx.r3.u64 = 2;  // XNET_CONNECT_STATUS_CONNECTED
}
// The runtime reports no network cable; a joiner checks the link before it
// accepts a match and gives up on "no link".
extern "C" REX_FUNC(__imp__NetDll_XNetGetEthernetLinkStatus) {
  static const Export original = FindOriginal("__imp__NetDll_XNetGetEthernetLinkStatus");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  ctx.r3.u64 = 0x01 | 0x02 | 0x08;  // active, 100 Mbps, full duplex
}
extern "C" REX_FUNC(__imp__NetDll_XNetConnect) {
  static const Export original = FindOriginal("__imp__NetDll_XNetConnect");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  ctx.r3.u64 = 0;
}
extern "C" REX_FUNC(__imp__NetDll_XNetXnAddrToInAddr) {  // (caller, XNADDR*, XNKID*, IN_ADDR*)
  static const Export original = FindOriginal("__imp__NetDll_XNetXnAddrToInAddr");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  const u32 xna = ctx.r4.u32, out = ctx.r6.u32;
  if (!xna || !out) { ctx.r3.u64 = 0x2726; return; }  // WSAEINVAL
  std::array<u8, kXnAddr> a{};
  Read(base, xna, a.data(), kXnAddr);
  StartNetwork();
  u32 ina;
  bool first;
  {
    std::lock_guard lock(g_mutex);
    ina = GameInaLocked(a);
    first = g_peerAddrs.find(ina) == g_peerAddrs.end();
    g_peerAddrs[ina] = a;
  }
  static std::atomic<int> lookups{0};  // DIAG
  if (first || lookups.fetch_add(1) < 6)
    REXLOG_INFO("[FNC-LAN] diag: game looks up a player's address (ina {}, port {}) -> {} from {:08X}",
                fnc_lan::IpText(*reinterpret_cast<u32*>(&a[0])), (a[8] << 8) | a[9], fnc_lan::IpText(ina), u32(ctx.lr));
  Write(base, out, &ina, 4);
  ctx.r3.u64 = 0;
}
extern "C" REX_FUNC(__imp__NetDll_XNetInAddrToXnAddr) {  // (caller, ina, XNADDR*, XNKID*)
  static const Export original = FindOriginal("__imp__NetDll_XNetInAddrToXnAddr");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  const u32 inaHost = ctx.r4.u32, xna = ctx.r5.u32, kid = ctx.r6.u32;
  u32 ina = 0;  // network order: the guest's big-endian value, byte for byte
  const u8 bytes[4] = {u8(inaHost >> 24), u8(inaHost >> 16), u8(inaHost >> 8), u8(inaHost)};
  std::memcpy(&ina, bytes, 4);
  std::array<u8, kXnAddr> a{};
  u64 sessionKid = 0;
  {
    std::lock_guard lock(g_mutex);
    const u32 own = g_ina.load();
    auto it = g_peerAddrs.find(ina);
    if (it != g_peerAddrs.end()) a = it->second;
    else if (IsVirtual(ina)) {
      std::memcpy(&a[0], &own, 4); std::memcpy(&a[4], &own, 4);
      a[8] = u8(VirtualPort(ina) >> 8); a[9] = u8(VirtualPort(ina));
    } else { std::memcpy(&a[0], &ina, 4); std::memcpy(&a[4], &ina, 4); }
    if (!g_sessions.empty()) sessionKid = KidOf(g_sessions.begin()->second.info.data());
  }
  if (xna) Write(base, xna, a.data(), kXnAddr);
  if (kid) Write(base, kid, &sessionKid, 8);
  ctx.r3.u64 = 0;
}
extern "C" REX_FUNC(__imp__NetDll_XNetCreateKey) {  // (caller, XNKID*, XNKEY*)
  static const Export original = FindOriginal("__imp__NetDll_XNetCreateKey");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  u64 kid = Random64();
  reinterpret_cast<u8*>(&kid)[0] = 0x80 | (reinterpret_cast<u8*>(&kid)[0] & 0x0F);
  if (ctx.r4.u32) Write(base, ctx.r4.u32, &kid, 8);
  if (ctx.r5.u32) { u64 k[2] = {Random64(), Random64()}; Write(base, ctx.r5.u32, k, 16); }
  ctx.r3.u64 = 0;
}
extern "C" REX_FUNC(__imp__NetDll_XNetRegisterKey) {
  static const Export original = FindOriginal("__imp__NetDll_XNetRegisterKey");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  ctx.r3.u64 = 0;
}
extern "C" REX_FUNC(__imp__NetDll_XNetUnregisterKey) {
  static const Export original = FindOriginal("__imp__NetDll_XNetUnregisterKey");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  ctx.r3.u64 = 0;
}
extern "C" REX_FUNC(__imp__NetDll_XNetUnregisterInAddr) {
  static const Export original = FindOriginal("__imp__NetDll_XNetUnregisterInAddr");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  ctx.r3.u64 = 0;
}
// (caller, XNKID*, pb, cb, bitsPerSec, flags): keep the data the host lets
// searchers see; it goes out with the session announcement.
extern "C" REX_FUNC(__imp__NetDll_XNetQosListen) {
  static const Export original = FindOriginal("__imp__NetDll_XNetQosListen");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  const u32 kidp = ctx.r4.u32, pb = ctx.r5.u32, cb = ctx.r6.u32, flags = ctx.r8.u32;
  u64 kid = 0;
  if (kidp) Read(base, kidp, &kid, 8);
  {
    std::lock_guard lock(g_mutex);
    if (flags & 0x10) g_qosData.erase(kid);  // XNET_QOS_LISTEN_RELEASE
    else if ((flags & 0x04) && cb <= 2048) {  // XNET_QOS_LISTEN_SET_DATA
      std::vector<u8> v(cb);
      if (cb && pb) Read(base, pb, v.data(), cb);
      g_qosData[kid] = std::move(v);
    }
  }
  if (flags & 0x04) Announce();
  ctx.r3.u64 = 0;
}
// (caller, cxna, apxna, apxnkid, apxnkey, cina, aina, adwServiceId, | cProbes,
//  bitsPerSec, flags, hEvent, ppxnqos): every LAN host answers at once.
extern "C" REX_FUNC(__imp__NetDll_XNetQosLookup) {
  static const Export original = FindOriginal("__imp__NetDll_XNetQosLookup");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  const u32 cxna = ctx.r4.u32, apxnkid = ctx.r6.u32, cina = ctx.r8.u32;
  const u32 sp = ctx.r1.u32;
  const u32 probes = Load32(base, sp + 84), event = Load32(base, sp + 108), pp = Load32(base, sp + 116);
  const u32 n = std::min<u32>(cxna + cina, 64);
  std::vector<std::vector<u8>> datas(n);
  std::vector<u32> rtts(n, 2);
  {
    std::lock_guard lock(g_mutex);
    for (u32 i = 0; i < cxna && i < n; ++i) {
      if (!apxnkid) break;
      const u32 kp = Load32(base, apxnkid + 4 * i);
      if (!kp) continue;
      u64 kid; Read(base, kp, &kid, 8);
      auto it = g_heard.find(kid);
      if (it != g_heard.end()) { datas[i] = it->second.qos; rtts[i] = std::max<u32>(1, it->second.rttMs / 2); }
    }
  }
  u32 size = 8 + 24 * std::max<u32>(n, 1);
  for (auto& d : datas) size += (u32(d.size()) + 3) & ~3u;
  const u32 q = GuestAlloc(size);
  if (!q) { ctx.r3.u64 = 0x2747; return; }  // WSAENOBUFS
  Zero(base, q, size);
  Store32(base, q, n);
  Store32(base, q + 4, 0);
  u32 data = q + 8 + 24 * std::max<u32>(n, 1);
  for (u32 i = 0; i < n; ++i) {
    const u32 e = q + 8 + 24 * i;
    const u8 flags = 0x01 | 0x02 | (datas[i].empty() ? 0 : 0x08);  // complete, contacted, data
    Store8(base, e, flags);
    Store16(base, e + 2, u16(probes ? probes : 1));
    Store16(base, e + 4, u16(probes ? probes : 1));
    Store16(base, e + 6, u16(datas[i].size()));
    if (!datas[i].empty()) {
      Write(base, data, datas[i].data(), datas[i].size());
      Store32(base, e + 8, data);
      data += (u32(datas[i].size()) + 3) & ~3u;
    }
    Store16(base, e + 12, u16(rtts[i]));
    Store16(base, e + 14, u16(rtts[i]));
    Store32(base, e + 16, 100000000);
    Store32(base, e + 20, 100000000);
  }
  if (pp) Store32(base, pp, q);
  if (event) {
    static const Export setEvent = FindOriginal("__imp__NtSetEvent");
    CallExport(ctx, base, setEvent, {event, 0});
  }
  REXLOG_INFO("[FNC-LAN] QoS lookup of {} address(es) answered", n);
  ctx.r3.u64 = 0;
}
extern "C" REX_FUNC(__imp__NetDll_XNetQosRelease) {
  static const Export original = FindOriginal("__imp__NetDll_XNetQosRelease");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  GuestFree(ctx.r4.u32);
  ctx.r3.u64 = 0;
}

// DirtySock SocketControl('xmap'). The service setup at 826FC8FC copies
// a single wildcard entry into the socket map. EA DNS already returns
// loopback, so match that address exactly and leave peers untouched.
extern "C" void __imp__sub_82713C88(PPCContext&, uint8_t*);
extern "C" void sub_82713C88(PPCContext& ctx, uint8_t* base) {
  const u32 entry = ctx.r6.u32;
  if (ctx.lr == 0x826FC900 && ctx.r4.u32 == 0x786D6170 && ctx.r5.u32 == 1 &&
      Enabled() && entry && !Load32(base, entry) && !Load32(base, entry + 4) &&
      Load32(base, entry + 8) == 0x7F000001) {
    Store32(base, entry, 0x7F000001);
    Store32(base, entry + 4, 0xFFFFFFFF);
    REXLOG_INFO("[FNC-LAN] Restricted EA socket map to loopback");
  }
  __imp__sub_82713C88(ctx, base);
}

// ---- game sockets: one PC, several copies ----------------------------------
// Guest sockaddr_in: u16 family, u16 port (big-endian), 4 address bytes.
namespace {
constexpr u16 kTunnelPort = 3659;
u16 LocalPort(u16 port, int index) {
  return port == kGamePort || port == kTunnelPort ? u16(port + index) : port;
}

struct Redirect {
  u8* base = nullptr; u32 at = 0; u8 saved[8]{};
  // Game traffic to a 10.254.<port> stand-in goes to that copy on 127.0.0.1.
  Redirect(u8* b, u32 to) {
    if (!Enabled() || !to) return;
    u8* p = Host(b, to);
    u32 ina; std::memcpy(&ina, p + 4, 4);
    if (!IsVirtual(ina)) return;
    base = b; at = to;
    std::memcpy(saved, p, 8);
    const u16 port = LocalPort(Load16(b, to + 2), VirtualPort(ina) - kGamePort);
    p[2] = u8(port >> 8); p[3] = u8(port);
    p[4] = 127; p[5] = 0; p[6] = 0; p[7] = 1;
  }
  ~Redirect() { if (base) std::memcpy(Host(base, at), saved, 8); }
};

// Game traffic from another copy on this PC shows as coming from its stand-in.
void FixFrom(u8* base, u32 from) {
  if (!Enabled() || !from) return;
  u8* p = Host(base, from);
  u32 ina; std::memcpy(&ina, p + 4, 4);
  const u16 port = u16((p[2] << 8) | p[3]);
  if (ina != g_ina.load() && ina != htonl(INADDR_LOOPBACK)) return;
  const u16 logical = port >= kTunnelPort ? kTunnelPort : kGamePort;
  const int index = port - logical;
  if (index < 0 || index >= kMaxCopies || index == CopyIndex()) return;
  const u32 v = VirtualFor(u16(kGamePort + index));
  std::memcpy(p + 4, &v, 4);
  p[2] = u8(logical >> 8); p[3] = u8(logical);
}

u32 GuestLastError(PPCContext& ctx, u8* base) {
  static const Export f = FindOriginal("__imp__NetDll_WSAGetLastError");
  return CallExport(ctx, base, f, {});
}
}  // namespace

extern "C" REX_FUNC(__imp__NetDll_bind) {  // (caller, socket, sockaddr*, len)
  static const Export original = FindOriginal("__imp__NetDll_bind");
  const u32 sa = ctx.r5.u32;
  const u32 port = sa ? Load16(base, sa + 2) : 0;
  const bool remap = Enabled() && (port == kGamePort || port == kTunnelPort) && CopyIndex() > 0;
  if (remap) Store16(base, sa + 2, LocalPort(u16(port), CopyIndex()));
  if (original) original(ctx, base);
  if (remap) Store16(base, sa + 2, u16(port));
}
// getsockname(caller, s, sockaddr*, len*): only a stub in the runtime, and
// DirtySock reads its own address and port from it before it talks to a peer.
// Answers with the LAN address and the port the game asked for (the game port
// 1000 even where another copy on this PC really bound 1001).
extern "C" REX_FUNC(__imp__NetDll_getsockname) {
  const u32 s = ctx.r4.u32, sa = ctx.r5.u32, plen = ctx.r6.u32;
  auto sock = REX_KERNEL_OBJECTS()->LookupObject<rex::system::XSocket>(s);
  if (!sock) {
    rex::system::XThread::SetLastError(10038);  // WSAENOTSOCK
    ctx.r3.u64 = 0xFFFFFFFF;
    return;
  }
  sockaddr_in n{};
  int nl = sizeof(n);
  if (::getsockname(SOCKET(sock->native_handle()), reinterpret_cast<sockaddr*>(&n), &nl) != 0) {
    rex::system::XThread::SetLastError(u32(WSAGetLastError()));
    ctx.r3.u64 = 0xFFFFFFFF;
    return;
  }
  u16 port = ntohs(n.sin_port);
  if (Enabled() && port == GamePort()) port = kGamePort;
  if (Enabled() && port == LocalPort(kTunnelPort, CopyIndex())) port = kTunnelPort;
  if (sa) {
    Zero(base, sa, 16);
    Store16(base, sa, 2);  // AF_INET
    Store16(base, sa + 2, port);
    if (n.sin_addr.s_addr == 0 && Enabled()) Write(base, sa + 4, g_xnaddr.data(), 4);
    else Write(base, sa + 4, &n.sin_addr.s_addr, 4);
  }
  if (plen) Store32(base, plen, 16);
  REXLOG_INFO("[FNC-LAN] diag: getsockname socket {:08X} -> port {} (real {}) from {:08X}", s, port,
              ntohs(n.sin_port), u32(ctx.lr));  // DIAG
  ctx.r3.u64 = 0;
}
extern "C" REX_FUNC(__imp__NetDll_sendto) {  // (caller, s, buf, len, flags, to, tolen)
  static const Export original = FindOriginal("__imp__NetDll_sendto");
  if (const u32 to = ctx.r8.u32; to && ctx.r9.u32 >= 16) {  // first packets to each address
    static std::mutex m;
    static std::map<uint64_t, int> sent;
    const u8* p = Host(base, to);
    u32 ina;
    std::memcpy(&ina, p + 4, 4);
    const u16 port = u16((p[2] << 8) | p[3]);
    std::lock_guard lock(m);
    if (sent[(uint64_t(g_diagGen.load()) << 48) | (uint64_t(ina) << 16) | port]++ < 3)
      REXLOG_INFO("[FNC-LAN] diag: game sends {} bytes to {}:{} on socket {:08X} from {:08X}", ctx.r6.u32,
                  fnc_lan::IpText(ina), port, ctx.r4.u32, u32(ctx.lr));
  }
  const u32 to = ctx.r8.u32;
  if (!Enabled() || !to || ctx.r9.u32 < 16 || Load16(base, to) != AF_INET) {
    if (original) original(ctx, base);
    return;
  }
  // XSocket::SendTo assigns big-endian wrappers to native fields, converting
  // the port and IP to host order. Winsock needs both in network byte order.
  auto sock = REX_KERNEL_OBJECTS()->LookupObject<rex::system::XSocket>(ctx.r4.u32);
  if (!sock) {
    rex::system::XThread::SetLastError(WSAENOTSOCK);
    ctx.r3.u64 = 0xFFFFFFFF;
    return;
  }
  Redirect r(base, to);
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  std::memcpy(&dst.sin_port, Host(base, to + 2), 2);
  std::memcpy(&dst.sin_addr.s_addr, Host(base, to + 4), 4);
  int n = ::sendto(SOCKET(sock->native_handle()), reinterpret_cast<const char*>(Host(base, ctx.r5.u32)),
                   int(ctx.r6.u32), int(ctx.r7.u32), reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
  if (n < 0) rex::system::XThread::SetLastError(u32(WSAGetLastError()));
  ctx.r3.u64 = u32(n);
}
extern "C" REX_FUNC(__imp__NetDll_recvfrom) {  // (caller, s, buf, len, flags, from, fromlen*)
  static const Export original = FindOriginal("__imp__NetDll_recvfrom");
  const u32 from = ctx.r8.u32;
  const PPCContext in = ctx;
  if (original) original(ctx, base);
  // Windows reports WSAECONNRESET on a UDP socket after one of its packets hit a
  // closed port; the console never does, and a game drops the peer for it.
  for (int i = 0; i < 4 && original && ctx.r3.u32 == 0xFFFFFFFF && Enabled(); ++i) {
    if (GuestLastError(ctx, base) != 10054) { ctx.r3.u64 = 0xFFFFFFFF; break; }
    ctx = in;
    original(ctx, base);
  }
  if (static_cast<int32_t>(ctx.r3.u32) >= 0) FixFrom(base, from);
}
// Unlike WSARecvFrom this export has no caller argument. Winsock waitAll
// is the inverse of the kernel wait type (WaitAll=0, WaitAny=1).
extern "C" REX_FUNC(__imp__NetDll_WSAWaitForMultipleEvents) {
  const u32 count = ctx.r3.u32, events = ctx.r4.u32, ms = ctx.r6.u32;
  if (!count || count > 64 || !events) {
    rex::system::XThread::SetLastError(87);
    ctx.r3.u64 = 0xFFFFFFFF;
    return;
  }
  auto* handles = reinterpret_cast<rex::be<u32>*>(Host(base, events));
  uint64_t timeout = uint64_t(0) - uint64_t(ms) * 10000;
  u32 result;
  do {
    result = rex::kernel::xboxkrnl::xeNtWaitForMultipleObjectsEx(
        count, handles, ctx.r5.u32 ? 0 : 1, 1, ctx.r7.u32,
        ms == 0xFFFFFFFF ? nullptr : &timeout);
  } while (result == 0x101);  // STATUS_ALERTED
  if (result & 0x80000000u) {
    rex::system::XThread::SetLastError(rex::kernel::xboxkrnl::xeRtlNtStatusToDosError(result));
    result = 0xFFFFFFFF;
  }
  ctx.r3.u64 = result;
}

// Overlapped receives. The runtime's WSARecvFrom never reads anything (it
// always fails) and its WSAGetOverlappedResult is a stub, so DirtySock's socket
// thread never got a packet from the other player. Here a receive that has no
// data yet is parked; a host thread waits on the real sockets, fills the game's
// buffers, records the result in the WSAOVERLAPPED and sets its event.
namespace {
constexpr u32 kStatusPending = 0x103;
struct OverlappedRecv {
  u32 handle = 0;
  SOCKET native = INVALID_SOCKET;
  std::vector<std::pair<u32, u32>> bufs;  // (guest pointer, length)
  u32 from = 0, fromlen = 0, ov = 0, event = 0;
};
std::mutex g_ovMutex;
std::vector<OverlappedRecv> g_ovPending;
std::atomic<bool> g_ovThread{false};

// One datagram (or stream read) into the guest buffers: bytes, or -1 with the
// winsock error in *err.
int ReceiveInto(u8* base, const OverlappedRecv& op, int* err) {
  size_t total = 0;
  for (auto& b : op.bufs) total += b.second;
  std::vector<char> tmp(std::max<size_t>(total, 1));
  sockaddr_in src{};
  int srclen = sizeof(src);
  int n = ::recvfrom(op.native, tmp.data(), int(total), 0, reinterpret_cast<sockaddr*>(&src), &srclen);
  if (n < 0) {
    *err = WSAGetLastError();
    if (*err != WSAEMSGSIZE) return -1;
    n = int(total);  // datagram cut to the buffers, as on the console
  }
  size_t off = 0;
  for (auto& b : op.bufs) {
    if (off >= size_t(n)) break;
    const size_t c = std::min<size_t>(b.second, size_t(n) - off);
    Write(base, b.first, tmp.data() + off, c);
    off += c;
  }
  if (op.from) {
    Zero(base, op.from, 16);
    Store16(base, op.from, 2);  // AF_INET
    Write(base, op.from + 2, &src.sin_port, 2);
    Write(base, op.from + 4, &src.sin_addr.s_addr, 4);
    if (op.fromlen) Store32(base, op.fromlen, 16);
    FixFrom(base, op.from);
  }
  return n;
}

bool Readable(SOCKET s, bool* failed) {
  fd_set r;
  FD_ZERO(&r);
  FD_SET(s, &r);
  timeval tv{0, 0};
  const int k = ::select(0, &r, nullptr, nullptr, &tv);
  *failed = k < 0;
  return k > 0;
}

void CompleteOverlapped(u8* base, const OverlappedRecv& op, u32 status, u32 bytes) {
  static std::atomic<int> logged{0};  // DIAG: the first receives of each match
  static std::atomic<u32> seen{0};
  if (const u32 g = g_diagGen.load(); seen.exchange(g) != g) logged = 0;
  if (logged.fetch_add(1) < 8)
    REXLOG_INFO("[FNC-LAN] diag: overlapped receive done, status {} bytes {}", status, bytes);
  Store32(base, op.ov + 4, bytes);
  Store32(base, op.ov, status);  // 0, or the winsock error
  if (op.event) rex::kernel::xboxkrnl::xeNtSetEvent(op.event, nullptr);
}

void OverlappedThread(u8* base) {
  for (;;) {
    bool idle = true;
    {
      std::lock_guard lock(g_ovMutex);
      for (size_t i = 0; i < g_ovPending.size();) {
        auto& op = g_ovPending[i];
        auto sock = REX_KERNEL_OBJECTS()->LookupObject<rex::system::XSocket>(op.handle);
        bool failed = false;
        if (!sock || SOCKET(sock->native_handle()) != op.native) {
          CompleteOverlapped(base, op, 995, 0);  // WSA_OPERATION_ABORTED: socket closed
        } else if (Readable(op.native, &failed)) {
          int err = 0;
          const int n = ReceiveInto(base, op, &err);
          if (n < 0 && err == WSAEWOULDBLOCK) { ++i; continue; }
          if (n < 0) CompleteOverlapped(base, op, u32(err), 0);
          else CompleteOverlapped(base, op, 0, u32(n));
          idle = false;
        } else if (failed) {
          CompleteOverlapped(base, op, u32(WSAGetLastError()), 0);
        } else {
          ++i;
          continue;
        }
        g_ovPending.erase(g_ovPending.begin() + i);
      }
    }
    if (idle) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}
}  // namespace

// WSARecvFrom(caller, s, bufs, n, recvd*, flags*, from, fromlen*, ov, completion)
extern "C" REX_FUNC(__imp__NetDll_WSARecvFrom) {
  const u32 s = ctx.r4.u32, bufs = ctx.r5.u32, nbufs = ctx.r6.u32, recvd = ctx.r7.u32;
  const u32 flags = ctx.r8.u32;
  const u32 ov = Load32(base, ctx.r1.u32 + 84);
  auto sock = REX_KERNEL_OBJECTS()->LookupObject<rex::system::XSocket>(s);
  if (!sock || !bufs || !nbufs) {
    rex::system::XThread::SetLastError(sock ? 10014 : 10038);  // WSAEFAULT / WSAENOTSOCK
    ctx.r3.u64 = 0xFFFFFFFF;
    return;
  }
  OverlappedRecv op;
  op.handle = s;
  op.native = SOCKET(sock->native_handle());
  for (u32 i = 0; i < nbufs && i < 16; ++i)
    op.bufs.emplace_back(Load32(base, bufs + 8 * i + 4), Load32(base, bufs + 8 * i));
  op.from = ctx.r9.u32;
  op.fromlen = ctx.r10.u32;
  op.ov = ov;
  op.event = ov ? Load32(base, ov + 16) : 0;
  if (flags) Store32(base, flags, 0);
  bool failed = false;
  if (!ov || Readable(op.native, &failed)) {
    int err = 0;
    const int n = ReceiveInto(base, op, &err);
    if (n < 0) {
      if (!ov || err != WSAEWOULDBLOCK) {
        rex::system::XThread::SetLastError(u32(err));
        ctx.r3.u64 = 0xFFFFFFFF;
        return;
      }
    } else {
      if (recvd) Store32(base, recvd, u32(n));
      if (ov) CompleteOverlapped(base, op, 0, u32(n));
      ctx.r3.u64 = 0;
      return;
    }
  }
  // Nothing there yet: finish it later.
  Store32(base, ov, kStatusPending);
  Store32(base, ov + 4, 0);
  if (op.event) rex::kernel::xboxkrnl::xeNtClearEvent(op.event);
  {
    std::lock_guard lock(g_ovMutex);
    g_ovPending.push_back(std::move(op));
  }
  if (!g_ovThread.exchange(true)) std::thread(OverlappedThread, base).detach();
  rex::system::XThread::SetLastError(997);  // WSA_IO_PENDING
  ctx.r3.u64 = 0xFFFFFFFF;
}

// WSAGetOverlappedResult(caller, s, ov, transferred*, wait, flags*) -> BOOL
extern "C" REX_FUNC(__imp__NetDll_WSAGetOverlappedResult) {
  const u32 ov = ctx.r5.u32, transferred = ctx.r6.u32, wait = ctx.r7.u32, flags = ctx.r8.u32;
  if (!ov) {
    rex::system::XThread::SetLastError(10014);
    ctx.r3.u64 = 0;
    return;
  }
  u32 status = Load32(base, ov);
  if (status == kStatusPending && wait) {
    if (const u32 ev = Load32(base, ov + 16)) {
      rex::be<uint32_t> h = ev;
      while (Load32(base, ov) == kStatusPending &&
             rex::kernel::xboxkrnl::xeNtWaitForMultipleObjectsEx(1, &h, 1, 1, 0, nullptr) == 0x101) {
      }
    }
    status = Load32(base, ov);
  }
  if (status == kStatusPending) {
    rex::system::XThread::SetLastError(996);  // WSA_IO_INCOMPLETE
    ctx.r3.u64 = 0;
    return;
  }
  if (transferred) Store32(base, transferred, Load32(base, ov + 4));
  if (flags) Store32(base, flags, 0);
  if (status != 0) {
    rex::system::XThread::SetLastError(status);
    ctx.r3.u64 = 0;
    return;
  }
  ctx.r3.u64 = 1;
}

// Leaderboards. XamUserCreateStatsEnumerator(title, type, pivot, rows, n specs,
// specs*, cb*, handle*): one page, which XamEnumerate hands over empty (no
// stats are kept on the LAN).
extern "C" REX_FUNC(__imp__XamUserCreateStatsEnumerator) {
  static const Export original = FindOriginal("__imp__XamUserCreateStatsEnumerator");
  if (!Enabled()) { if (original) original(ctx, base); return; }
  const u32 ns = ctx.r7.u32, specs = ctx.r8.u32, pcb = ctx.r9.u32, ph = ctx.r10.u32;
  if (!ns || ns > 16 || !specs || !ph) { ctx.r3.u64 = 87; return; }
  u32 handle;
  {
    std::lock_guard lock(g_enumMutex);
    handle = kEnumHandleBase + (g_nextEnum++ & 0xFFFF);
    g_enums[handle] = false;
  }
  if (pcb) Store32(base, pcb, 8 + 16 * ns);
  Store32(base, ph, handle);
  ctx.r3.u64 = 0;
}
extern "C" REX_FUNC(__imp__XamEnumerate) {
  static const Export original = FindOriginal("__imp__XamEnumerate");
  const u32 handle = ctx.r3.u32, pitems = ctx.r7.u32, ov = ctx.r8.u32;
  {
    std::lock_guard lock(g_enumMutex);
    if (!g_enums.count(handle)) {
      if (original) original(ctx, base);
      LogOnce("Enumerate", handle, 0, ctx.r3.u32);
      return;
    }
  }
  const u32 status = 0x12;  // ERROR_NO_MORE_FILES: no rows
  if (pitems) Store32(base, pitems, 0);
  if (ov) {
    CompleteOverlapped(ctx, base, ov, status, 0);
    ctx.r3.u64 = 997;  // ERROR_IO_PENDING; already complete
    return;
  }
  ctx.r3.u64 = status;
}
// Closing one of our enumerators: they are not the runtime's handles.
extern "C" REX_FUNC(__imp__NtClose) {
  static const Export original = FindOriginal("__imp__NtClose");
  if ((ctx.r3.u32 & 0xFFFF0000u) == kEnumHandleBase) {
    std::lock_guard lock(g_enumMutex);
    if (g_enums.erase(ctx.r3.u32)) { ctx.r3.u64 = 0; return; }
  }
  if (original) original(ctx, base);
}

// XStringVerify (the game's wrapper sub_82CC5E28: title, locale, n strings,
// strings, cb results, results, XOVERLAPPED*). There is no LIVE string service;
// every string passes. In Blitz, left unanswered, the game retried every frame
// during a match, leaking a request each time until it ran out of memory.
extern "C" REX_FUNC(sub_82CC5E28) {
  if (!Enabled()) { __imp__sub_82CC5E28(ctx, base); return; }
  const u32 n = ctx.r5.u32 & 0xFFFF, cb = ctx.r7.u32, results = ctx.r8.u32, ov = ctx.r9.u32;
  if (!results || cb < 6 + 4 * n) { ctx.r3.u64 = 122; return; }
  // STRING_VERIFY_RESPONSE, packed: {u16 count, HRESULT* results} then the HRESULTs
  Zero(base, results, 6 + 4 * n);
  Store16(base, results, u16(n));
  Store32(base, results + 2, results + 6);
  if (!ov) { ctx.r3.u64 = 0; return; }
  CompleteOverlapped(ctx, base, ov, 0, 0);
  ctx.r3.u64 = 997;  // ERROR_IO_PENDING; already complete
}

// The game's QueryPerformanceCounter (sub_82C62B98) reads the time base. Blitz's
// copy of it (the same code) is read by a millisecond clock that treats a value
// that has not moved since the last read as a counter wrap, adding 2^32 ticks:
// every network wait then times out at once ("This game session is no longer
// available" mid-match). On the console the time base always moves between two
// reads; here two quick reads can return the same value. Keep it strictly rising.
extern "C" REX_FUNC(sub_82C62B98) {
  const u32 out = ctx.r3.u32;
  __imp__sub_82C62B98(ctx, base);
  static std::atomic<u64> last{0};
  u64 value = Load64(base, out);
  u64 prev = last.load();
  for (;;) {
    const u64 next = value > prev ? value : prev + 1;
    if (last.compare_exchange_weak(prev, next)) {
      value = next;
      break;
    }
  }
  Store64(base, out, value);
}
