// FNC Reborn - stand-in for EA's online service (Blaze), for LAN play.
//
// Fight Night Champion plays online through EA's Blaze servers, found through
// gosredirector.ea.com, not through Xbox LIVE matchmaking alone. Those servers
// are gone. With LAN play on, one copy of the game on the network answers in
// their place (fnc_lan_ea_server says which), and every copy's game goes online
// through it, as consoles did through EA's: see "the stand-in" below.
//
// Work in progress: what the game sends and is sent is logged ([FNC-BLAZE]).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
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
#include <windows.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/system/xthread.h>

#include "fnc_blaze.h"
#include "fnc_lan.h"
#ifdef FNC_TU2
#include "fnc_dlc.h"
#endif

REXCVAR_DEFINE_BOOL(fnc_lan_shared_profiles, false, "Game",
                    "Store LAN server records one directory up for sibling game installs.");

REXCVAR_DEFINE_STRING(fnc_lan_ea_server, "auto", "Game",
                      "LAN play: which copy of the game runs the stand-in for EA's online service that every "
                      "player uses. auto: the first to go online; this_pc: this one; other_pc: only use one "
                      "found on the network (or at fnc_lan_peers)");

namespace {
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using Export = void (*)(PPCContext&, u8*);

Export FindOriginal(const char* name) {
  for (const char* dll : {"rexruntime.dll", "rexxam.dll", "rexkernel.dll"})
    if (HMODULE m = GetModuleHandleA(dll))
      if (auto p = GetProcAddress(m, name)) return reinterpret_cast<Export>(p);
  return nullptr;
}

inline u8* Host(u8* base, u32 a) { return base + a + (a >= 0xE0000000u ? 0x1000u : 0u); }
u32 Load32(u8* base, u32 a) { u32 v; std::memcpy(&v, Host(base, a), 4); return __builtin_bswap32(v); }
u16 Load16(u8* base, u32 a) { u16 v; std::memcpy(&v, Host(base, a), 2); return __builtin_bswap16(v); }
void Store32(u8* base, u32 a, u32 v) { v = __builtin_bswap32(v); std::memcpy(Host(base, a), &v, 4); }

std::string GuestString(u8* base, u32 a, size_t max = 256) {
  if (!a) return {};
  const char* s = reinterpret_cast<const char*>(Host(base, a));
  return std::string(s, strnlen(s, max));
}

std::string Hex(const u8* p, size_t n, size_t max = 96) {
  std::string s;
  char t[4];
  for (size_t i = 0; i < n && i < max; ++i) { std::snprintf(t, sizeof t, "%02X", p[i]); s += t; }
  if (n > max) s += "...";
  return s;
}

bool IsEaHost(const std::string& h) {
  const std::string suffix = "ea.com";
  return h.size() >= suffix.size() && h.compare(h.size() - suffix.size(), suffix.size(), suffix) == 0;
}

u32 CallExport(PPCContext& ctx, u8* base, Export f, std::initializer_list<uint64_t> args) {
  if (!f) return 0xFFFFFFFF;
  const PPCContext saved = ctx;
  uint64_t* regs[] = {&ctx.r3.u64, &ctx.r4.u64, &ctx.r5.u64, &ctx.r6.u64};
  size_t i = 0;
  for (auto a : args) *regs[i++] = a;
  f(ctx, base);
  const u32 r = ctx.r3.u32;
  ctx = saved;
  return r;
}

// ---- Blaze wire format ------------------------------------------------------
// A packet: u16 length, u16 component, u16 command, u16 error, u16 type (0x0000
// request, 0x1000 reply, 0x2000 notification, 0x3000 error reply; 0x0010 adds a
// u16 of high length bits), u16 id, then the body in TDF: fields of a 3-byte tag
// (four 6-bit characters), a type byte and the value.
enum TdfType : u8 { kInt = 0, kString = 1, kBlob = 2, kStruct = 3, kList = 4, kMap = 5, kUnion = 6, kIntList = 7,
                    kObjType = 8, kObjId = 9, kFloat = 10 };

std::string TagName(const u8* t) {
  const u32 v = (u32(t[0]) << 16) | (u32(t[1]) << 8) | t[2];
  std::string s;
  for (int i = 0; i < 4; ++i) {
    const char c = char(((v >> (18 - 6 * i)) & 0x3F) + 0x20);
    if (c != ' ') s += c;
  }
  return s;
}

// Reads TDF into text for the log ("TAG=value TAG{...}").
struct TdfReader {
  const u8* p;
  const u8* end;
  bool ok = true;

  int64_t Varint() {
    if (p >= end) { ok = false; return 0; }
    u8 b = *p++;
    const bool neg = b & 0x40;
    uint64_t v = b & 0x3F;
    int shift = 6;
    while ((b & 0x80) && p < end && shift < 64) {
      b = *p++;
      v |= uint64_t(b & 0x7F) << shift;
      shift += 7;
    }
    if (b & 0x80) ok = false;
    return neg ? int64_t(0ULL - v) : int64_t(v);
  }

  std::string Value(u8 type, int depth) {
    char t[64];
    switch (type) {
      case kInt: { const int64_t v = Varint(); std::snprintf(t, sizeof t, "%lld", (long long)v); return t; }
      case kString: case kBlob: {
        const int64_t n = Varint();
        if (n < 0 || n > end - p) { ok = false; return "?"; }
        std::string v(reinterpret_cast<const char*>(p), size_t(n));
        p += n;
        if (type == kString) { if (!v.empty() && v.back() == 0) v.pop_back(); return "\"" + v + "\""; }
        return "blob[" + std::to_string(n) + "]";
      }
      case kStruct: return "{" + Fields(depth + 1, true) + "}";
      case kList: {
        if (p >= end) { ok = false; return "?"; }
        const u8 et = *p++;
        const int64_t n = Varint();
        std::string v = "[";
        for (int64_t i = 0; i < n && ok && i < 64; ++i) { if (i) v += ","; v += Value(et, depth); }
        return v + "]";
      }
      case kMap: {
        if (p + 2 > end) { ok = false; return "?"; }
        const u8 kt = *p++, vt = *p++;
        const int64_t n = Varint();
        std::string v = "<";
        for (int64_t i = 0; i < n && ok && i < 512; ++i) {
          if (i) v += ",";
          v += Value(kt, depth);
          v += ":";
          v += Value(vt, depth);
        }
        return v + ">";
      }
      case kUnion: {
        if (p >= end) { ok = false; return "?"; }
        const u8 member = *p++;
        if (member == 0x7F) return "union()";
        if (p + 4 > end) { ok = false; return "?"; }
        const std::string tag = TagName(p);
        const u8 ft = p[3];
        p += 4;
        return "union" + std::to_string(member) + "(" + tag + "=" + Value(ft, depth) + ")";
      }
      case kIntList: {
        const int64_t n = Varint();
        std::string v = "i[";
        for (int64_t i = 0; i < n && ok && i < 64; ++i) { if (i) v += ","; v += std::to_string(Varint()); }
        return v + "]";
      }
      case kObjType: { const int64_t a = Varint(), b = Varint(); return "type(" + std::to_string(a) + "/" + std::to_string(b) + ")"; }
      case kObjId: {
        const int64_t a = Varint(), b = Varint(), c = Varint();
        return "id(" + std::to_string(a) + "/" + std::to_string(b) + "/" + std::to_string(c) + ")";
      }
      case kFloat: {
        if (p + 4 > end) { ok = false; return "?"; }
        u32 bits = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        p += 4;
        float f;
        std::memcpy(&f, &bits, 4);
        std::snprintf(t, sizeof t, "%g", f);
        return t;
      }
    }
    ok = false;
    return "type" + std::to_string(type) + "?";
  }

  // Fields up to the end, or (nested) up to the 0 that closes a struct.
  std::string Fields(int depth, bool nested) {
    std::string s;
    while (ok && p < end) {
      if (nested && *p == 0) { ++p; return s; }
      if (p + 4 > end) { ok = false; break; }
      const std::string tag = TagName(p);
      const u8 type = p[3];
      p += 4;
      if (!s.empty()) s += " ";
      s += tag + "=" + Value(type, depth);
      if (depth > 12) { ok = false; break; }
    }
    if (nested) ok = false;
    return s;
  }
};

std::string DescribeTdf(const std::vector<u8>& body) {
  TdfReader r{body.data(), body.data() + body.size()};
  std::string s = r.Fields(0, false);
  if (!r.ok) s += " (unparsed: " + Hex(body.data(), body.size(), 128) + ")";
  return s;
}

// Writes TDF.
struct Tdf {
  std::vector<u8> out;

  void Varint(int64_t v) {
    uint64_t a = v < 0 ? uint64_t(-v) : uint64_t(v);
    u8 b = u8(a & 0x3F) | (v < 0 ? 0x40 : 0);
    a >>= 6;
    if (a) b |= 0x80;
    out.push_back(b);
    while (a) {
      b = u8(a & 0x7F);
      a >>= 7;
      if (a) b |= 0x80;
      out.push_back(b);
    }
  }
  void Tag(const char* tag, u8 type) {
    u32 v = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = tag[i] ? tag[i] : ' ';
      v |= u32((c - 0x20) & 0x3F) << (18 - 6 * i);
      if (!tag[i]) { for (int j = i + 1; j < 4; ++j) v |= 0u; break; }
    }
    out.push_back(u8(v >> 16));
    out.push_back(u8(v >> 8));
    out.push_back(u8(v));
    out.push_back(type);
  }
  void RawString(const std::string& v) {
    Varint(int64_t(v.size() + 1));
    out.insert(out.end(), v.begin(), v.end());
    out.push_back(0);
  }
  Tdf& Int(const char* tag, int64_t v) { Tag(tag, kInt); Varint(v); return *this; }
  Tdf& Str(const char* tag, const std::string& v) { Tag(tag, kString); RawString(v); return *this; }
  Tdf& Blob(const char* tag, const std::vector<u8>& v) {
    Tag(tag, kBlob);
    Varint(int64_t(v.size()));
    out.insert(out.end(), v.begin(), v.end());
    return *this;
  }
  Tdf& Begin(const char* tag) { Tag(tag, kStruct); return *this; }
  Tdf& End() { out.push_back(0); return *this; }
  // A union holding one struct member: Union(tag, member, "VALU") ... End().
  Tdf& UnionStruct(const char* tag, u8 member, const char* field) {
    Tag(tag, kUnion);
    out.push_back(member);
    Tag(field, kStruct);
    return *this;
  }
  Tdf& UnionEmpty(const char* tag) { Tag(tag, kUnion); out.push_back(0x7F); return *this; }
  // A list of unions that each hold one struct member: ListUnions(tag, n), then
  // for each element UnionItem(member, "VALU"), its fields and End().
  Tdf& ListUnions(const char* tag, size_t n) {
    Tag(tag, kList);
    out.push_back(kUnion);
    Varint(int64_t(n));
    return *this;
  }
  Tdf& UnionItem(u8 member, const char* field) {
    out.push_back(member);
    Tag(field, kStruct);
    return *this;
  }
  Tdf& IntList(const char* tag, const std::vector<int64_t>& v) {
    Tag(tag, kIntList);
    Varint(int64_t(v.size()));
    for (auto x : v) Varint(x);
    return *this;
  }
  Tdf& ListInts(const char* tag, const std::vector<int64_t>& v) {
    Tag(tag, kList);
    out.push_back(kInt);
    Varint(int64_t(v.size()));
    for (auto x : v) Varint(x);
    return *this;
  }
  Tdf& ListStrings(const char* tag, const std::vector<std::string>& v) {
    Tag(tag, kList);
    out.push_back(kString);
    Varint(int64_t(v.size()));
    for (auto& x : v) RawString(x);
    return *this;
  }
  // A list of structs: ListStructs(tag, n), then each element's fields and End().
  Tdf& ListStructs(const char* tag, size_t n) {
    Tag(tag, kList);
    out.push_back(kStruct);
    Varint(int64_t(n));
    return *this;
  }
  Tdf& MapIntStr(const char* tag, const std::vector<std::pair<int64_t, std::string>>& v) {
    Tag(tag, kMap);
    out.push_back(kInt);
    out.push_back(kString);
    Varint(int64_t(v.size()));
    for (auto& [k, x] : v) { Varint(k); RawString(x); }
    return *this;
  }
  Tdf& MapStrStr(const char* tag, const std::vector<std::pair<std::string, std::string>>& v) {
    Tag(tag, kMap);
    out.push_back(kString);
    out.push_back(kString);
    Varint(int64_t(v.size()));
    for (auto& [k, x] : v) { RawString(k); RawString(x); }
    return *this;
  }
  Tdf& ObjType(const char* tag, int64_t a, int64_t b) { Tag(tag, kObjType); Varint(a); Varint(b); return *this; }
  Tdf& ObjId(const char* tag, int64_t a, int64_t b, int64_t c) {
    Tag(tag, kObjId);
    Varint(a);
    Varint(b);
    Varint(c);
    return *this;
  }
};

struct Packet {
  u16 component = 0, command = 0, error = 0, type = 0, id = 0;
  std::vector<u8> body;
};

std::vector<u8> Encode(const Packet& pk) {
  std::vector<u8> out;
  const size_t n = pk.body.size();
  const bool big = n > 0xFFFF;
  auto put16 = [&](u32 v) { out.push_back(u8(v >> 8)); out.push_back(u8(v)); };
  put16(u32(n & 0xFFFF));
  put16(pk.component);
  put16(pk.command);
  put16(pk.error);
  put16(u32(pk.type | (big ? 0x10 : 0)));
  put16(pk.id);
  if (big) put16(u32(n >> 16));
  out.insert(out.end(), pk.body.begin(), pk.body.end());
  return out;
}

// ---- the stand-in -------------------------------------------------------------
// One copy of the game on the network runs the stand-in, on TCP port
// fnc_lan_discovery_port (14350), and every copy's game uses that one, as all
// consoles used EA's servers: EA's host names resolve to 127.0.0.1, and the
// game's connections to EA's ports there are sent on to it. fnc_lan_ea_server
// says which copy runs it; copies find it through LAN discovery (fnc_lan.cpp).
using Clock = std::chrono::steady_clock;
constexpr u32 kLoopback = 0x0100007F;  // 127.0.0.1, network order
constexpr u16 kMainPort = 10041;       // the main server's port, as the redirector names it

int64_t NowSeconds() { return int64_t(std::time(nullptr)); }

// A signed-in player as the stand-in sees them.
struct Player {
  int64_t xuid = 0;
  int64_t blaze_id = 0;
  std::string name;
  std::vector<u8> xddr;  // the XNADDR the game gives for itself when it looks for a match
};

struct Connection {
  SOCKET s;
  u32 peer_ip = 0;  // network order
  std::mutex send_mutex;
  bool signed_in = false;
  bool owc = false;  // Only accessed by this connection's request thread.
  Player player;
  bool Send(const Packet& pk) {
    REXLOG_INFO("[FNC-BLAZE] -> {:#x}/{:#x} type {:#x} id {}: {}", pk.component, pk.command, pk.type, pk.id,
                DescribeTdf(pk.body));
    const auto bytes = Encode(pk);
    std::lock_guard l(send_mutex);
    size_t off = 0;
    while (off < bytes.size()) {
      const int n = send(s, reinterpret_cast<const char*>(bytes.data() + off), int(bytes.size() - off), 0);
      if (n <= 0) return false;
      off += size_t(n);
    }
    return true;
  }
};

const char* ComponentName(u16 c) {
  switch (c) {
    case 0x0001: return "Authentication";
    case 0x0004: return "GameManager";
    case 0x0005: return "Redirector";
    case 0x0006: return "Playgroups";
    case 0x0007: return "Stats";
    case 0x0009: return "Util";
    case 0x000A: return "CensusData";
    case 0x000B: return "Clubs";
    case 0x000C: return "GameReportingLegacy";
    case 0x000E: return "Mail";
    case 0x000F: return "Messaging";
    case 0x0014: return "Locker";
    case 0x0015: return "Rooms";
    case 0x0019: return "AssociationLists";
    case 0x001C: return "GameReporting";
    case 0x0865: return "ContentPush";
    case 0x08C9: return "OSDKSettings";
    case 0x08CA: return "OsdkDynamicMessaging";
    case 0x08D6: return "OsdkTicker2";
    case 0x7802: return "UserSessions";
  }
  return "?";
}

bool HandleRequest(Connection& c, const Packet& req);
void LeaveGames(Connection& c);  // a player's connection has closed

std::mutex g_conn_mutex;
std::set<Connection*> g_connections;

std::atomic<int> g_host_port{0};      // TCP port this copy runs the stand-in on, 0 if it doesn't
std::atomic<int64_t> g_host_since{0};

uint32_t SignedIn() {
  std::lock_guard l(g_conn_mutex);
  uint32_t n = 0;
  for (auto* c : g_connections) n += c->signed_in ? 1 : 0;
  return n;
}

