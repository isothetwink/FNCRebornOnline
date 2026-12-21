// Game-specific function overrides for Fight Night Champion (default.xex v0.0.0.3,
// media 2DC50868). Addresses are only valid for that executable.
//
// Recompiled functions are weak symbols; defining one here replaces it, and
// __imp__<name> is always the original.

#include <rex/cvar.h>
#ifdef FNC_TU2
#include "fnc_dlc.h"
#endif
#include <rex/logging.h>
#include <rex/ppc.h>

REXCVAR_DEFINE_DOUBLE(fnc_frame_rate, 60.0, "Game",
                      "Frame rate cap. The retail game runs at 30. Set 30 to restore it.");

// ---------------------------------------------------------------------------
// 60 FPS.
// sub_827C6380 builds one of the game's fixed-rate frame timers; f1 = rate in Hz,
// which sub_827C5E60 turns into a tick period (timebase / rate). The game makes
// exactly two, each once:
//   sub_822A9570 -> 30 Hz (constant 0x82008430), returns to 0x822A9594  <- changed
//   sub_822AA558 -> 60 Hz (constant 0x82008454), returns to 0x822AA580  <- untouched
// The community "Unlock FPS" patch for TU2 (illusion, xenia-canary/game-patches)
// raises the same 30.0 constant (it sits at 0x82008574 in TU2).
// ---------------------------------------------------------------------------
extern "C" void __imp__sub_827C6380(PPCContext& __restrict ctx, uint8_t* base);
extern "C" void sub_827C6380(PPCContext& __restrict ctx, uint8_t* base) {
  if (ctx.lr == 0x822A9594 && ctx.f1.f64 == 30.0) {
    double rate = REXCVAR_GET(fnc_frame_rate);
    if (rate >= 10.0 && rate <= 240.0 && rate != 30.0) {
      REXLOG_INFO("[FNC-60FPS] frame timer 30 Hz -> {:.0f} Hz (fnc_frame_rate)", rate);
      ctx.f1.f64 = rate;
    } else {
      REXLOG_INFO("[FNC-60FPS] frame timer left at 30 Hz (fnc_frame_rate = {})", rate);
    }
  }
  __imp__sub_827C6380(ctx, base);
}

REXCVAR_DEFINE_BOOL(fnc_unlock_all, false, "Game",
                    "Unlock all local boxers, costumes and venues in the selection menus.");

// IsCharacterLocked and the roster attribute reader both query this
// tri-state field. Only promote locked entries. Leave missing IDs (-1)
// alone so a missing asset does not become a selectable boxer.
extern "C" void __imp__sub_82D9B338(PPCContext&, uint8_t*);
extern "C" void sub_82D9B338(PPCContext& ctx, uint8_t* base) {
#ifdef FNC_TU2
  const auto id = ctx.r3.u32;
#endif
  __imp__sub_82D9B338(ctx, base);
#ifdef FNC_TU2
  // The Legends Pack registers 13 boxer records. The LAN service has no
  // store response for them. Only enable records the game actually found.
  if (id >= 800 && id <= 812 && fnc_dlc::legends_installed && ctx.r3.u32 == 0)
    ctx.r3.u64 = 1;
#endif
  if (ctx.r3.u32 == 0 && REXCVAR_GET(fnc_unlock_all)) ctx.r3.u64 = 1;
}

// IsVenueLocked negates this query. The retail IsCostumeLocked callback
// at 82692B18 already returns false.
extern "C" void __imp__sub_82D952D8(PPCContext&, uint8_t*);
extern "C" void sub_82D952D8(PPCContext& ctx, uint8_t* base) {
  if (REXCVAR_GET(fnc_unlock_all)) ctx.r3.u64 = 1;
  else __imp__sub_82D952D8(ctx, base);
}
