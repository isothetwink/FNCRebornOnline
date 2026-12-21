#include <cstring>
#include "fnc_dlc.h"

// TU2's GetCharacter callback runs when Fight Now builds boxer selection.
// Use the game's own EnterBareKnucklesMode implementation, which also
// updates match settings. The native IsBareKnucklesMode checks mode 2.
REXCVAR_DEFINE_BOOL(fnc_bare_knuckles, false, "Game", "Bare Knuckles for Fight Now and matching LAN searches.");
extern "C" void sub_82DB8298(PPCContext&, uint8_t*);
extern "C" void sub_82DD30E0(PPCContext&, uint8_t*);
extern "C" void __imp__sub_82DF21A8(PPCContext&, uint8_t*);
extern "C" void sub_82DF21A8(PPCContext& ctx, uint8_t* base) {
  if (fnc_dlc::legends_installed && REXCVAR_GET(fnc_bare_knuckles)) {
    auto read = [base](uint32_t addr) {
      uint32_t value;
      std::memcpy(&value, base + addr + (addr >= 0xE0000000u ? 0x1000u : 0u), sizeof(value));
      return __builtin_bswap32(value);
    };
    const uint32_t mode = read(0x83061F28);
    if (mode && read(mode + 8) == 2 && read(0x82FE1E30) && read(0x82FF4028)) {
      PPCContext local = ctx;
      sub_82DD30E0(local, base);
      if (!local.r3.u32) {
        sub_82DB8298(local, base);
        sub_82DD30E0(local, base);
        REXLOG_INFO("[TU2] Fight Now Bare Knuckles active = {}", local.r3.u32);
      }
    }
  }
  __imp__sub_82DF21A8(ctx,base);
}