void ServeClient(SOCKET sock, u32 peer_ip) {
  Connection c{sock, peer_ip};
  {
    std::lock_guard l(g_conn_mutex);
    g_connections.insert(&c);
  }
  std::vector<u8> buf;
  std::vector<u8> chunk(65536);
  for (;;) {
    const int n = recv(sock, reinterpret_cast<char*>(chunk.data()), int(chunk.size()), 0);
    if (n <= 0) break;
    buf.insert(buf.end(), chunk.begin(), chunk.begin() + n);
    for (;;) {
      if (buf.size() < 12) break;
      const u16 type = u16((buf[8] << 8) | buf[9]);
      const size_t head = (type & 0x10) ? 14 : 12;
      if (buf.size() < head) break;
      size_t len = size_t((buf[0] << 8) | buf[1]);
      if (type & 0x10) len |= size_t((buf[12] << 8) | buf[13]) << 16;
      if (buf.size() < head + len) break;
      Packet pk;
      pk.component = u16((buf[2] << 8) | buf[3]);
      pk.command = u16((buf[4] << 8) | buf[5]);
      pk.error = u16((buf[6] << 8) | buf[7]);
      pk.type = u16(type & ~0x10);
      pk.id = u16((buf[10] << 8) | buf[11]);
      pk.body.assign(buf.begin() + head, buf.begin() + head + len);
      buf.erase(buf.begin(), buf.begin() + head + len);
      REXLOG_INFO("[FNC-BLAZE] <- {} {:#x}/{:#x} type {:#x} id {}: {}", ComponentName(pk.component), pk.component,
                  pk.command, pk.type, pk.id, DescribeTdf(pk.body));
      HandleRequest(c, pk);
    }
    if (buf.size() > (1u << 24)) break;
  }
  LeaveGames(c);
  {
    std::lock_guard l(g_conn_mutex);
    g_connections.erase(&c);
  }
  REXLOG_INFO("[FNC-BLAZE] {}'s connection closed{}", fnc_lan::IpText(peer_ip),
              c.signed_in ? " (" + c.player.name + ")" : std::string());
  closesocket(sock);
}

// Runs the stand-in on this copy for the network. False if the port is taken
// (another copy on this PC runs it, or another program has the port).
bool StartHosting() {
  static std::mutex m;
  std::lock_guard l(m);
  if (g_host_port.load()) return true;
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  const int port = fnc_lan::DiscoveryPort();
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  a.sin_port = htons(u16(port));
  if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(s, 16) != 0) {
    REXLOG_INFO("[FNC-BLAZE] can't run the EA stand-in on TCP port {} ({})", port, WSAGetLastError());
    closesocket(s);
    return false;
  }
  g_host_since = NowSeconds();
  g_host_port = port;
  REXLOG_INFO("[FNC-BLAZE] this copy runs the EA stand-in for the network, TCP port {}", port);
  std::thread([s] {
    for (;;) {
      sockaddr_in from{};
      int fl = sizeof from;
      SOCKET c = accept(s, reinterpret_cast<sockaddr*>(&from), &fl);
      if (c == INVALID_SOCKET) return;
      const BOOL one = TRUE;
      setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
      REXLOG_INFO("[FNC-BLAZE] {} connects to the stand-in", fnc_lan::IpText(from.sin_addr.s_addr));
      std::thread(ServeClient, c, u32(from.sin_addr.s_addr)).detach();
    }
  }).detach();
  return true;
}

// Which stand-in this copy's game uses: chosen when the game looks up EA's
// redirector, and kept for the connections that follow.
struct Target {
  u32 ip = 0;  // network order
  u16 port = 0;
};
std::mutex g_target_mutex;  // held while the network is asked (up to 600 ms)
Target g_target;
bool g_target_chosen = false;
std::string g_target_mode;  // the fnc_lan_ea_server setting the choice was made with
std::mutex g_status_mutex;
std::string g_where;  // for the options menu

Target ChooseServer(bool fresh) {
  std::lock_guard l(g_target_mutex);
  const std::string mode = REXCVAR_GET(fnc_lan_ea_server);
  // Keep the choice for the connections that follow, unless none was found
  // (look again: the other PC may be up now) or the setting changed since.
  if (!fresh && g_target_chosen && g_target.port && mode == g_target_mode) return g_target;
  Target t;
  if (mode == "this_pc") {
    // If the port is taken, another copy on this PC runs it: use that one.
    t = {kLoopback, u16(StartHosting() ? g_host_port.load() : fnc_lan::DiscoveryPort())};
  } else {
    auto found = fnc_lan::FindEaServers(std::chrono::milliseconds(600));
    if (g_host_port.load())
      found.push_back({kLoopback, u16(g_host_port.load()), fnc_lan::InstanceId(), g_host_since.load(), SignedIn()});
    for (auto& e : found)
      REXLOG_INFO("[FNC-BLAZE] EA stand-in at {}:{}, running since {}, {} signed in", fnc_lan::IpText(e.ip), e.port,
                  e.since, e.players);
    if (!found.empty()) {
      // The one running longest, so that every copy picks the same.
      const auto best = std::min_element(found.begin(), found.end(), [](const auto& a, const auto& b) {
        return a.since != b.since ? a.since < b.since : a.instance < b.instance;
      });
      t = {best->ip, best->port};
    } else if (mode != "other_pc" && StartHosting()) {
      t = {kLoopback, u16(g_host_port.load())};
    }
  }
  g_target = t;
  g_target_chosen = true;
  g_target_mode = mode;
  std::string where;
  if (!t.port) where = mode == "other_pc" ? "None found on your network" : "None: TCP port " +
                           std::to_string(fnc_lan::DiscoveryPort()) + " is taken";
  else if (t.ip == kLoopback && t.port == g_host_port.load()) where = "This PC";
  else if (t.ip == kLoopback) where = "Another copy on this PC";
  else where = "The PC at " + fnc_lan::IpText(t.ip);
  {
    std::lock_guard s(g_status_mutex);
    g_where = where;
  }
  REXLOG_INFO("[FNC-BLAZE] EA's service for this game: {} ({}:{})", where, fnc_lan::IpText(t.ip), t.port);
  return t;
}

// The ports the game connects to EA on: the redirector's (gosredirector.ea.com)
// and the main server's, which the stand-in's redirector names.
bool IsEaPort(u16 port) { return port == kMainPort || (port >= 42100 && port < 42200); }

// Sockets the game opened to the stand-in, for logging what it sends.
std::mutex g_sock_mutex;
std::map<u32, std::pair<u32, u16>> g_ours;  // guest socket -> the address the game asked for (big-endian ip, port)
bool Ours(u32 s) { std::lock_guard l(g_sock_mutex); return g_ours.count(s) != 0; }

}  // namespace

// XNetDnsLookup(caller, const char* host, event, XNDNS** out). XNDNS {i32 status,
// u32 count, IN_ADDR addrs[8]}. The runtime fails every lookup; EA's names
// resolve to this PC.
extern "C" REX_FUNC(__imp__NetDll_XNetDnsLookup) {
  static const Export original = FindOriginal("__imp__NetDll_XNetDnsLookup");
  const std::string host = GuestString(base, ctx.r4.u32);
  const u32 event = ctx.r5.u32, pdns = ctx.r6.u32;
  REXLOG_INFO("[FNC-BLAZE] DNS lookup '{}'", host);
  if (!fnc_lan::Enabled() || !IsEaHost(host) || !pdns) {
    if (original) original(ctx, base);
    return;
  }
  // Looking up the redirector starts a connection to EA: find the stand-in to use now.
  if (host.find("redirector") != std::string::npos) ChooseServer(true);
  auto* mem = rex::system::kernel_memory();
  const u32 dns = mem->SystemHeapAlloc(40);
  std::memset(Host(base, dns), 0, 40);
  Store32(base, dns, 0);
  Store32(base, dns + 4, 1);
  const u8 ip[4] = {127, 0, 0, 1};
  std::memcpy(Host(base, dns + 8), ip, 4);
  Store32(base, pdns, dns);
  if (event) {
    static const Export setEvent = FindOriginal("__imp__NtSetEvent");
    CallExport(ctx, base, setEvent, {event, 0});
  }
  ctx.r3.u64 = 0;
}

// XNetServerToInAddr(caller, ina, service id, IN_ADDR* out): the address of an
// Xbox LIVE service provider (LSP). Here the address is used as it is.
extern "C" REX_FUNC(__imp__NetDll_XNetServerToInAddr) {
  const u32 ina = ctx.r4.u32, service = ctx.r5.u32, out = ctx.r6.u32;
  REXLOG_INFO("[FNC-BLAZE] XNetServerToInAddr {:08X} service {:08X}", ina, service);
  if (out) Store32(base, out, ina);
  ctx.r3.u64 = 0;
}

// connect(caller, socket, sockaddr*, len). Guest sockaddr_in: u16 family,
// u16 port, 4 address bytes (all big-endian).
extern "C" REX_FUNC(__imp__NetDll_connect) {
  static const Export original = FindOriginal("__imp__NetDll_connect");
  const u32 sock = ctx.r4.u32, sa = ctx.r5.u32;
  u16 port = 0;
  u8 ip[4] = {};
  if (sa) {
    port = Load16(base, sa + 2);
    std::memcpy(ip, Host(base, sa + 4), 4);
  }
  const bool to_standin = sa && ip[0] == 127 && fnc_lan::Enabled() && IsEaPort(port);
  Target t;
  if (to_standin) {
    // Sent on to the stand-in in use; none found: refused, as EA's would be.
    t = ChooseServer(false);
    if (t.port) {
      const u16 p = __builtin_bswap16(t.port);
      std::memcpy(Host(base, sa + 2), &p, 2);
      std::memcpy(Host(base, sa + 4), &t.ip, 4);
    }
  }
  if (original) original(ctx, base);
  if (to_standin) {
    const u16 p = __builtin_bswap16(port);
    std::memcpy(Host(base, sa + 2), &p, 2);
    std::memcpy(Host(base, sa + 4), ip, 4);
    // A non-blocking connect is still in progress: the console says
    // WSAEWOULDBLOCK, which DirtySock waits on; the runtime passes on a
    // translated status that DirtySock takes as a failure.
    if (int32_t(ctx.r3.u32) == -1) rex::system::XThread::SetLastError(10035);
    u32 ip_be;
    std::memcpy(&ip_be, ip, 4);
    std::lock_guard l(g_sock_mutex);
    g_ours[sock] = {ip_be, port};
  }
  REXLOG_INFO("[FNC-BLAZE] connect socket {:X} to {}.{}.{}.{}:{}{}{}:{} -> {:X}", sock, ip[0], ip[1], ip[2], ip[3],
              port, to_standin ? " (EA) sent to " : "", to_standin ? fnc_lan::IpText(t.ip) : "", t.port, ctx.r3.u32);
}

// getpeername(caller, socket, sockaddr*, int* len): a stub in the runtime;
// DirtySock asks it to see that a connect has finished.
extern "C" REX_FUNC(__imp__NetDll_getpeername) {
  static const Export original = FindOriginal("__imp__NetDll_getpeername");
  const u32 sock = ctx.r4.u32, sa = ctx.r5.u32, plen = ctx.r6.u32;
  std::pair<u32, u16> peer{};
  bool known;
  {
    std::lock_guard l(g_sock_mutex);
    auto it = g_ours.find(sock);
    known = it != g_ours.end();
    if (known) peer = it->second;
  }
  if (!known || !sa) { if (original) original(ctx, base); return; }
  std::memset(Host(base, sa), 0, 16);
  const u16 family = __builtin_bswap16(u16(AF_INET)), port = __builtin_bswap16(peer.second);
  std::memcpy(Host(base, sa), &family, 2);
  std::memcpy(Host(base, sa + 2), &port, 2);
  std::memcpy(Host(base, sa + 4), &peer.first, 4);
  if (plen) Store32(base, plen, 16);
  ctx.r3.u64 = 0;
}

// getsockopt(caller, socket, level, name, char* value, int* len): a stub in the
// runtime. For a stand-in socket, SO_ERROR is 0 (connected) and other options 0.
extern "C" REX_FUNC(__imp__NetDll_getsockopt) {
  static const Export original = FindOriginal("__imp__NetDll_getsockopt");
  const u32 sock = ctx.r4.u32, level = ctx.r5.u32, name = ctx.r6.u32, value = ctx.r7.u32, plen = ctx.r8.u32;
  static std::atomic<int> logged{8};
  if (logged.fetch_sub(1) > 0)
    REXLOG_INFO("[FNC-BLAZE] getsockopt socket {:X} level {:#x} option {:#x}{}", sock, level, name,
                Ours(sock) ? " (the EA stand-in)" : "");
  if (!Ours(sock) || !value) { if (original) original(ctx, base); return; }
  const u32 len = plen ? Load32(base, plen) : 4;
  std::memset(Host(base, value), 0, std::min<u32>(len, 16));
  if (plen) Store32(base, plen, std::min<u32>(len, 4));
  ctx.r3.u64 = 0;
}

// select(caller, nfds, read, write, except, timeout): logged for stand-in sockets.
extern "C" REX_FUNC(__imp__NetDll_select) {
  static const Export original = FindOriginal("__imp__NetDll_select");
  const u32 rd = ctx.r5.u32, wr = ctx.r6.u32, ex = ctx.r7.u32;
  auto first = [&](u32 set) { return set && Load32(base, set) ? Load32(base, set + 4) : 0u; };
  const u32 sock = first(wr) ? first(wr) : first(rd);
  const bool ours = sock && Ours(sock);
  const u32 in_r = rd ? Load32(base, rd) : 0, in_w = wr ? Load32(base, wr) : 0, in_e = ex ? Load32(base, ex) : 0;
  if (original) original(ctx, base);
  static std::atomic<int> logged{12};
  if (ours && logged.fetch_sub(1) > 0)
    REXLOG_INFO("[FNC-BLAZE] select socket {:X}: read {}->{} write {}->{} except {}->{} = {}", sock, in_r,
                rd ? Load32(base, rd) : 0, in_w, wr ? Load32(base, wr) : 0, in_e, ex ? Load32(base, ex) : 0,
                int32_t(ctx.r3.u32));
}

#ifdef FNC_TU2
// The game sends GVER="0" for every search, even with the Legends Pack.
// On the private LAN connection only, use that byte to identify compatible
// searches. Keep frame lengths and the game's original buffer intact.
static void TagLanSearch(u8* data, size_t size, std::vector<u8*>& tagged) {
  static const auto version = Tdf().Str("GVER", "0").out;
  while (size >= 12) {
    auto word = [data](int n) { return size_t(data[n])*256 + data[n+1]; };
    const size_t header = (word(8) & 16) ? 14 : 12;
    if (size < header) return;
    const size_t len = word(0) + (header == 14 ? word(12) << 16 : 0);
    if (len > size - header) return;
    auto* end = data + header + len;
    if (word(2) == 4 && word(4) == 0x0d && word(8) == 0) {
      auto* v = std::search(data + header, end, version.begin(), version.end());
      if (v != end) {
        const bool bare = rex::cvar::GetFlagByName("fnc_bare_knuckles") == "true";
        tagged.push_back(v + version.size() - 2);
        v[version.size()-2] = !fnc_dlc::legends_installed ? 'T' : bare ? 'K' : 'L';
      }
    }
    size -= header + len;
    data = end;
  }
}
#endif
extern "C" REX_FUNC(__imp__NetDll_send) {  // (caller, socket, buf, len, flags)
  static const Export original = FindOriginal("__imp__NetDll_send");
  const u32 sock = ctx.r4.u32, buf = ctx.r5.u32, len = ctx.r6.u32;
#ifdef FNC_TU2
  std::vector<u8*> tagged;
  if (buf && len >= 12 && len <= 1024*1024 && Ours(sock))
    TagLanSearch(Host(base, buf), len, tagged);
#endif
  if (original) original(ctx, base);
#ifdef FNC_TU2
  for (auto* marker : tagged) *marker = '0';
#endif
  // The runtime's send and recv leave the game's last error alone when they
  // fail, so "would block" read as whatever failed before; pass on Windows' own.
  if (int32_t(ctx.r3.u32) == -1) rex::system::XThread::SetLastError(u32(WSAGetLastError()));
  if (Ours(sock) && buf)
    REXLOG_INFO("[FNC-BLAZE] game send on {:X} {} bytes -> {}: {}", sock, len, int32_t(ctx.r3.u32), Hex(Host(base, buf), len));
}

namespace {
void ObserveGrowth(u32 sock, const u8* bytes, size_t size);
}
extern "C" REX_FUNC(__imp__NetDll_recv) {  // (caller, socket, buf, len, flags)
  static const Export original = FindOriginal("__imp__NetDll_recv");
  const u32 sock = ctx.r4.u32, buf = ctx.r5.u32;
  if (original) original(ctx, base);
  const int32_t n = int32_t(ctx.r3.u32);
  if (n == -1) rex::system::XThread::SetLastError(u32(WSAGetLastError()));
  if (Ours(sock) && n > 0) ObserveGrowth(sock, Host(base, buf), size_t(n));
  if (Ours(sock) && n > 0)
    REXLOG_INFO("[FNC-BLAZE] game recv on {:X} -> {}: {}", sock, n, n > 0 ? Hex(Host(base, buf), size_t(n)) : "");
}

extern "C" REX_FUNC(__imp__NetDll_closesocket) {  // (caller, socket)
  static const Export original = FindOriginal("__imp__NetDll_closesocket");
  const u32 sock = ctx.r4.u32;
  if (Ours(sock)) {
    REXLOG_INFO("[FNC-BLAZE] game closes stand-in socket {:X} (from {:08X})", sock, u32(ctx.lr));
    std::lock_guard l(g_sock_mutex);
    ObserveGrowth(sock, nullptr, 0);
    g_ours.erase(sock);
  }
  if (original) original(ctx, base);
}
extern "C" REX_FUNC(__imp__NetDll_shutdown) {  // (caller, socket, how)
  static const Export original = FindOriginal("__imp__NetDll_shutdown");
  if (Ours(ctx.r4.u32)) REXLOG_INFO("[FNC-BLAZE] game shuts down stand-in socket {:X}", ctx.r4.u32);
  if (original) original(ctx, base);
}

// ---- call tracing (stage 1) ------------------------------------------------
// Logs the first calls of game functions on the way to EA's servers.
#define FNC_TRACE(fn)                                                                          \
  extern "C" void __imp__##fn(PPCContext& __restrict ctx, uint8_t* base);                      \
  extern "C" REX_FUNC(fn) {                                                                    \
    static std::atomic<int> left{12};                                                           \
    if (left.fetch_sub(1) > 0)                                                                 \
      REXLOG_INFO("[FNC-BLAZE] trace " #fn " from {:08X} r3={:08X} r4={:08X} r5={:08X}",      \
                  uint32_t(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);                     \
    __imp__##fn(ctx, base);                                                                    \
  }

FNC_TRACE(sub_82368658)  // sets up Blaze with the service name fightnight-2011-xbl2
FNC_TRACE(sub_826091A8)  // picks the redirector host
FNC_TRACE(sub_826073F0)
FNC_TRACE(sub_826093D0)
FNC_TRACE(sub_82609A48)
FNC_TRACE(sub_82714808)  // the only caller of the DNS lookup
FNC_TRACE(sub_82700D38)
FNC_TRACE(sub_82714C20)
FNC_TRACE(sub_827214C8)  // Xbox LIVE session create + search

// Logs (argument, result) of a status function each time the pair changes.
#define FNC_TRACE_RESULT(fn)                                                                   \
  extern "C" void __imp__##fn(PPCContext& __restrict ctx, uint8_t* base);                      \
  extern "C" REX_FUNC(fn) {                                                                    \
    const uint32_t arg = ctx.r3.u32, lr = uint32_t(ctx.lr);                                    \
    __imp__##fn(ctx, base);                                                                    \
    static std::mutex m;                                                                       \
    static std::map<uint32_t, uint32_t> last;                                                  \
    std::lock_guard lock(m);                                                                   \
    auto [it, added] = last.try_emplace(arg, ctx.r3.u32);                                      \
    if (added || it->second != ctx.r3.u32) {                                                   \
      it->second = ctx.r3.u32;                                                                 \
      auto cc = [](uint32_t v) {                                                               \
        std::string s;                                                                         \
        for (int i = 3; i >= 0; --i) { char c = char(v >> (8 * i)); s += (c >= 32 && c < 127) ? c : '.'; } \
        return s;                                                                              \
      };                                                                                       \
      REXLOG_INFO("[FNC-BLAZE] " #fn "('{}' {:08X}) from {:08X} -> '{}' {:08X}", cc(arg), arg, lr, \
                  cc(ctx.r3.u32), ctx.r3.u32);                                                 \
    }                                                                                          \
  }

// SocketControl (sub_82713C88) is hooked in fnc_lan.cpp.
FNC_TRACE_RESULT(sub_826FDD20)
FNC_TRACE_RESULT(sub_82680CC0)

namespace {
extern std::atomic<bool> g_connect_pending;
extern uint32_t g_connect_r3, g_connect_r4;
}  // namespace
extern "C" void sub_826FDA00(PPCContext& __restrict ctx, uint8_t* base);

// DirtySock's network state machine (Xbox): logs its fields when they change.
extern "C" void __imp__sub_826FCFB8(PPCContext& __restrict ctx, uint8_t* base);
extern "C" REX_FUNC(sub_826FCFB8) {
  const uint32_t ref = ctx.r3.u32;
  const uint32_t before = Load32(base, ref + 344), status_before = Load32(base, ref + 352);
  __imp__sub_826FCFB8(ctx, base);
  if (g_connect_pending && *Host(base, ref + 420) != 0 && g_connect_pending.exchange(false)) {
    const PPCContext saved = ctx;
    ctx.r3.u64 = g_connect_r3;
    ctx.r4.u64 = g_connect_r4;
    sub_826FDA00(ctx, base);
    ctx = saved;
  }
  if (before != Load32(base, ref + 344) || status_before != Load32(base, ref + 352))
    REXLOG_INFO("[FNC-BLAZE] netconn idle: state {} -> {}, status {:08X} -> {:08X}", before, Load32(base, ref + 344),
                status_before, Load32(base, ref + 352));
  static std::mutex m;
  static std::string last;
  char line[200];
  u8* b = Host(base, ref + 416);
  std::snprintf(line, sizeof line, "state %u status %08X sub %08X flags %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X",
                Load32(base, ref + 344), Load32(base, ref + 352), Load32(base, ref + 348), b[0], b[1], b[2], b[3], b[4],
                b[5], b[6], b[7], b[8], b[9], b[10], b[11]);
  std::lock_guard lock(m);
  if (last != line) {
    last = line;
    REXLOG_INFO("[FNC-BLAZE] netconn {}", line);
  }
}

// NetIdle: runs DirtySock's idle callbacks.
extern "C" void __imp__sub_826FE928(PPCContext& __restrict ctx, uint8_t* base);
extern "C" REX_FUNC(sub_826FE928) {
  __imp__sub_826FE928(ctx, base);
}

// Blaze's connection manager: logs its state, and NetConnStatus('conn'), as they change.
extern "C" void __imp__sub_826826F8(PPCContext& __restrict ctx, uint8_t* base);
extern "C" REX_FUNC(sub_826826F8) {
  const uint32_t self = ctx.r3.u32;
  __imp__sub_826826F8(ctx, base);
  static std::mutex m;
  static std::string last;
  char line[160];
  std::snprintf(line, sizeof line, "obj %08X state %d flag360 %u counter %u", self, int32_t(Load32(base, self - 364)),
                *Host(base, self + 360), Load32(base, self + 356));
  std::lock_guard lock(m);
  if (last != line) { last = line; REXLOG_INFO("[FNC-BLAZE] connmgr {}", line); }
}
FNC_TRACE(sub_826FDB58)  // NetConnDisconnect
FNC_TRACE(sub_8267F0D8)  // connection manager: change state

// NetConnConnect(config, params). The game calls it once, at startup, before
// DirtySock has seen the network come up (+420 is set by the interface check in
// the idle callback), so it is refused with -1 and never retried: the game then
// waits forever on "connecting to the EA servers". A refused connect is
// remembered and made again once the network is up.
namespace {
std::atomic<bool> g_connect_pending{false};
uint32_t g_connect_r3 = 0, g_connect_r4 = 0;
}  // namespace

extern "C" void __imp__sub_826FDA00(PPCContext& __restrict ctx, uint8_t* base);
extern "C" REX_FUNC(sub_826FDA00) {
  const uint32_t ref = Load32(base, 0x82FF14B4);
  const uint32_t r3 = ctx.r3.u32, r4 = ctx.r4.u32;
  const bool ready = ref && *Host(base, ref + 420) != 0;
  const uint32_t before = ref ? Load32(base, ref + 344) : 0xFFFFFFFF;
  __imp__sub_826FDA00(ctx, base);
  REXLOG_INFO("[FNC-BLAZE] NetConnConnect('{}') -> {}, state {} -> {}", GuestString(base, r4), int32_t(ctx.r3.u32),
              before, ref ? Load32(base, ref + 344) : 0xFFFFFFFF);
  if (int32_t(ctx.r3.u32) == -1 && !ready && fnc_lan::Enabled()) {
    g_connect_r3 = r3;
    g_connect_r4 = r4;
    g_connect_pending = true;
    REXLOG_INFO("[FNC-BLAZE] network not up yet: connecting again once it is");
  }
}

int fnc_blaze::Port() { return 42127; }
int fnc_blaze::HostedPort() { return g_host_port.load(); }
int64_t fnc_blaze::HostedSince() { return g_host_since.load(); }
uint32_t fnc_blaze::Players() { return SignedIn(); }
std::string fnc_blaze::Status() {
  if (!fnc_lan::Enabled()) return "Off (LAN play is off)";
  std::string where;
  {
    std::lock_guard l(g_status_mutex);
    where = g_where;
  }
  if (g_host_port.load()) {
    const std::string players = std::to_string(SignedIn()) + " signed in";
    if (where == "This PC") return "This PC runs it, " + players;
    if (where.empty()) return "This PC runs it, " + players;
    return where + " (this PC also runs one, " + players + ")";
  }
  return where.empty() ? "Found when you go online" : where;
}

// ---- answers ------------------------------------------------------------------
namespace {

Packet Reply(const Packet& req, Tdf body = {}) {
  Packet r;
  r.component = req.component;
  r.command = req.command;
  r.type = 0x1000;
  r.id = req.id;
  r.body = std::move(body.out);
  return r;
}

// The value of a top-level int or string field of a request, if there is one.
struct Field {
  bool found = false;
  int64_t i = 0;
  std::string s;
};
Field FindField(const std::vector<u8>& body, const char* want) {
  TdfReader r{body.data(), body.data() + body.size()};
  while (r.ok && r.p + 4 <= r.end) {
    const std::string tag = TagName(r.p);
    const u8 type = r.p[3];
    r.p += 4;
    if (tag == want && (type == kInt || type == kString)) {
      Field f;
      f.found = true;
      if (type == kInt) f.i = r.Varint();
      else {
        const int64_t n = r.Varint();
        if (n < 0 || n > r.end - r.p) return {};
        f.s.assign(reinterpret_cast<const char*>(r.p), size_t(n));
        if (!f.s.empty() && f.s.back() == 0) f.s.pop_back();
      }
      return f;
    }
    r.Value(type, 0);
  }
  return {};
}

// The strings of a top-level list<string> field of a request.
std::vector<std::string> FindStrings(const std::vector<u8>& body, const char* want) {
  TdfReader r{body.data(), body.data() + body.size()};
  while (r.ok && r.p + 4 <= r.end) {
    const std::string tag = TagName(r.p);
    const u8 type = r.p[3];
    r.p += 4;
    if (tag == want && type == kList && r.p < r.end && *r.p == kString) {
      ++r.p;
      const int64_t n = r.Varint();
      std::vector<std::string> v;
      for (int64_t i = 0; i < n && r.ok; ++i) {
        const int64_t len = r.Varint();
        if (len < 0 || r.p + len > r.end) break;
        std::string s(reinterpret_cast<const char*>(r.p), size_t(len));
        r.p += len;
        if (!s.empty() && s.back() == 0) s.pop_back();
        v.push_back(std::move(s));
      }
      return v;
    }
    r.Value(type, 0);
  }
  return {};
}

void WriteUserIdentification(Tdf& t, const Player& p) {
  t.Int("AID", p.blaze_id).Int("ALOC", 1701730906).Blob("EXBB", {}).Int("EXID", p.xuid).Int("ID", p.blaze_id);
  t.Str("NAME", p.name);
}

void WriteExtendedData(Tdf& t, const Player& p) {
  t.UnionStruct("ADDR", 0, "VALU").Blob("XDDR", p.xddr).Int("XUID", p.xuid).End();
  t.Str("BPS", "").Str("CTY", "");
  t.Tag("DMAP", kMap);
  t.out.push_back(kInt);
  t.out.push_back(kInt);
  t.Varint(0);
  t.Int("HWFG", 0);
  t.Begin("QDAT").Int("DBPS", 0).Int("NATT", 4).Int("UBPS", 0).End();
  t.Int("UATT", 0);
}

// UserSessions notifications for a player who has signed in: UserAdded (2) and
// UserSessionExtendedDataUpdate (1).
void SendUserAdded(Connection& c, const Player& p) {
  Packet n;
  n.component = 0x7802;
  n.type = 0x2000;
  {
    Tdf t;
    t.Begin("DATA");
    WriteExtendedData(t, p);
    t.End();
    t.Begin("USER");
    WriteUserIdentification(t, p);
    t.End();
    n.command = 0x0002;
    n.body = std::move(t.out);
    c.Send(n);
  }
  {
    Tdf t;
    t.Int("BUID", p.blaze_id);
    t.Begin("DATA");
    WriteExtendedData(t, p);
    t.End();
    n.command = 0x0001;
    n.body = std::move(t.out);
    c.Send(n);
  }
}

// A blob field at the top level of a request.
std::vector<u8> FindBlob(const std::vector<u8>& body, const char* want) {
  TdfReader r{body.data(), body.data() + body.size()};
  while (r.ok && r.p + 4 <= r.end) {
    const std::string tag = TagName(r.p);
    const u8 type = r.p[3];
    r.p += 4;
    if (tag == want && type == kBlob) {
      const int64_t n = r.Varint();
      if (n < 0 || n > r.end - r.p) return {};
      return {r.p, r.p + n};
    }
    r.Value(type, 0);
  }
  return {};
}

// A map<string,string> field at the top level of a request.
std::vector<std::pair<std::string, std::string>> FindStrMap(const std::vector<u8>& body, const char* want) {
  TdfReader r{body.data(), body.data() + body.size()};
  auto str = [&r]() {
    const int64_t n = r.Varint();
    if (n < 0 || n > r.end - r.p) { r.ok = false; return std::string(); }
    std::string s(reinterpret_cast<const char*>(r.p), size_t(n));
    r.p += n;
    if (!s.empty() && s.back() == 0) s.pop_back();
    return s;
  };
  while (r.ok && r.p + 4 <= r.end) {
    const std::string tag = TagName(r.p);
    const u8 type = r.p[3];
    r.p += 4;
    if (tag == want && type == kMap && r.p + 2 <= r.end && r.p[0] == kString && r.p[1] == kString) {
      r.p += 2;
      const int64_t n = r.Varint();
      std::vector<std::pair<std::string, std::string>> v;
      for (int64_t i = 0; i < n && r.ok; ++i) {
        std::string k = str();
        std::string x = str();
        if (r.ok) v.emplace_back(std::move(k), std::move(x));
      }
      return v;
    }
    r.Value(type, 0);
  }
  return {};
}

// The 36-byte XNADDR in a request's network address (PNET union, XDDR blob).
std::vector<u8> FindXnAddr(const std::vector<u8>& body) {
  Tdf mark;
  mark.Tag("XDDR", kBlob);
  mark.Varint(36);
  auto it = std::search(body.begin(), body.end(), mark.out.begin(), mark.out.end());
  if (it == body.end() || size_t(body.end() - it) < mark.out.size() + 36) return {};
  it += ptrdiff_t(mark.out.size());
  return {it, it + 36};
}

void Notify(Connection& c, u16 component, u16 command, Tdf t) {
  Packet n;
  n.component = component;
  n.command = command;
  n.type = 0x2000;
  n.body = std::move(t.out);
  c.Send(n);
}

// ---- GameManager (component 4): quick matches between players ---------------
// EA's matchmaker put two players' searches together; the stand-in does the
// simplest version of that. The first player to search with given match
// settings (weight class, rounds, ranked...) becomes the host of a new game and
// sets up its Xbox LIVE session (fnc_lan.cpp answers those calls); the next
// player who searches with the same settings joins it. From there the copies
// play each other directly, and the stand-in only passes on what each one tells
// it (game state, attributes, who is connected, who left). The game's own
// names: startMatchmaking 0xD, cancelMatchmaking 0xE, finalizeGameCreation 0xF,
// advanceGameState 3, setGameAttributes 7, setPlayerAttributes 8, removePlayer
// 0xB, destroyGame 2, updateGameSession 0x1A, updateMeshConnection 0x1D; it is
// told NotifyGameSetup 0x14, NotifyPlayerJoining 0x15, NotifyPlayerJoinCompleted
// 0x1E, NotifyPlayerRemoved 0x28, NotifyGameRemoved 0x10, NotifyGameStateChange
// 0x64, NotifyGameAttribChange 0x50, NotifyPlayerAttribChange 0x5A,
// NotifyGameSessionUpdated 0x73, NotifyMatchmakingFailed 0xA.
// Enums (the game's tables): GameState 1 INITIALIZING, 130 PRE_GAME, 131 IN_GAME,
// 4 POST_GAME; PlayerState 2 ACTIVE_CONNECTING, 4 ACTIVE_CONNECTED;
// MatchmakingResult 0 created game, 2 joined existing game, 4 canceled, 5
// terminated; PlayerRemovedReason 1 connection lost, 4 game destroyed;
// GameDestructionReason 2 host leaving; connection status 2 CONNECTED.
struct Member {
  Connection* c = nullptr;
  Player p;
  int slot = 0;   // 0 for the host
  int state = 2;  // PlayerState
  int64_t msid = 0;
  bool host_connected = false;
  bool guest_connected = false;
};
struct Search {  // a search waiting for its game's host to set up the session
  Connection* c = nullptr;
  Player p;
  int64_t msid = 0;
};
struct Game {
  int64_t id = 0;
  std::string key;  // the match settings it was made for
  int64_t state = 1;
  bool started = false;
  int64_t settings = 0, topology = 130, voip = 2, ignore = 0, seed = 0;
  std::string version;
  std::map<std::string, std::string> attrs;
  std::vector<u8> nonce, session;  // XNNC, XSES: the host's Xbox LIVE session
  std::vector<Member> members;     // [0] is the host
  std::vector<Search> waiting;
};
std::mutex g_game_mutex;  // the games, and sends to their members
std::map<int64_t, Game> g_games;
int64_t g_next_game = 1, g_next_search = 1;

// A report may arrive after the host leaves. Keep a short, bounded history
// keyed by the reporting id given to both players at setup.
struct OwcBout {
  int64_t red, blue;
  std::string red_name, blue_name, division;
};
std::map<int64_t, OwcBout> g_bouts;  // g_game_mutex
void FinishBout(const OwcBout& bout, int64_t winner, bool knockout, bool forfeit = false);

void StartBout(const Game& g) {
  if (g.members.size() != 2) return;
  if (!g.key.ends_with(" OWC")) {  // Head-to-Head: a record for the leaderboards only
    const auto& a = g.members[0].p;
    const auto& b = g.members[1].p;
    if (a.blaze_id == b.blaze_id) return;
    g_bouts.try_emplace(g.id, OwcBout{a.blaze_id, b.blaze_id, a.name, b.name, "h2h"});
    if (g_bouts.size() > 128) g_bouts.erase(g_bouts.begin());
    return;
  }
  const auto weight = g.attrs.find("FNWeightClass");
  if (weight == g.attrs.end() || weight->second.size() != 1 ||
      weight->second[0] < '0' || weight->second[0] > '2') return;
  const auto& a = g.members[0].p;
  const auto& b = g.members[1].p;
  if (a.blaze_id == b.blaze_id) return;
  g_bouts.try_emplace(g.id, OwcBout{a.blaze_id, b.blaze_id, a.name, b.name, weight->second});
  if (g_bouts.size() > 128) g_bouts.erase(g_bouts.begin());
}

void WriteAddress(Tdf& t, const Player& p) { t.Blob("XDDR", p.xddr).Int("XUID", p.xuid).End(); }

// ReplicatedGamePlayer (fields the game reads; the rest keep their defaults).
void WriteGamePlayer(Tdf& t, const Game& g, const Member& m) {
  t.Int("EXID", m.p.xuid).Int("GID", g.id).Int("LOC", 1701730906).Str("NAME", m.p.name).Int("PID", m.p.blaze_id);
  t.UnionStruct("PNET", 0, "VALU");
  WriteAddress(t, m.p);
  t.Int("SID", m.slot).Int("SLOT", 0).Int("STAT", m.state).Int("UID", m.p.blaze_id);
}

// ReplicatedGameData.
void WriteGame(Tdf& t, const Game& g) {
  const Member& host = g.members.front();
  t.ListInts("ADMN", {host.p.blaze_id});
  t.MapStrStr("ATTR", {g.attrs.begin(), g.attrs.end()});
  t.ListInts("CAP", {2, 0});
  t.Int("GID", g.id).Str("GNAM", host.p.name).Int("GSET", g.settings).Int("GSID", g.id).Int("GSTA", g.state);
  t.ListUnions("HNET", 1).UnionItem(0, "VALU");
  WriteAddress(t, host.p);
  t.Int("IGNO", g.ignore).Int("MCAP", 2).Int("NTOP", g.topology);
  t.Begin("PHST").Int("HPID", host.p.blaze_id).Int("HSLT", 0).End();
  t.Int("QCAP", 0).Int("SEED", g.seed);
  t.Begin("THST").Int("HPID", host.p.blaze_id).Int("HSLT", 0).End();
  t.Str("UUID", "fnc-reborn-game-" + std::to_string(g.id)).Int("VOIP", g.voip).Str("VSTR", g.version);
  t.Blob("XNNC", g.nonce).Blob("XSES", g.session);
}

// NotifyGameSetup for one member: the game, everyone in it, and why.
void SendGameSetup(const Game& g, const Member& to, int64_t result) {
  Tdf t;
  t.Begin("GAME");
  WriteGame(t, g);
  t.End();
  t.ListStructs("PROS", g.members.size());
  for (auto& m : g.members) {
    WriteGamePlayer(t, g, m);
    t.End();
  }
  t.UnionStruct("REAS", 3, "VALU");  // MatchmakingSetupContext
  t.Int("FIT", 100).Int("MAXF", 100).Int("MSID", to.msid).Int("RSLT", result).Int("USID", to.p.blaze_id).End();
  Notify(*to.c, 4, 0x14, std::move(t));
}

// Everyone in game g but `except`. Call with g_game_mutex held.
template <class F>
void ForOthers(Game& g, const Connection* except, F f) {
  for (auto& m : g.members)
    if (m.c != except) f(m);
}

// Call with g_game_mutex held.
void JoinGame(Game& g, Connection& c, const Player& p, int64_t msid) {
  Member m{&c, p, int(g.members.size()), 2, msid};
  g.members.push_back(m);
  Member& host = g.members.front();
  SendUserAdded(*host.c, p);  // so each game knows the other player's user
  SendUserAdded(c, host.p);
  Tdf joining;
  joining.Int("GID", g.id).Begin("PDAT");
  WriteGamePlayer(joining, g, m);
  joining.End();
  Notify(*host.c, 4, 0x15, std::move(joining));
  SendGameSetup(g, g.members.back(), 2);
  REXLOG_INFO("[FNC-BLAZE] {} joins {}'s game {}", p.name, host.p.name, g.id);
  // UpdateMesh sends JoinCompleted after the tunnel connects.
}

void FailSearch(Connection& c, const Player& p, int64_t msid, int64_t result) {
  Tdf t;
  t.Int("MAXF", 0).Int("MSID", msid).Int("RSLT", result).Int("USID", p.blaze_id);
  Notify(c, 4, 0x0A, std::move(t));
}

// Takes `pid` (or the whole game if it is the host) out of game `it`, telling the
// others. Call with g_game_mutex held.
void RemoveFromGame(std::map<int64_t, Game>::iterator it, int64_t pid, int64_t reason, const Connection* gone) {
  Game& g = it->second;
  const bool host = !g.members.empty() && g.members.front().p.blaze_id == pid;
  // A host leaving a match that has started (in play or over) while the other
  // player is still in it: tell them their opponent left, as when a guest
  // leaves, and let them leave on their own. Removing the game under them
  // instead (NotifyGameRemoved) skips their game's own clean-up: it never
  // closes that match's Xbox sessions, and its next match can't connect.
  // The game ends when the last player leaves (they are its host by then).
  // Matchmaking only offers games that haven't started, so nobody joins it.
  if (host && g.members.size() > 1 && (g.state == 131 || g.state == 4)) {
    ForOthers(g, gone, [&](Member& m) {
      if (m.p.blaze_id == pid) return;
      Tdf t;
      t.Int("CNTX", 0).Int("GID", g.id).Int("PID", pid).Int("REAS", reason);
      Notify(*m.c, 4, 0x28, std::move(t));
    });
    for (auto& s : g.waiting) FailSearch(*s.c, s.p, s.msid, 5);
    g.waiting.clear();
    std::erase_if(g.members, [&](const Member& m) { return m.p.blaze_id == pid; });
    REXLOG_INFO("[FNC-BLAZE] the host left game {}; it ends when {} leaves", g.id, g.members.front().p.name);
    return;
  }
  if (host) {
    ForOthers(g, gone, [&](Member& m) {
      Tdf t;
      t.Int("GID", g.id).Int("REAS", 2);  // HOST_LEAVING
      Notify(*m.c, 4, 0x10, std::move(t));
    });
    for (auto& s : g.waiting) FailSearch(*s.c, s.p, s.msid, 5);
    REXLOG_INFO("[FNC-BLAZE] game {} ends: its host left", g.id);
    g_games.erase(it);
    return;
  }
  ForOthers(g, gone, [&](Member& m) {
    Tdf t;
    t.Int("CNTX", 0).Int("GID", g.id).Int("PID", pid).Int("REAS", reason);
    Notify(*m.c, 4, 0x28, std::move(t));
  });
  std::erase_if(g.members, [&](const Member& m) { return m.p.blaze_id == pid; });
}

void LeaveGames(Connection& c) {
  std::lock_guard l(g_game_mutex);
  for (auto it = g_games.begin(); it != g_games.end();) {
    auto next = std::next(it);
    std::erase_if(it->second.waiting, [&](const Search& s) { return s.c == &c; });
    for (auto& m : it->second.members)
      if (m.c == &c) {
        RemoveFromGame(it, m.p.blaze_id, 1, &c);  // PLAYER_CONN_LOST
        break;
      }
    it = next;
  }
}

Game* FindGame(int64_t id) {
  auto it = g_games.find(id);
  return it == g_games.end() ? nullptr : &it->second;
}

// startMatchmaking: replies with the search's id, then puts the player in a game.
bool StartMatchmaking(Connection& c, const Packet& req) {
  // The match settings: the criteria as the log shows them (rules and their values).
  const std::string text = DescribeTdf(req.body);
  const size_t a = text.find("CRIT="), b = text.find(" DUR=");
  std::string key = a != std::string::npos && b != std::string::npos && b > a ? text.substr(a, b - a) : "";
  // The retail client omits the mode from CRIT. Use the active hub to
  // separate otherwise identical OWC and Head-to-Head searches.
  const auto version = FindField(req.body, "GVER").s;
  const bool bare = version == "K";
  const bool tu2 = bare || version == "L" || version == "T";
  if (tu2) key += " TU2-" + version;
  if (c.owc) key += " OWC";
  Player me;
  {
    std::lock_guard l(g_conn_mutex);
    c.player.xddr = FindXnAddr(req.body);
    me = c.player;
  }
  std::lock_guard l(g_game_mutex);
  const int64_t msid = g_next_search++;
  Tdf r;
  r.Int("MSID", msid);
  if (!c.Send(Reply(req, std::move(r)))) return false;
  for (auto& [id, g] : g_games) {
    if (g.key != key || g.members.size() != 1 || g.members.front().c == &c || !g.waiting.empty()) continue;
    if (g.state != 1 && g.state != 130) continue;
    if (g.session.empty()) {
      g.waiting.push_back({&c, me, msid});  // joins once the host has set up the session
      REXLOG_INFO("[FNC-BLAZE] {} waits for {}'s game {} to be ready", me.name, g.members.front().p.name, id);
    } else {
      JoinGame(g, c, me, msid);
    }
    return true;
  }
  Game g;
  g.id = g_next_game++;
  g.key = key;
  // The matchmaker publishes the selected game attributes on both clients.
  // With an empty map the front end falls through to custom boxer exchange.
  if (key.find("FNWeightClass") != std::string::npos) {
    g.attrs["OSDK_gameMode"] = bare ? (c.owc ? "8" : "7") : (c.owc ? "2" : "1");
    for (const char* name : {"FNWeightClass", "FNDLCVersion", "FNNumOfRounds", "FNRoundLength",
                             "FNSavedByBell", "FNKnockDownRule", "FNVenue"}) {
      const auto at = key.find(std::string("NAME=\"") + name + "\"");
      if (at == std::string::npos) continue;
      auto start = key.find("VALU=[\"", at);
      if (start == std::string::npos || start > key.find('}', at)) continue;
      start += 7;
      const auto end = key.find('"', start);
      if (end != std::string::npos && end > start && end - start <= 3 &&
          key.find_first_not_of("0123456789", start) == end)
        g.attrs[name] = key.substr(start, end - start);
    }
  }
  g.settings = FindField(req.body, "GSET").i;
  g.topology = FindField(req.body, "NTOP").i;
  g.voip = FindField(req.body, "VOIP").i;
  g.ignore = FindField(req.body, "IGNO").i;
  // TU2 mode IDs 7/8 select native Bare Knuckles in H2H/OWC.
  // Return the retail protocol version to both guest clients.
  g.version = tu2 ? "0" : version;
  if (tu2) REXLOG_INFO("[FNC-LAN] TU2 {} search, Legends {}, Bare Knuckles {}",
                       c.owc ? "OWC" : "H2H", version != "T", bare);
  g.seed = int64_t(Clock::now().time_since_epoch().count() & 0x7FFFFFFF);
  g.members.push_back({&c, me, 0, 4, msid});
  Game& made = g_games[g.id] = std::move(g);
  REXLOG_INFO("[FNC-BLAZE] {} hosts game {}", me.name, made.id);
  SendGameSetup(made, made.members.front(), 0);
  return true;
}

// updateGameSession / finalizeGameCreation {GID, XNNC, XSES}: the host's Xbox
// LIVE session, which the others need to join it.
void UpdateSession(Connection& c, const Packet& req) {
  std::lock_guard l(g_game_mutex);
  Game* g = FindGame(FindField(req.body, "GID").i);
  if (!g) return;
  auto nonce = FindBlob(req.body, "XNNC");
  auto session = FindBlob(req.body, "XSES");
  if (session.empty()) return;
  g->nonce = std::move(nonce);
  g->session = std::move(session);
  ForOthers(*g, &c, [&](Member& m) {
    Tdf t;
    t.Int("GID", g->id).Blob("XNNC", g->nonce).Blob("XSES", g->session);
    Notify(*m.c, 4, 0x73, std::move(t));
  });
  if (!g->waiting.empty() && g->members.size() == 1) {
    Search s = g->waiting.front();
    g->waiting.erase(g->waiting.begin());
    JoinGame(*g, *s.c, s.p, s.msid);
  }
}

// updateMeshConnection {GID, TARG [{FLGS, PID, STAT}]}: a player reports its
// connection to another. Once the newcomer and the host are connected, it is in.
void UpdateMesh(Connection& c, const Packet& req) {
  const std::string text = DescribeTdf(req.body);
  std::lock_guard l(g_game_mutex);
  Game* g = FindGame(FindField(req.body, "GID").i);
  if (!g) return;
  const Member* from = nullptr;
  for (auto& m : g->members)
    if (m.c == &c) from = &m;
  if (!from) return;
  const int64_t from_pid = from->p.blaze_id;
  for (size_t at = text.find("PID="); at != std::string::npos; at = text.find("PID=", at + 4)) {
    const int64_t pid = std::strtoll(text.c_str() + at + 4, nullptr, 10);
    const size_t st = text.find("STAT=", at);
    if (st == std::string::npos || g->members.empty()) continue;
    const bool connected = std::strtoll(text.c_str() + st + 5, nullptr, 10) == 2;
    const auto host = g->members.front().p.blaze_id;
    for (auto& m : g->members) {
      if (m.slot == 0 || m.state == 4) continue;
      // Each side reports the other player. Completing on the first report
      // can leave the guest on the search screen while the host picks a boxer.
      if (from_pid == host && pid == m.p.blaze_id) m.host_connected = connected;
      else if (from_pid == m.p.blaze_id && pid == host) m.guest_connected = connected;
      else continue;
      if (!m.host_connected || !m.guest_connected) continue;
      m.state = 4;  // ACTIVE_CONNECTED
      REXLOG_INFO("[FNC-BLAZE] {} is connected in game {}", m.p.name, g->id);
      for (auto& to : g->members) {
        Tdf t;
        t.Int("GID", g->id).Int("PID", m.p.blaze_id);
        Notify(*to.c, 4, 0x1E, std::move(t));
      }
    }
  }
}

bool HandleGameManager(Connection& c, const Packet& req) {
  switch (req.command) {
    case 0x0D:
      return StartMatchmaking(c, req);
    case 0x0E: {  // cancelMatchmaking {MSID}
      const int64_t msid = FindField(req.body, "MSID").i;
      bool waited = false;
      {
        std::lock_guard l(g_game_mutex);
        for (auto& [id, g] : g_games)
          waited |= std::erase_if(g.waiting, [&](const Search& s) { return s.c == &c; }) > 0;
      }
      const bool ok = c.Send(Reply(req));
      if (waited) FailSearch(c, c.player, msid, 4);  // SESSION_CANCELED
      return ok;
    }
    case 0x0F:    // finalizeGameCreation
    case 0x1A: {  // updateGameSession
      const bool ok = c.Send(Reply(req));
      UpdateSession(c, req);
      return ok;
    }
    case 0x03: {  // advanceGameState {GID, GSTA}
      const bool ok = c.Send(Reply(req));
      std::lock_guard l(g_game_mutex);
      if (Game* g = FindGame(FindField(req.body, "GID").i)) {
        g->state = FindField(req.body, "GSTA").i;
        if (g->state == 131 && !g->started) {
          StartBout(*g);
          g->started = true;
        }
        REXLOG_INFO("[FNC-BLAZE] game {} state {}", g->id, g->state);
        for (auto& m : g->members) {
          Tdf t;
          t.Int("GID", g->id).Int("GSTA", g->state);
          Notify(*m.c, 4, 0x64, std::move(t));
        }
      }
      return ok;
    }
    case 0x07: {  // setGameAttributes {ATTR, GID}
      const bool ok = c.Send(Reply(req));
      const auto attrs = FindStrMap(req.body, "ATTR");
      std::lock_guard l(g_game_mutex);
      if (Game* g = FindGame(FindField(req.body, "GID").i)) {
        for (auto& [k, v] : attrs) g->attrs[k] = v;
        for (auto& m : g->members) {
          Tdf t;
          t.MapStrStr("ATTR", attrs).Int("GID", g->id);
          Notify(*m.c, 4, 0x50, std::move(t));
        }
      }
      return ok;
    }
    case 0x08: {  // setPlayerAttributes {ATTR, GID, PID}
      const bool ok = c.Send(Reply(req));
      const auto attrs = FindStrMap(req.body, "ATTR");
      std::lock_guard l(g_game_mutex);
      if (Game* g = FindGame(FindField(req.body, "GID").i))
        for (auto& m : g->members) {
          Tdf t;
          t.MapStrStr("ATTR", attrs).Int("GID", g->id).Int("PID", FindField(req.body, "PID").i);
          Notify(*m.c, 4, 0x5A, std::move(t));
        }
      return ok;
    }
    case 0x1D: {  // updateMeshConnection
      const bool ok = c.Send(Reply(req));
      UpdateMesh(c, req);
      return ok;
    }
    case 0x0B: {  // removePlayer {GID, PID, REAS, ...}
      const bool ok = c.Send(Reply(req));
      std::lock_guard l(g_game_mutex);
      auto it = g_games.find(FindField(req.body, "GID").i);
      if (it != g_games.end()) {
        const int64_t pid = FindField(req.body, "PID").i;
        // A voluntary mid-fight exit is a forfeit. A network timeout
        // alone is insufficient. Consume the bout before the peer reports.
        auto bout = g_bouts.find(it->first);
        if (bout != g_bouts.end() && it->second.state == 131 && pid == c.player.blaze_id &&
            FindField(req.body, "REAS").i == 6 &&
            (pid == bout->second.red || pid == bout->second.blue)) {
          const auto& b = bout->second;
          FinishBout(b, pid == b.red ? b.blue : b.red, false, true);
          g_bouts.erase(bout);
        }
        // The player who leaves is told too, the host included: until it is,
        // its game keeps the old game (and its Xbox sessions) open, and the
        // next match can't be made.
        for (auto& m : it->second.members)
          if (m.p.blaze_id == pid && m.c == &c) {
            Tdf t;
            t.Int("CNTX", 0).Int("GID", it->first).Int("PID", pid).Int("REAS", FindField(req.body, "REAS").i);
            Notify(c, 4, 0x28, std::move(t));
          }
        RemoveFromGame(it, pid, FindField(req.body, "REAS").i, &c);
      }
      return ok;
    }
    case 0x02: {  // destroyGame {GID, REAS} -> {GID}
      const int64_t gid = FindField(req.body, "GID").i;
      Tdf t;
      t.Int("GID", gid);
      const bool ok = c.Send(Reply(req, std::move(t)));
      std::lock_guard l(g_game_mutex);
      auto it = g_games.find(gid);
      if (it != g_games.end()) {
        for (auto& m : it->second.members)
          if (m.c != &c) {
            Tdf n;
            n.Int("GID", gid).Int("REAS", FindField(req.body, "REAS").i);
            Notify(*m.c, 4, 0x10, std::move(n));
          }
        g_games.erase(it);
      }
      return ok;
    }
    case 0x04:  // setGameSettings
    case 0x05:  // setPlayerCapacity
      return c.Send(Reply(req));
  }
  REXLOG_WARN("[FNC-BLAZE] no answer for GameManager {:#x}, sending an error", req.command);
  Packet e = Reply(req);
  e.type = 0x3000;
  e.error = 1;
  return c.Send(e);
}

// ---- OSDKSettings (component 0x8C9) ------------------------------------------
// EA's online SDK keeps the options of its online menus on the server:
// fetchSettings (1) defines each setting, fetchSettingsGroups (2) puts them in
// named groups with views (sets of values). The game looks groups up by name
// and uses them without checking, so each group it names must be there. The
// names are the game's own; labels are its own text keys.
//   FetchSettingsResponse { LSIN list<SettingInteger>, LSST list<SettingString> }
//   SettingInteger { DEF int, HLAB str, ID str, LABL str, LOCF bool, MPVL map<int,str>, TOGG bool }
//   FetchSettingsGroupsResponse { LGRP list<SettingGroup> }
//   SettingGroup { ID str, LSET list<str>, LVWS list<SettingView> }
//   SettingView { ID str, LVDS list<SettingViewData> }
//   SettingViewData { DEFS str, HLAB str, ID str, TOGG bool, VAL str }
struct SettingDef {
  const char* id;
  int64_t def;
  const char* label;
  const char* help;
  std::vector<std::pair<int64_t, std::string>> values;
  bool text = false;  // a text setting (SettingString), empty by default
};
struct GroupDef {
  const char* id;
  std::vector<const char*> settings;
  std::vector<const char*> views;
};

const std::vector<SettingDef>& Settings() {
  const std::vector<std::pair<int64_t, std::string>> no_yes = {{0, "OSDK_NO"}, {1, "OSDK_YES"}};
  const std::vector<std::pair<int64_t, std::string>> any = {{0, "OSDK_ANY"}};
  static const std::vector<SettingDef> settings = {
      // matchmaking (MUPSET, INV)
      {"O_PR", 0, "OSDK_PRIVATE_SESSION", "OSDK_PRIVATE_SESSION_HELP", no_yes},
      {"O_SS", 0, "OSDK_SKILL_LEVEL", "OSDK_SKILL_HELP", any},
      {"O_SD", 0, "", "", any},
      {"O_CP", 0, "OSDK_ALLOW_COOP", "OSDK_ALLOW_COOP_HELP", no_yes},
      {"O_NT", 0, "", "", {{0, ""}}},
      {"O_RK", 1, "OSDK_GAME_TYPE", "OSDK_GAME_TYPE_HELP", {{0, "OSDK_UNRANKED"}, {1, "OSDK_RANKED"}}},
      {"O_MIN", 2, "", "", {{2, "2"}}},
      {"O_MAX", 2, "OSDK_MAX_PLYRS", "OSDK_MAX_PLYRS_HELP", {{2, "2"}}},
      {"O_DSR", 2, "", "", {{2, "2"}}},
      {"O_DNF", 100, "OSDK_MAX_DNF", "OSDK_DNF_HELP", {{100, "OSDK_ANY"}}},
      {"O_GM", 0, "OSDK_GAME_MODE", "OSDK_GAMEMODE_HELP", any},
      {"O_LN", 0, "OSDK_PREF_LANG", "OSDK_LANG_HELP", any},
      {"O_HV", 0, "", "", {{0, ""}}},
      {"O_MYPT", 0, "OSDK_MY_TEAM", "OSDK_MY_TEAM_HELP", any},
      {"O_OPPT", 0, "OSDK_PREF_OPP_TEAM", "OSDK_PREF_OPP_TEAM_HELP", any},
      {"O_MYT", 0, "", "", any},
      {"O_OPT", 0, "", "", any},
      {"O_V_ROOM", 0, "", "", {{0, ""}}},
      // user (O_SG_USER)
      {"O_SPAMEA", 0, "", "", no_yes},
      {"O_SPAMPART", 0, "", "", no_yes},
      // An address to forward mail to: the game keeps its own object in a field
      // only the text-setting class has, so this one must be a text setting.
      {"O_FWD_EMAIL", 0, "", "", {}, true},
      {"O_EGstat", 0, "", "", no_yes},
      {"O_JS", 0, "", "", no_yes},
      {"O_HM", 0, "", "", no_yes},
      {"O_TELEMETRY", 0, "", "", no_yes},
      // ticker (O_SG_TCKR)
      {"O_TKfriend", 1, "", "", no_yes},
      {"O_TKsport", 0, "", "", no_yes},
      {"O_TKfilter", 0, "", "", {{0, ""}}},
      // challenge messages (O_SG_QMSG)
      {"O_CPHighScore", 1, "", "", no_yes},
      {"O_CPOWC", 1, "", "", no_yes},
      {"O_CPGym", 1, "", "", no_yes},
      {"O_CPLegacy", 1, "", "", no_yes},
      {"O_CPFriend", 1, "", "", no_yes},
      // radio, locker, system
      {"O_NetRadio", 0, "", "", no_yes},
      {"O_L3_FNAME", 0, "", "", {{0, ""}}},
      {"O_L3_FUDATE", 0, "", "", {{0, ""}}},
      {"O_L3_FRATNG", 0, "", "", {{0, ""}}},
      {"O_L3_FDWNLS", 0, "", "", {{0, ""}}},
      {"O_RTP", 0, "", "", {{0, ""}}},
      {"O_PRS", 0, "", "", {{0, ""}}},
      {"O_SPNS", 0, "", "", {{0, ""}}},
  };
  return settings;
}

const std::vector<GroupDef>& Groups() {
  static const std::vector<GroupDef> groups = {
      {"MUPSET",
       {"O_PR", "O_SS", "O_SD", "O_CP", "O_NT", "O_RK", "O_MIN", "O_MAX", "O_DSR", "O_DNF", "O_GM", "O_LN", "O_HV",
        "O_MYPT", "O_OPPT"},
       {"DEF"}},
      {"INV", {"O_PR", "O_SS", "O_SD", "O_CP", "O_NT", "O_RK", "O_MIN", "O_MAX", "O_DSR", "O_DNF", "O_GM", "O_LN",
               "O_HV", "O_MYPT", "O_OPPT"}, {"DEF"}},
      {"O_SG_USER", {"O_SPAMEA", "O_SPAMPART", "O_FWD_EMAIL", "O_EGstat", "O_JS", "O_HM", "O_TELEMETRY"},
       {"DEF", "UGEN", "UACCT", "ULCKR"}},
      {"O_SG_TCKR", {"O_TKfriend", "O_TKsport", "O_TKfilter"}, {"DEF"}},
      {"O_SG_QMSG", {"O_CPHighScore", "O_CPOWC", "O_CPGym", "O_CPLegacy", "O_CPFriend"}, {"DEF"}},
      {"O_SG_NRAD", {"O_NetRadio"}, {"DEF"}},
      {"O_SG_LCKR", {"O_L3_FNAME", "O_L3_FUDATE", "O_L3_FRATNG", "O_L3_FDWNLS"}, {"DEF"}},
      {"O_SG_SYSS", {"O_TELEMETRY", "O_RTP", "O_PRS", "O_SPNS"}, {"DEF"}},
  };
  return groups;
}

const SettingDef* FindSetting(const std::string& id) {
  for (auto& s : Settings())
    if (id == s.id) return &s;
  return nullptr;
}

Tdf FetchSettingsReply() {
  Tdf t;
  const auto& settings = Settings();
  size_t texts = 0;
  for (auto& s : settings) texts += s.text ? 1 : 0;
  t.ListStructs("LSIN", settings.size() - texts);
  for (auto& s : settings) {
    if (s.text) continue;
    t.Int("DEF", s.def).Str("HLAB", s.help).Str("ID", s.id).Str("LABL", s.label);
    t.Int("LOCF", *s.label ? 1 : 0).MapIntStr("MPVL", s.values).Int("TOGG", 0);
    t.End();
  }
  // SettingString { DEF str, HLAB str, ID str, LABL str, LOCF bool, TOGG bool }
  t.ListStructs("LSST", texts);
  for (auto& s : settings) {
    if (!s.text) continue;
    t.Str("DEF", "").Str("HLAB", s.help).Str("ID", s.id).Str("LABL", s.label);
    t.Int("LOCF", *s.label ? 1 : 0).Int("TOGG", 0);
    t.End();
  }
  return t;
}

Tdf FetchSettingsGroupsReply() {
  Tdf t;
  const auto& groups = Groups();
  t.ListStructs("LGRP", groups.size());
  for (auto& g : groups) {
    t.Str("ID", g.id);
    t.ListStrings("LSET", std::vector<std::string>(g.settings.begin(), g.settings.end()));
    t.ListStructs("LVWS", g.views.size());
    for (const char* view : g.views) {
      t.Str("ID", view);
      t.ListStructs("LVDS", g.settings.size());
      for (const char* id : g.settings) {
        const SettingDef* s = FindSetting(id);
        const std::string value = s && s->text ? std::string() : std::to_string(s ? s->def : 0);
        t.Str("DEFS", value).Str("HLAB", s ? s->help : "").Str("ID", id).Int("TOGG", 0).Str("VAL", value);
        t.End();
      }
      t.End();
    }
    t.End();
  }
  return t;
}

// ---- Util user settings, kept by the PC that runs the stand-in ---------------
// EA's server kept a few key/value records for each player (userSettingsSave,
// userSettingsLoad, userSettingsLoadAll). The stand-in keeps them in memory and
// in UserFile() in the game's folder, so they last from one session to the next.
// Lines: "<Blaze id> <key in hex> <value in hex>".
const char* UserFile() {
  return REXCVAR_GET(fnc_lan_shared_profiles) ? "../FNCReborn_ea_users.txt" : "FNCReborn_ea_users.txt";
}
std::mutex g_users_mutex;
bool g_users_loaded = false;
std::map<int64_t, std::map<std::string, std::string>> g_user_settings;  // by Blaze id

std::string ToHex(const std::string& s) {
  static const char* digits = "0123456789abcdef";
  std::string h;
  for (unsigned char ch : s) {
    h += digits[ch >> 4];
    h += digits[ch & 15];
  }
  return h;
}

std::string FromHex(const std::string& h) {
  auto nibble = [](char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
  };
  std::string s;
  for (size_t i = 0; i + 1 < h.size(); i += 2) {
    const int hi = nibble(h[i]), lo = nibble(h[i + 1]);
    if (hi < 0 || lo < 0) break;
    s += char(hi * 16 + lo);
  }
  return s;
}

// With g_users_mutex held.
void LoadUsers() {
  if (g_users_loaded) return;
  g_users_loaded = true;
  std::ifstream f(UserFile());
  std::string line;
  size_t n = 0;
  while (std::getline(f, line)) {
    std::istringstream fields(line);
    int64_t id = 0;
    std::string key, value;
    if (!(fields >> id >> key)) continue;
    fields >> value;  // empty for an empty value
    g_user_settings[id][FromHex(key)] = FromHex(value);
    ++n;
  }
  if (n) REXLOG_INFO("[FNC-BLAZE] {} player settings read from {}", n, UserFile());
}

// With g_users_mutex held.
void SaveUsers() {
  const std::string tmp = std::string(UserFile()) + ".tmp";
  {
    std::ofstream f(tmp, std::ios::trunc);
    for (auto& [id, settings] : g_user_settings)
      for (auto& [key, value] : settings)
        if (!key.empty()) f << id << ' ' << ToHex(key) << ' ' << ToHex(value) << '\n';
    if (!f) {
      REXLOG_WARN("[FNC-BLAZE] could not write {}", tmp);
      return;
    }
  }
  if (!MoveFileExA(tmp.c_str(), UserFile(), MOVEFILE_REPLACE_EXISTING))
    REXLOG_WARN("[FNC-BLAZE] could not replace {} (error {})", UserFile(), GetLastError());
}

// The LAN title is vacant until the first decisive bout. After that it
// changes hands only when the holder loses in the same division.
void FinishBout(const OwcBout& bout, int64_t winner, bool knockout, bool forfeit) {
  std::lock_guard lock(g_users_mutex);
  LoadUsers();
  if (bout.division == "h2h") {  // Head-to-Head: wins, losses, draws and KOs only
    for (auto [id, name] : {std::pair{bout.red, bout.red_name}, std::pair{bout.blue, bout.blue_name}}) {
      auto& row = g_user_settings[id]["h2h:record"];
      unsigned wins = 0, losses = 0, draws = 0, kos = 0;
      std::istringstream(row) >> wins >> losses >> draws >> kos;
      if (!winner) ++draws;
      else if (id == winner) { ++wins; if (knockout) ++kos; }
      else ++losses;
      row = std::to_string(wins) + ' ' + std::to_string(losses) + ' ' + std::to_string(draws) + ' ' +
            std::to_string(kos) + ' ' + name;
      REXLOG_INFO("[FNC-BLAZE] Head-to-Head record for {} is {}-{}-{} ({} KO)", name, wins, losses, draws, kos);
    }
    SaveUsers();
    return;
  }
  const auto key = "owc:record:" + bout.division;
  auto update = [&](int64_t id, const std::string& name) {
    auto& row = g_user_settings[id][key];
    unsigned wins = 0, losses = 0, draws = 0, kos = 0;
    std::istringstream in(row);
    in >> wins >> losses >> draws >> kos;
    if (!winner) ++draws;
    else if (id == winner) {
      ++wins;
      if (knockout) ++kos;
    } else ++losses;
    std::ostringstream out;
    out << wins << ' ' << losses << ' ' << draws << ' ' << kos << ' ' << name;
    row = out.str();
    // Lifetime earnings are distinct from the spendable balance. Repeated
    // hub loads and duplicate reports cannot award the same fight twice.
    auto& earned = g_user_settings[id]["owc:xp:" + bout.division];
    const int reward = !winner ? 300 : id == winner ? (knockout ? 600 : 500) : forfeit ? 0 : 150;
    int64_t total = 0;
    std::istringstream(earned) >> total;
    earned = std::to_string(std::clamp<int64_t>(total, 0, 2000000000) + reward);
    REXLOG_INFO("[FNC-BLAZE] OWC {} earned {} XP (career {})", name, reward, earned);
    REXLOG_INFO("[FNC-BLAZE] OWC division {} record for {} is {}-{}-{} ({} KO)", bout.division, name, wins, losses, draws, kos);
  };
  update(bout.red, bout.red_name);
  update(bout.blue, bout.blue_name);
  auto& title = g_user_settings[0]["owc:title:" + bout.division];
  if (winner && (title.empty() || title == std::to_string(bout.red) || title == std::to_string(bout.blue)))
    title = std::to_string(winner);
  SaveUsers();
}

// GameReportingLegacy RPRT is a map of player ids to structs, each
// containing a map of strings. Read the wire fields, independent of the
// diagnostic log's element limit.
using FightStats = std::map<std::string, std::string>;
std::map<int64_t, FightStats> PlayerReports(const Packet& req) {
  TdfReader r{req.body.data(), req.body.data() + req.body.size()};
  while (r.ok && r.end - r.p >= 4) {
    const auto tag = TagName(r.p);
    const auto type = r.p[3];
    r.p += 4;
    if (tag != "RPRT") {
      r.Value(type, 0);
      continue;
    }
    if (type != kMap || r.end - r.p < 3 || r.p[0] != kInt || r.p[1] != kStruct) return {};
    r.p += 2;
    if (r.Varint() != 2) return {};
    std::map<int64_t, FightStats> reports;
    for (int i = 0; i < 2 && r.ok; ++i) {
      const auto id = r.Varint();
      const auto begin = r.p;
      r.Fields(1, true);
      if (!r.ok || r.p <= begin || r.p[-1] != 0) return {};
      const auto fields = FindStrMap(std::vector<u8>(begin, r.p - 1), "RPRT");
      reports.emplace(id, FightStats(fields.begin(), fields.end()));
    }
    return reports;
  }
  return {};
}

void ReportBout(const Connection& c, const Packet& req) {
  const auto id = FindField(req.body, "GRID").i;
  std::lock_guard lock(g_game_mutex);
  auto it = g_bouts.find(id);
  if (it == g_bouts.end()) return;
  const auto& b = it->second;
  if (c.player.blaze_id != b.red && c.player.blaze_id != b.blue) return;
  auto reports = PlayerReports(req);
  if (!reports.contains(b.red) || !reports.contains(b.blue)) return;
  auto& red = reports[b.red];
  auto& blue = reports[b.blue];
  // For disconnects the remaining copy can credit itself with a decision
  // even if the opponent only timed out. Voluntary exits are handled by
  // removePlayer. Only use completed, consistent scorecards here.
  if (FindField(req.body, "FNSH").i != 0) return;
  const bool rw = red["DECW"] == "1" || red["KOW"] == "1";
  const bool bw = blue["DECW"] == "1" || blue["KOW"] == "1";
  const bool rl = red["DECL"] == "1" || red["KOL"] == "1";
  const bool bl = blue["DECL"] == "1" || blue["KOL"] == "1";
  if (rw != bl || bw != rl || (rw && bw)) return;
  if (!rw && !bw && (red["SCORE"].empty() || red["SCORE"] != blue["SCORE"])) return;
  FinishBout(b, rw ? b.red : bw ? b.blue : 0, red["KOW"] == "1" || blue["KOW"] == "1");
  g_bouts.erase(it);
}

// What the game reads before a player has saved anything. FirstTimeFlag "0"
// tells it the player has been online before, so it skips EA's account screen
// (adding an email address to an EA account), which has no use on a LAN.
const std::map<std::string, std::string>& UserDefaults() {
  static const std::map<std::string, std::string> defaults = {{"FirstTimeFlag", "0"}};
  return defaults;
}

bool LoadUserSetting(int64_t id, const std::string& key, std::string& value) {
  std::lock_guard l(g_users_mutex);
  LoadUsers();
  auto user = g_user_settings.find(id);
  if (user != g_user_settings.end()) {
    auto it = user->second.find(key);
    if (it != user->second.end()) {
      value = it->second;
      return true;
    }
  }
  auto it = UserDefaults().find(key);
  if (it == UserDefaults().end()) return false;
  value = it->second;
  return true;
}

std::vector<std::pair<std::string, std::string>> AllUserSettings(int64_t id) {
  std::lock_guard l(g_users_mutex);
  LoadUsers();
  std::map<std::string, std::string> all = UserDefaults();
  auto user = g_user_settings.find(id);
  if (user != g_user_settings.end())
    for (auto& [key, value] : user->second)
      if (!key.starts_with("owc:")) all[key] = value;
  return {all.begin(), all.end()};
}

void SaveUserSetting(int64_t id, const std::string& key, const std::string& value) {
  if (key.empty()) return;
  std::lock_guard l(g_users_mutex);
  LoadUsers();
  g_user_settings[id][key] = value;
  SaveUsers();
}

// The player a request is about: its UID field, or the one signed in on it.
int64_t RequestUser(const Connection& c, const Packet& req) {
  const int64_t uid = FindField(req.body, "UID").i;
  return uid ? uid : c.player.blaze_id;
}

// ---- Util localizeStrings ---------------------------------------------------
// Text the game asks the server for. The stand-in has its own short wording for
// the ids seen so far, and gives back the id itself for any other.
std::string LocalText(const std::string& id) {
  static const std::map<std::string, std::string> text = {
      {"SDB_EA_ACCT_WELCOME_BACK_HEADER", "Welcome back"},
      {"SDB_EA_ACCT_WELCOME_BACK_BODY", "You are signed in to the LAN stand-in for EA's online service."},
      {"SDB_EMAIL_ADD", "Add an email address"},
      {"SDB_EA_ACCT_UPDATE_EMAIL_PASS", "Change email or password"},
      {"SDB_CONTINUE", "Continue"},
      {"SDB_BACK", "Back"},
  };
  auto it = text.find(id);
  return it != text.end() ? it->second : id;
}

// ---- ContentPush (component 0x865) ------------------------------------------
// fetchServerConfigs (4) switches the game's online features on: one entry per
// feature in the game's order (FEATURE_HIGHSCORE_FRIEND, _HIGHSCORE_WORLD,
// _OWC_WC_STATUS, _OWC_KO_STATUS, _OWC_FRIEND_FIGHT, _GYM_MB_STATUS,
// _GYM_MB_FIGHT, _GYM_MB_RV_FIGHT, _GYM_CHAMP, _LEGACY_FIGHT, _UNLOCK_FRIEND,
// _DLC_FRIEND). The OWC ones are World Championship.
//   FetchFeatureConfigsResponse { LFCG list<FeatureConfig>, MGBD int, MGDD int, MMQD int }
//   FeatureConfig { ENAB bool, PRIO int }
// fetchAllOnlineOWCChampion (5) lists World Championship belt holders:
//   FetchAllOnlineOWCChampionResponse { OWCV list<OWCChampionStatus> }
//   OWCChampionStatus { BLHL struct, ISOL bool, NAME str }
constexpr int kFeatureCount = 12;

Tdf FeatureConfigsReply() {
  Tdf t;
  t.ListStructs("LFCG", kFeatureCount);
  for (int i = 0; i < kFeatureCount; ++i) t.Int("ENAB", 1).Int("PRIO", 1).End();
  // Timings for the messages the server pushes. Their units are not known yet,
  // and the stand-in pushes no messages yet.
  t.Int("MGBD", 60).Int("MGDD", 10).Int("MMQD", 10);
  return t;
}

// ---- OsdkDynamicMessaging (component 0x8CA) ---------------------------------
// The messages of the main menu's message panel. EA always sent some; the panel
// shows one from the stand-in.
//   getMessage (1) { LCAL, MODE ("mainmenu"), TITL, TOKN }
//     -> MessageResponse { ENUM (1 success), MSGS list<MessageItem> }
//   MessageItem { DATA str (link), FMAT (0 plain text), HINT str, IMGS list<MessagePart>,
//                 MUID int, TEXT list<MessagePart>, TITL str, TYPE (4 none) }
//   MessagePart { DATA str, DURN int }
Tdf MenuMessagesReply() {
  Tdf t;
  t.Int("ENUM", 1);
  t.ListStructs("MSGS", 1);
  t.Str("DATA", "").Int("FMAT", 0).Str("HINT", "");
  t.ListStructs("IMGS", 0);
  t.Int("MUID", 1);
  t.ListStructs("TEXT", 1);
  t.Str("DATA", "EA's online service is provided on your network by FNC Reborn.").Int("DURN", 10).End();
  t.Str("TITL", "LAN play").Int("TYPE", 4);
  t.End();
  return t;
}

// ---- Stats (component 7): leaderboards from the LAN records -----------------
// The game's Leaderboards screen asks for the leaderboard tree "main"
// (getLeaderboardTreeAsync 0x11: an empty reply, then one
// GetLeaderboardTreeNotification 0x33 per node, a LeaderboardTreeNode {CHDE,
// CHDS, LAST, NAME, NDID, RTNM, SDES}, LAST on the final one). For a board it
// asks getLeaderboardGroup 0xA (LeaderboardGroupResponse: its columns), then
// rows: getLeaderboard 0xC (from rank STRT, COUN rows), getCenteredLeaderboard
// 0xD (around entity CENT), getFilteredLeaderboard 0xE (the ids in IDLS).
// Rows are LeaderboardStatValues {LDLS list<{ENAM, ENID, RANK, RSTA, STAT
// list<string>, UATT}>}. The boards come from the records the stand-in keeps
// (UserFile()): Head-to-Head, and World Championship by division.
struct Board {
  int id;                 // tree node id, also accepted as LBID
  const char* name;       // as the game asks for it
  const char* title;      // shown in the menu
  const char* record;     // the user-settings key holding "wins losses draws kos name"
};
constexpr Board kBoards[] = {
    {4, "FNLAN_HeadToHead", "Head-to-Head", "h2h:record"},
    {5, "FNLAN_OWC_Heavyweight", "World Championship: Heavyweight", "owc:record:0"},
    {6, "FNLAN_OWC_LightHeavyweight", "World Championship: Light Heavyweight", "owc:record:2"},
    {7, "FNLAN_OWC_Middleweight", "World Championship: Middleweight", "owc:record:1"},
};
// The screen finds its columns by these names (wins, losses, ties, skill).
// skill is the rank points: 3 for a win, 1 for a draw.
// The board's META (split on '|') says which columns are the screen's own:
// field 2 is the name column (ENAM), field 3 the rank column (RANK). The other
// columns show STAT by position, so STAT holds placeholders for those two.
constexpr const char* kBoardMeta = "|1|0|0|0|0|0";
constexpr const char* kBoardColumns[][2] = {
    {"rank", "Rank"}, {"name", "Boxer"}, {"wins", "Wins"}, {"losses", "Losses"}, {"ties", "Draws"}, {"skill", "Points"}, {"kos", "KOs"}};

const Board* FindBoard(const Packet& req) {
  const Field name = FindField(req.body, "NAME");
  const Field id = FindField(req.body, "LBID");
  for (const auto& b : kBoards)
    if ((name.found && name.s == b.name) || (!name.s.size() && id.found && id.i == b.id)) return &b;
  return nullptr;
}

struct BoardRow {
  int64_t id;
  std::string name;
  unsigned stat[4];  // wins, losses, draws, KOs
};
// Ranked: most wins, then fewest losses, then most KOs.
std::vector<BoardRow> BoardRows(const Board& b) {
  std::vector<BoardRow> rows;
  {
    std::lock_guard lock(g_users_mutex);
    LoadUsers();
    for (const auto& [id, settings] : g_user_settings) {
      auto it = settings.find(b.record);
      if (id == 0 || it == settings.end()) continue;
      BoardRow r{id, "", {}};
      std::istringstream in(it->second);
      if (!(in >> r.stat[0] >> r.stat[1] >> r.stat[2] >> r.stat[3])) continue;
      std::getline(in >> std::ws, r.name);
      rows.push_back(std::move(r));
    }
  }
  std::stable_sort(rows.begin(), rows.end(), [](const BoardRow& x, const BoardRow& y) {
    if (x.stat[0] != y.stat[0]) return x.stat[0] > y.stat[0];
    if (x.stat[1] != y.stat[1]) return x.stat[1] < y.stat[1];
    return x.stat[3] > y.stat[3];
  });
  return rows;
}

// Values of an int list field such as IDLS.
std::vector<int64_t> FindIntList(const std::vector<u8>& body, const char* want) {
  TdfReader r{body.data(), body.data() + body.size()};
  while (r.ok && r.p + 4 <= r.end) {
    const std::string tag = TagName(r.p);
    const u8 type = r.p[3];
    r.p += 4;
    if (tag == want && type == kList && r.p < r.end && *r.p == kInt) {
      ++r.p;
      std::vector<int64_t> v;
      const int64_t n = r.Varint();
      for (int64_t i = 0; i < n && i < 1000 && r.ok; ++i) v.push_back(r.Varint());
      return v;
    }
    r.Value(type, 0);
  }
  return {};
}

Tdf BoardValues(const std::vector<BoardRow>& rows, const std::vector<size_t>& pick) {
  Tdf t;
  t.ListStructs("LDLS", pick.size());
  for (size_t i : pick) {
    const auto& r = rows[i];
    t.Str("ENAM", r.name).Int("ENID", r.id).Int("RANK", int64_t(i) + 1).Str("RSTA", std::to_string(r.stat[0]));  // ranked stat: wins
    t.ListStrings("STAT", {std::to_string(i + 1), r.name, std::to_string(r.stat[0]), std::to_string(r.stat[1]), std::to_string(r.stat[2]),
                           std::to_string(r.stat[0] * 3 + r.stat[2]), std::to_string(r.stat[3])});
    t.Int("UATT", 0).End();
  }
  return t;
}

bool HandleStats(Connection& c, const Packet& req) {
  switch (req.command) {
    case 0x11: {  // getLeaderboardTreeAsync
      const Field root = FindField(req.body, "NAME");
      const std::string rootName = root.s.empty() ? "main" : root.s;
      REXLOG_INFO("[FNC-BLAZE] leaderboard tree {} asked for", rootName);
      c.Send(Reply(req));
      const int n = int(std::size(kBoards));
      auto node = [&](int id, const std::string& name, const std::string& desc, int first, int last, bool end) {
        Tdf t;
        t.Int("CHDE", last).Int("CHDS", first).Int("LAST", end ? 1 : 0).Str("NAME", name).Int("NDID", id);
        t.Str("RTNM", rootName).Str("SDES", desc);
        Notify(c, 7, 0x33, std::move(t));
      };
      // The screen reads three levels under the root: folder, subfolder, board.
      // A node's children are the node ids from CHDS up to (not including) CHDE.
      node(1, rootName, "LAN Leaderboards", 2, 3, false);
      node(2, "FNLAN_Records", "LAN Records", 3, 4, false);
      node(3, "FNLAN_AllTime", "All Time", kBoards[0].id, kBoards[n - 1].id + 1, false);
      for (int i = 0; i < n; ++i) node(kBoards[i].id, kBoards[i].name, kBoards[i].title, 0, 0, i == n - 1);
      return true;
    }
    case 0x0A: {  // getLeaderboardGroup
      const Board* b = FindBoard(req);
      if (!b) break;
      const auto rows = BoardRows(*b);
      Tdf t;
      t.Int("ASCD", 0).Str("BNAM", b->name).Str("DESC", b->title).Int("LBSZ", int64_t(rows.size()));
      t.ListStructs("LIST", std::size(kBoardColumns));
      for (const auto& col : kBoardColumns) {
        // META is read by position, split on '|': alignment (CENTERED, RIGHT, or
        // anything else for left), width, header string id (0: use SDSC), then flags.
        t.Str("FRMT", "%d").Str("KIND", "int").Str("LDSC", col[1]).Str("META", &col == &kBoardColumns[0]   ? "CENTERED|60|0|0|0|0|0"
                         : &col == &kBoardColumns[1] ? "LEFT|220|0|0|0|0|0"
                                                     : "CENTERED|80|0|0|0|0|0")
            .Str("NAME", col[0]);
        t.Str("SDSC", col[1]).Int("TYPE", 0).End();
      }
      t.Str("META", kBoardMeta).Str("NAME", b->name).Str("SNAM", "wins");
      REXLOG_INFO("[FNC-BLAZE] leaderboard {}: {} player(s)", b->name, rows.size());
      c.Send(Reply(req, std::move(t)));
      return true;
    }
    case 0x0C: case 0x0D: case 0x0E: {  // getLeaderboard, getCenteredLeaderboard, getFilteredLeaderboard
      const Board* b = FindBoard(req);
      if (!b) break;
      const auto rows = BoardRows(*b);
      std::vector<size_t> pick;
      const int64_t count = std::clamp<int64_t>(FindField(req.body, "COUN").i, 0, 100);
      if (req.command == 0x0C) {
        const int64_t start = std::max<int64_t>(FindField(req.body, "STRT").i, 0);
        for (int64_t i = start; i < int64_t(rows.size()) && i < start + (count ? count : 100); ++i) pick.push_back(size_t(i));
      } else if (req.command == 0x0D) {
        const int64_t center = FindField(req.body, "CENT").i;
        int64_t at = 0;
        for (size_t i = 0; i < rows.size(); ++i) if (rows[i].id == center) at = int64_t(i);
        const int64_t span = count ? count : 10;
        const int64_t first = std::max<int64_t>(0, std::min<int64_t>(at - span / 2, int64_t(rows.size()) - span));
        for (int64_t i = first; i < int64_t(rows.size()) && i < first + span; ++i) pick.push_back(size_t(i));
      } else {
        const auto ids = FindIntList(req.body, "IDLS");
        for (size_t i = 0; i < rows.size(); ++i)
          if (std::find(ids.begin(), ids.end(), rows[i].id) != ids.end()) pick.push_back(i);
      }
      c.Send(Reply(req, BoardValues(rows, pick)));
      return true;
    }
    case 0x12: {  // getLeaderboardEntityCount
      const Board* b = FindBoard(req);
      Tdf t;
      t.Int("CNT", b ? int64_t(BoardRows(*b).size()) : 0);
      c.Send(Reply(req, std::move(t)));
      return true;
    }
  }
  return false;
}

bool HandleRequest(Connection& c, const Packet& req) {
  if (req.component == 4) return HandleGameManager(c, req);
  if (req.component == 7 && HandleStats(c, req)) return true;
  const u32 key = (u32(req.component) << 16) | req.command;
  switch (key) {
    case 0x08CA0001:  // OsdkDynamicMessaging getMessage
      if (const auto mode = FindField(req.body, "MODE").s; mode == "ONLINEHUB" || mode == "mainmenu")
        c.owc = false;
      return c.Send(Reply(req, MenuMessagesReply()));
    case 0x08CA0002: {  // OsdkDynamicMessaging getConfig -> ConfigResponse { CDRD, CERD, CMDI, CMMC }
      // All u16. With an empty reply (all zero) the game asked for messages
      // without pause, thousands of times a minute; with these it stops. What
      // each one means is a guess from its tag: refresh delay, refresh delay
      // after an error, display time, most messages kept.
      Tdf t;
      t.Int("CDRD", 600).Int("CERD", 300).Int("CMDI", 15).Int("CMMC", 5);
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x00190006: {  // AssociationLists getLists -> Lists { LMAP list<ListMembers> }, none kept
      Tdf t;
      t.ListStructs("LMAP", 0);
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x000B0640:    // Clubs getInvitations -> { CIST list<ClubMessage> }, none
    case 0x000B0B54: {  // Clubs getPetitions, the same
      Tdf t;
      t.ListStructs("CIST", 0);
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x0009000A: {  // Util userSettingsLoad { KEY, UID } -> UserSettingsResponse { DATA, KEY }
      const std::string k = FindField(req.body, "KEY").s;
      std::string value;
      if (LoadUserSetting(RequestUser(c, req), k, value)) {
        Tdf t;
        t.Str("DATA", value).Str("KEY", k);
        return c.Send(Reply(req, std::move(t)));
      }
      break;  // not kept: an error reply
    }
    case 0x000C0001:  // GameReportingLegacy submitGameReport
      ReportBout(c, req);
      return c.Send(Reply(req));
    case 0x08640002: {  // GameAward checkBeltAll
      Tdf t;
      t.ListStructs("BELT", 0);
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x0009001B: {  // boxerInfoLoadAll
      c.owc = true;
      std::vector<std::pair<std::string, std::string>> slots;
      for (const char* slot : {"BoxerH", "BoxerL", "BoxerM"}) {
        std::string value;
        if (LoadUserSetting(c.player.blaze_id, std::string("owc:") + slot, value) && !value.empty())
          slots.emplace_back(slot, value);
      }
      Tdf t;
      t.MapStrStr("SMAP", slots);
      // Optional extension ignored by the original Util response decoder.
      for (int i = 0; i < 3; ++i) {
        std::string value;
        int64_t total = 0;
        if (LoadUserSetting(c.player.blaze_id, "owc:xp:" + std::to_string(i), value))
          std::istringstream(value) >> total;
        t.Int(i == 0 ? "XPH" : i == 1 ? "XPM" : "XPL", total);
      }
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x0009001C: {  // boxerInfoSave
      const auto slot = FindField(req.body, "KEY").s;
      if (slot != "BoxerH" && slot != "BoxerL" && slot != "BoxerM") break;
      SaveUserSetting(c.player.blaze_id, "owc:" + slot, FindField(req.body, "DATA").s);
      return c.Send(Reply(req));
    }
    case 0x00090020: {  // boxerDataLoad
      std::string data;
      LoadUserSetting(c.player.blaze_id, "owc:details", data);
      std::istringstream in(data);
      std::vector<int64_t> details;
      int64_t v;
      while (details.size() < 32 && in >> v) details.push_back(v);
      Tdf t;
      t.ListInts("DTL", details);
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x00090021: {  // boxerDataSave
      if (req.body.size() < 6 || TagName(req.body.data()) != "DTL" ||
          req.body[3] != kList || req.body[4] != kInt) break;
      TdfReader r{req.body.data() + 5, req.body.data() + req.body.size()};
      if (r.Varint() != 32) break;
      std::ostringstream data;
      for (int i = 0; i < 32; ++i) data << r.Varint() << ' ';
      if (!r.ok) break;
      SaveUserSetting(c.player.blaze_id, "owc:details", data.str());
      return c.Send(Reply(req));
    }
    case 0x0009000B:  // Util userSettingsSave { DATA, KEY, UID }
      if (FindField(req.body, "KEY").s.starts_with("owc:")) break;
      SaveUserSetting(RequestUser(c, req), FindField(req.body, "KEY").s, FindField(req.body, "DATA").s);
      return c.Send(Reply(req));
    case 0x0009000C: {  // Util userSettingsLoadAll -> UserSettingsLoadAllResponse { SMAP map<str,str> }
      Tdf t;
      t.MapStrStr("SMAP", AllUserSettings(RequestUser(c, req)));
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x00090004: {  // Util localizeStrings { LANG, LSID list<str> } -> { SMAP map<str,str> }
      std::vector<std::pair<std::string, std::string>> text;
      for (auto& id : FindStrings(req.body, "LSID")) text.emplace_back(id, LocalText(id));
      Tdf t;
      t.MapStrStr("SMAP", text);
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x00010020: {  // Authentication listEntitlements -> Entitlements { NLST list<Entitlement> }, none
      Tdf t;
      t.ListStructs("NLST", 0);
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x08650004:  // ContentPush fetchServerConfigs
      return c.Send(Reply(req, FeatureConfigsReply()));
    case 0x08650005: {  // ContentPush fetchAllOnlineOWCChampion: no belt holders yet
      Tdf t;
      t.ListStructs("OWCV", 0);
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x08C90001:  // OSDKSettings fetchSettings
      return c.Send(Reply(req, FetchSettingsReply()));
    case 0x08C90002:  // OSDKSettings fetchSettingsGroups
      return c.Send(Reply(req, FetchSettingsGroupsReply()));
    case 0x00070003: {  // Stats getStatGroupList: StatGroupList { GRPS list<StatGroupSummary> }, none kept
      Tdf t;
      t.ListStructs("GRPS", 0);
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x00050001: {  // Redirector getServerInstance: the main server is this stand-in too.
      Tdf t;
      t.UnionStruct("ADDR", 0, "VALU").Str("HOST", "127.0.0.1").Int("IP", 0x7F000001).Int("PORT", 10041).End();
      t.Int("SECU", 0).Int("XDNS", 0);
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x00090007: {  // Util preAuth
      Tdf t;
      t.Str("ASRC", "300294");
      t.ListInts("CIDS", {0x1, 0x4, 0x5, 0x7, 0x9, 0xA, 0xB, 0xC, 0xD, 0xF, 0x19, 0x1C, 0x7802});
      t.Begin("CONF").MapStrStr("CONF", {{"pingPeriod", "15s"},
                                         {"voipHeadsetUpdateRate", "1000"},
                                         {"xlspConnectionIdleTimeout", "300"}}).End();
      t.Str("INST", "fightnight-2011-xbl2");
      t.Int("MINR", 0);
      t.Str("NASP", "cem_ea_id");
      t.Str("PILD", "");
      t.Str("PLAT", "xenon");
      t.Str("RSRC", "300294");
      t.Str("SVER", "Blaze 3.5.1.4 (FNC Reborn LAN stand-in)");
      return c.Send(Reply(req, std::move(t)));
    }
    case 0x000100AA: {  // Authentication xboxLogin {GTAG, MAIL, XUID}
      Player p;
      p.xuid = FindField(req.body, "XUID").i;
      p.name = FindField(req.body, "GTAG").s;
      p.blaze_id = (p.xuid & 0x7FFFFFFF) ? (p.xuid & 0x7FFFFFFF) : 1;
      if (p.name.empty()) p.name = "Player";
      Tdf t;
      t.Int("AGUP", 0).Str("LDHT", "").Int("NTOS", 0).Str("PCTK", "fnc-reborn-lan").Str("PRIV", "");
      t.Begin("SESS");
      t.Int("BUID", p.blaze_id).Int("FRST", 0).Str("KEY", "fnc-reborn-lan-" + std::to_string(p.blaze_id));
      t.Int("LLOG", NowSeconds()).Str("MAIL", "");
      t.Begin("PDTL").Str("DSNM", p.name).Int("LAST", NowSeconds()).Int("PID", p.blaze_id).Int("STAS", 0);
      t.Int("XREF", p.xuid).Int("XTYP", 1).End();
      t.Int("UID", p.blaze_id);
      t.End();
      t.Int("SPAM", 0).Str("THST", "").Str("TSUI", "").Str("TURI", "");
      {
        std::lock_guard l(g_conn_mutex);
        c.player = p;
        c.signed_in = true;
      }
      REXLOG_INFO("[FNC-BLAZE] {} signs in from {} (XUID {:016X})", p.name, fnc_lan::IpText(c.peer_ip),
                  uint64_t(p.xuid));
      const bool ok = c.Send(Reply(req, std::move(t)));
      SendUserAdded(c, p);
      return ok;
    }
    case 0x00090002: {  // Util ping
      Tdf t;
      t.Int("STIM", NowSeconds());
      return c.Send(Reply(req, std::move(t)));
    }
  }
  // Requests the game takes an empty reply to (nothing stored on the LAN).
  static const std::set<u32> empty_ok = {
      0x78020014,  // UserSessions updateNetworkInfo
      0x00090001,  // Util fetchClientConfig
      0x00090008,  // Util postAuth
      0x00090005,  // Util getTelemetryServer
      0x78020008,  // UserSessions updateHardwareFlags
      0x0001001E,  // Authentication getAccount
      0x0015000A,  // Rooms selectViewUpdates
      0x000F0002,  // Messaging fetchMessages
      0x000A0001,  // CensusData subscribe
      0x000B0A28,  // Clubs
      0x0007000F,  // Stats getKeyScopesMap
      0x000A0002,  // CensusData
      0x0015000B,  // Rooms selectCategoryUpdates
      0x00150096,  // Rooms
      0x000E0001,  // Mail updateMailSettings
      0x08D60002,  // OsdkTicker2 register: no ticker messages on the LAN
      0x08D60003,  // OsdkTicker2 getMessages
  };
  if (empty_ok.count(key)) return c.Send(Reply(req));
  // Anything else: an error reply, which the game handles; the log shows what
  // still needs an answer.
  REXLOG_WARN("[FNC-BLAZE] no answer for {} {:#x}/{:#x}, sending an error", ComponentName(req.component),
              req.component, req.command);
  Packet e = Reply(req);
  e.type = 0x3000;
  e.error = 1;
  return c.Send(e);
}

}  // namespace

// Read the last complete server snapshot so a second local copy also
// sees results even when it did not host the game.
std::vector<std::string> fnc_blaze::Standings() {
  std::ifstream f(UserFile());
  std::map<std::string, std::string> titles;
  std::map<std::pair<std::string, std::string>, std::string> rows;
  std::string line;
  while (std::getline(f, line)) {
    std::istringstream in(line);
    std::string id, k, v;
    if (!(in >> id >> k >> v)) continue;
    const auto key = FromHex(k);
    if (id == "0" && key.starts_with("owc:title:")) titles[key.substr(10)] = FromHex(v);
    if (!key.starts_with("owc:record:")) continue;
    std::istringstream row(FromHex(v));
    unsigned w, l, d, ko;
    if (!(row >> w >> l >> d >> ko)) continue;
    std::string name;
    std::getline(row >> std::ws, name);
    std::ostringstream result;
    result << name.substr(0, 15) << " " << w << "-" << l << "-" << d << " (" << ko << " KO)";
    rows[{key.substr(11), id}] = result.str();
  }
  std::vector<std::string> out;
  for (const auto& [entry, row] : rows) {
    const auto& [weight, id] = entry;
    std::string division = weight == "1" ? "MW" : weight == "0" ? "HW" : "LW";
    out.push_back(division + (titles[weight] == id ? " Champ " : " ") + row);
  }
  return out;
}

// The menus set a text value with sub_828327E0(ui, name, value) and copy the
// value without checking it. The main menu's message panel passes each field of
// its current message (Title, Text, Image, LinkData, Type, LinkHint), which is
// null when it has no message: EA's servers always sent some, so the game never
// met that, and the copy reads guest address 0. A missing value is given as
// empty text instead: the end of the game's own "LinkData" text, read-only.
namespace {
constexpr uint32_t kEmptyGuestText = 0x8210C600;
}
extern "C" void __imp__sub_828327E0(PPCContext& __restrict ctx, uint8_t* base);
extern "C" REX_FUNC(sub_828327E0) {
  if (ctx.r5.u32 == 0 && base[kEmptyGuestText] == 0) ctx.r5.u64 = kEmptyGuestText;
  __imp__sub_828327E0(ctx, base);
}

// A settings rule (game's sub_828A13A8): when setting object r6's value is r7,
// set setting r8 (an id) of settings group r4 to r9. The game looks the setting
// up in the group and uses it unchecked; EA's groups had settings ours may not
// (opening Head-to-Head asks for O_HM in a matchmaking group), which crashed at
// guest address 0. This is the same rule, skipping a setting that isn't there.
// Calls go to the same virtual functions: +12 is set, +80 value, +76 set value,
// and the group's +32 find setting.
// The Leaderboards screen's download job (sub_8295AF50: self, ?, folder,
// subfolder, board) asks the 'lead' service (slot 32) for the board's name and
// copies it without a check, which crashed on a tree it didn't expect. Skip the
// job when there is no name.
extern "C" void sub_82894AE8(PPCContext&, uint8_t*);
extern "C" void __imp__sub_8295AF50(PPCContext&, uint8_t*);
extern "C" REX_FUNC(sub_8295AF50) {
  PPCContext c = ctx;
  sub_82894AE8(c, base);
  c.r4.u64 = 0x6C656164;  // 'lead'
  rex::runtime::ResolveIndirectFunction(Load32(base, Load32(base, c.r3.u32) + 48))(c, base);
  const u32 svc = c.r3.u32;
  if (!svc) return;
  c.r4.u64 = ctx.r5.u64;
  c.r5.u64 = ctx.r6.u64;
  c.r6.u64 = ctx.r7.u64;
  rex::runtime::ResolveIndirectFunction(Load32(base, Load32(base, svc) + 32))(c, base);
  if (!c.r3.u32) {
    REXLOG_WARN("[FNC-BLAZE] no leaderboard at {}/{}/{}; not downloading", ctx.r5.s32, ctx.r6.s32, ctx.r7.s32);
    return;
  }
  __imp__sub_8295AF50(ctx, base);
}

extern "C" REX_FUNC(sub_828A13A8) {
  const u32 group = ctx.r4.u32, object = ctx.r6.u32, id = ctx.r8.u32;
  const int32_t when = ctx.r7.s32, value = ctx.r9.s32;
  auto call = [&](u32 self, u32 slot, u32 arg) -> u32 {
    ctx.r3.u64 = self;
    ctx.r4.u64 = arg;
    rex::runtime::ResolveIndirectFunction(Load32(base, Load32(base, self) + slot))(ctx, base);
    return ctx.r3.u32;
  };
  if (!call(object, 12, 0) || int32_t(call(object, 80, 0)) != when) return;
  const u32 setting = call(group, 32, id);
  if (!setting) {
    static std::mutex m;
    static std::set<std::string> told;
    const std::string name = GuestString(base, id, 32);
    std::lock_guard lock(m);
    if (told.insert(name).second) REXLOG_INFO("[FNC-BLAZE] settings rule skipped: no setting {} in its group", name);
    return;
  }
  if (!call(setting, 12, 0) || int32_t(call(setting, 80, 0)) == value) return;
  call(setting, 76, static_cast<u32>(value));
}

// The panel's other values come from getters that give null when it has no
// message; this one (the message's id as hex) reads the message without that
// check, so with none it reads guest address 8. It gives empty text instead.
// Its object: +12 the message list (+20 its count), +32 the current message.
// A menu value bound by name (game's sub_829A4D00(binder, name, out)): finds
// `name` in the binder's source (+24, virtual +32), converts what it finds
// through +28 and hands it to the binder's +64. The game doesn't check that the
// name was found; this is the same, skipping (and logging) a name that wasn't.
extern "C" REX_FUNC(sub_829A4D00) {
  const u32 self = ctx.r3.u32, name = ctx.r4.u32, out = ctx.r5.u32;
  const u32 source = Load32(base, self + 24), convert = Load32(base, self + 28);
  if (!source || !convert || !name || !base[name]) return;
  auto call = [&](u32 obj, u32 slot) { rex::runtime::ResolveIndirectFunction(Load32(base, Load32(base, obj) + slot))(ctx, base); };
  ctx.r3.u64 = source;
  ctx.r4.u64 = name;
  call(source, 32);
  const u32 found = ctx.r3.u32;
  if (!found) {
    static std::mutex m;
    static std::set<std::string> told;
    const std::string text = GuestString(base, name, 64);
    std::lock_guard lock(m);
    if (told.insert(text).second) REXLOG_INFO("[FNC-BLAZE] menu value {} not found, left empty", text);
    return;
  }
  ctx.r3.u64 = found;
  call(found, 8);
  ctx.r4.u64 = ctx.r3.u64;
  ctx.r3.u64 = convert;
  call(convert, 28);
  const u32 value = ctx.r3.u32;
  ctx.r3.u64 = out;
  ctx.r4.u64 = 1;
  call(out, 4);
  ctx.r3.u64 = self;
  ctx.r4.u64 = value;
  ctx.r5.u64 = found;
  ctx.r6.u64 = out;
  ctx.r7.u64 = 0;
  call(self, 64);
}

extern "C" void __imp__sub_82989190(PPCContext& __restrict ctx, uint8_t* base);
extern "C" REX_FUNC(sub_82989190) {
  const u32 list = Load32(base, ctx.r3.u32 + 12);
  if (!list || Load32(base, list + 20) <= Load32(base, ctx.r3.u32 + 32)) {
    ctx.r3.u64 = kEmptyGuestText;
    return;
  }
  __imp__sub_82989190(ctx, base);
}

FNC_TRACE(sub_827131D8)  // DirtySock SocketClose
FNC_TRACE(sub_826FF4C0)  // ProtoSSL reset
FNC_TRACE(sub_82700C70)  // ProtoSSL disconnect
FNC_TRACE(sub_82700F08)

// DirtySock SocketConnect(sock, addr, len) and SocketInfo(sock, selector, ...): results logged.
extern "C" void __imp__sub_82713330(PPCContext& __restrict ctx, uint8_t* base);
extern "C" REX_FUNC(sub_82713330) {
  __imp__sub_82713330(ctx, base);
  static std::atomic<int> left{10};
  if (left.fetch_sub(1) > 0) REXLOG_INFO("[FNC-BLAZE] SocketConnect -> {}", int32_t(ctx.r3.u32));
}
extern "C" void __imp__sub_82713808(PPCContext& __restrict ctx, uint8_t* base);
extern "C" REX_FUNC(sub_82713808) {
  const uint32_t sel = ctx.r4.u32;
  __imp__sub_82713808(ctx, base);
  static std::atomic<int> left{20};
  if (sel == 0x73746174 && left.fetch_sub(1) > 0) REXLOG_INFO("[FNC-BLAZE] SocketInfo('stat') -> {}", int32_t(ctx.r3.u32));
}
FNC_TRACE(sub_82603E48)  // Blaze connection: disconnect

// World Championship progression. The LAN server owns earned XP, and
// each local profile keeps its unspent balance and confirmed skill levels.
namespace {
using Growth = fnc_blaze::Growth;
struct Wallet {
  Growth current;
  int credited = 0;
};
std::mutex growth_mutex;
std::array<Wallet, 3> wallets;
std::array<int, 3> earnings{};
std::map<u32, std::vector<u8>> streams;
bool loaded_growth = false;
std::string GrowthFile() {
  return "FNCReborn_owc_" + std::to_string(fnc_lan::PlayerId()) + ".txt";
}
bool Valid(const Growth& g) {
  return g.id >= 200 && g.id <= 299 && g.xp >= 0 && g.xp <= 9999999 &&
         std::all_of(g.boosts.begin(), g.boosts.end(), [](int x) { return x >= -1 && x <= 3; }) &&
         std::all_of(g.skills.begin(), g.skills.end(), [](int x) { return x >= 0 && x <= 20; });
}
void LoadGrowth() {
  if (loaded_growth) return;
  loaded_growth = true;
  std::ifstream file(GrowthFile());
  std::string line;
  while (std::getline(file, line)) {
    int slot;
    Wallet w;
    std::istringstream row(line);
    if (!(row >> slot >> w.current.id >> w.credited >> w.current.xp)) continue;
    for (auto& v : w.current.skills) row >> v;
    if (!row || slot < 0 || slot >= 3 || w.credited < 0 || !Valid(w.current)) continue;
    row >> w.current.max_athleticism;  // optional for existing saves
    if (row) {
      auto tiers = w.current.boosts;
      for (int& tier : tiers) row >> tier;
      if (row && std::all_of(tiers.begin(), tiers.end(), [](int v) { return v >= -1 && v <= 3; }))
        w.current.boosts = tiers;
    }
    wallets[slot] = w;
  }
}
bool SaveGrowth() {
  const auto path = GrowthFile(), tmp = path + ".tmp";
  std::ofstream file(tmp, std::ios::trunc);
  for (int i = 0; i < 3; ++i) {
    const auto& w = wallets[i];
    if (!Valid(w.current)) continue;
    file << i << ' ' << w.current.id << ' ' << w.credited << ' ' << w.current.xp;
    for (int v : w.current.skills) file << ' ' << v;
    file << ' ' << w.current.max_athleticism;
    for (int tier : w.current.boosts) file << ' ' << tier;
    file << '\n';
  }
  file.close();
  if (file && MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
  REXLOG_WARN("[OWC] Cannot save {}", path);
  return false;
}

// TCP can split or coalesce replies. Observe only boxerInfoLoadAll.
void ObserveGrowth(u32 sock, const u8* bytes, size_t size) {
  std::lock_guard lock(growth_mutex);
  if (!bytes) { streams.erase(sock); return; }
  auto& buf = streams[sock];
  buf.insert(buf.end(), bytes, bytes + size);
  while (buf.size() >= 12) {
    auto word = [&](size_t at) { return size_t(buf[at]) * 256 + buf[at+1]; };
    const size_t header = word(8) & 16 ? 14 : 12;
    if (buf.size() < header) break;
    const size_t len = word(0) + (header == 14 ? word(12) << 16 : 0);
    if (len > 1024 * 1024) { buf.clear(); break; }
    if (buf.size() < header + len) break;
    if (word(2) == 9 && word(4) == 0x1b && word(6) == 0 && word(8) == 0x1000) {
      std::vector<u8> body(buf.begin() + header, buf.begin() + header + len);
      for (int i = 0; i < 3; ++i) {
        auto field = FindField(body, i == 0 ? "XPH" : i == 1 ? "XPM" : "XPL");
        if (field.found && field.i >= 0 && field.i <= 2000000600) earnings[i] = int(field.i);
      }
      REXLOG_INFO("[OWC] Server XP {} {} {}", earnings[0], earnings[1], earnings[2]);
    }
    buf.erase(buf.begin(), buf.begin() + header + len);
  }
}

// The TU2 roster adds eight words before the three created boxer IDs.
#ifdef FNC_TU2
constexpr u32 kOwcIds = 59 * 4;  // sub_824AE0F8
#else
constexpr u32 kOwcIds = 51 * 4;  // sub_824AAD48
#endif
int Division(u8* base, int id) {
  if (id < 200 || id > 299) return -1;

  u32 roster = Load32(base, 0x82FCA674);
  if (roster) for (int i = 0; i < 3; ++i)
    if (Load32(base, roster + kOwcIds + 4*i) == u32(id)) return i;
  return -1;
}
Growth ReadBoxer(u8* base, u32 fields) {
  Growth g;
  g.id = Load32(base, fields);
  g.xp = Load32(base, fields + 199*4);
  for (int i = 0; i < 17; ++i) g.skills[i] = Load32(base, fields + (110+i)*4);
  return g;
}
}  // namespace

fnc_blaze::Growth fnc_blaze::Boxer(int division) {
  std::lock_guard lock(growth_mutex);
  LoadGrowth();
  return wallets.at(division).current;
}
bool fnc_blaze::EditBoxer(int division, const Growth& before, const Growth& after) {
  std::lock_guard lock(growth_mutex);
  auto& g = wallets.at(division).current;
  if (!Valid(after) || g.id != after.id || g.id != before.id || g.skills != before.skills ||
      g.xp != before.xp || g.boosts != before.boosts || g.max_athleticism != before.max_athleticism) return false;
  g = after;
  if (SaveGrowth()) return true;
  g = before;
  return false;
}

// The hub synchronizes slots 0..2 with the online balance. Seed that
// operation before it can replace saved XP with the stand-in's default zero.
extern "C" void __imp__sub_82D07EF8(PPCContext&, uint8_t*);
extern "C" void sub_82D07EF8(PPCContext& ctx, uint8_t* base) {
  {
    std::lock_guard lock(growth_mutex);
    LoadGrowth();
    const u32 roster = Load32(base, 0x82FCA674);
    if (roster) for (int i = 0; i < 3; ++i) {
      const int id = Load32(base, roster + kOwcIds + i*4);
      auto& w = wallets[i];
      REXLOG_INFO("[OWC] slot {} id {} balance {} server {}", i,id,w.current.xp,earnings[i]);
      // Missing slots can be transient during login or server failover.
      if (id < 200 || id > 299) continue;
      if (w.current.id && w.current.id != id) {
        // Skills belong to a boxer, unspent XP to the division.
        w.current.skills = {};
        w.current.max_athleticism = false;
        w.current.boosts.fill(-1);
        w.current.id = 0;
      }
      const int delta = std::max(0, earnings[i] - w.credited);
      w.current.xp = std::min(9999999, w.current.xp + delta);
      w.credited = std::max(w.credited, earnings[i]);
      Store32(base, ctx.r3.u32 + 52 + 4*i, w.current.xp);
    }
  }
  __imp__sub_82D07EF8(ctx, base);
  std::lock_guard lock(growth_mutex);
  SaveGrowth();
}

// Created boxer record constructor. Apply the local skills to the new
// working copy only. The game still calculates ratings and purchase costs.
extern "C" void __imp__sub_82D97520(PPCContext&, uint8_t*);
extern "C" void sub_82D97520(PPCContext& ctx, uint8_t* base) {
  const int id = ctx.r4.u32;
  __imp__sub_82D97520(ctx, base);
  const int i = Division(base, id);
  if (i < 0) return;
  const u32 fields = Load32(base, ctx.r3.u32 + 36);
  if (!fields || Load32(base, fields) != u32(id)) return;
  std::lock_guard lock(growth_mutex);
  if (!loaded_growth) return;
  auto& g = wallets[i].current;
  if (!g.id) {
    auto original = ReadBoxer(base, fields);
    original.xp = g.xp;
    if (!Valid(original)) return;
    g = original;
    REXLOG_INFO("[OWC] Initialized {} XP {} jab {} straight {} chin {}", id,g.xp,g.skills[0],g.skills[1],g.skills[16]);
    SaveGrowth();
  }
  if (g.id != id) return;
  Store32(base, fields + 199*4, g.xp);

  for (int n = 0; n < 17; ++n) Store32(base, fields + (110+n)*4, g.skills[n]);
}

// The created-boxer field interface sits 140 bytes into the record.
// Only override reads for the local OWC roster. This leaves the original
// values intact when Max is turned off or the editor returns to defaults.
namespace {
int AthleticOverride(u8* base, u32 boxer, u32 field) {
  if (!boxer || Load32(base, boxer) != 0x821FC6B0) return -1;
  const u32 data = Load32(base, boxer - 104);
  if (!data) return -1;
  const int id = Load32(base, data);
  const int slot = Division(base, id);
  if (slot < 0) return -1;
  std::lock_guard lock(growth_mutex);
  const auto& g = wallets[slot].current;
  if (!loaded_growth || g.id != id) return -1;
  if (field >= 127 && field <= 132) return g.max_athleticism ? 100 : -1;
  if (field < 206 || field > 211) return -1;
  // Game catalogue: three consecutive IDs per attribute, worth +2/+4/+6.
  const int tier = g.boosts[field-206];
  return tier > 0 ? int(field-206)*3 + tier : tier;
}
}

extern "C" void __imp__sub_82D6CAE0(PPCContext&, uint8_t*);
extern "C" void sub_82D6CAE0(PPCContext& ctx, uint8_t* base) {
  const auto field = ctx.r4.u32;
  if ((field >= 127 && field <= 132) || (field >= 206 && field <= 211)) {
    const int value = AthleticOverride(base, ctx.r3.u32, field);
    if (value >= 0) { ctx.r3.u32 = value; return; }
  }
  __imp__sub_82D6CAE0(ctx, base);
}

// Boxer Growth can recompute the base from style (field 109), bypassing
// the six stored ratings. Apply Max to that result as well.
extern "C" void __imp__sub_82DA5F90(PPCContext&, uint8_t*);
extern "C" void sub_82DA5F90(PPCContext& ctx, uint8_t* base) {
  const u32 boxer = ctx.r4.u32, n = ctx.r5.u32;
  __imp__sub_82DA5F90(ctx, base);
  if (n < 6 && AthleticOverride(base, boxer, 127+n) == 100) ctx.r3.u32 = 100;
}

// Honor the editor's equipped tier only in the two rating panels and
// the fight attribute calculation. Leave inventory and other boxers alone.
extern "C" void __imp__sub_82D66998(PPCContext&, uint8_t*);
extern "C" void sub_82D66998(PPCContext& ctx, uint8_t* base) {
  const u32 id = ctx.r3.u32;
  if (id >= 1 && id <= 18) {
    u32 boxer = 0;
    if (ctx.lr == 0x82DDFFC4 || ctx.lr == 0x82DE045C) boxer = Load32(base, ctx.r1.u32 + 80);
    else if (ctx.lr == 0x82D9483C) boxer = ctx.r28.u32;
    if (boxer && AthleticOverride(base, boxer, 206+(id-1)/3) == int(id)) {
      ctx.r3.u32 = 1;
      return;
    }
  }
  __imp__sub_82D66998(ctx, base);
}

// Only committed Boxer Growth purchases should reduce the wallet. Preview
// operations can change fields without committing them.
extern "C" void __imp__sub_82D70B28(PPCContext&, uint8_t*);
extern "C" void sub_82D70B28(PPCContext& ctx, uint8_t* base) {
  const auto obj = ctx.r3.u32;
  if (*Host(base, obj + 84) && Load32(base, obj) == 0x821FC760 && Load32(base, obj + 140) == 0x821FC6B0) {
    const u32 data = Load32(base, obj + 36), dirty = Load32(base, obj + 88);
    const int i = data ? Division(base, Load32(base, data)) : -1;
    if (i >= 0 && dirty) {
      std::lock_guard lock(growth_mutex);
      auto& g = wallets[i].current;
      auto snapshot = ReadBoxer(base, data);
      if (Valid(snapshot) && snapshot.id == g.id) {
        bool changed = false;
        for (int n = 0; n < 17; ++n) {
          if (*Host(base, dirty + 110+n) && g.skills[n] != snapshot.skills[n]) {
            g.skills[n] = snapshot.skills[n];
            changed = true;
          }
        }
        if (*Host(base, dirty + 199) && snapshot.xp < g.xp) {
          g.xp = snapshot.xp;
          changed = true;
        }
        if (changed) {
          REXLOG_INFO("[OWC] Committed {} XP {} jab {}", g.id,g.xp,g.skills[0]);
          SaveGrowth();
        }
      }
    }
  }
  __imp__sub_82D70B28(ctx, base);
}
