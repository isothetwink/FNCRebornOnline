// FNC Reborn - options menu.
//
// Opens with F1, or by holding Start on the controller for 3/4 of a second.
// A centred panel of "Label  < value >" rows: Up/Down (D-pad, left stick or
// arrow keys) select, Left/Right change, A / Enter chooses, B / Esc closes.
// Every change is set at once and saved to FNCReborn.toml; a few only take
// effect the next time the game starts, and say so.
//
// Layout and behaviour follow the Blitz: The League II recomp's menu (itself
// adapted from darkuni's recomp menus, MIT License), rebuilt on this SDK's
// ImGui dialog API.
//
// Controller input comes from the game's own XamInputGetState calls (replaced
// below): the menu reads the buttons from there, and while it is open the game
// is handed an idle controller so nothing leaks into it.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <imgui.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/window.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "fnc_blaze.h"
#include "fnc_config.h"
#include "fnc_lan.h"

REXCVAR_DEFINE_STRING(fnc_test_input, "", "Game",
                      "Testing: a file whose button names are pressed on pad 1 (see fnc_menu.cpp)");

namespace fnc_fps {
void SetVisible(bool on);
bool IsVisible();
}  // namespace fnc_fps

namespace {

using Clock = std::chrono::steady_clock;

// ---- controller, as the game reads it --------------------------------------
// XINPUT_GAMEPAD buttons.
constexpr uint16_t kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008, kStart = 0x0010,
                   kBack = 0x0020, kA = 0x1000, kB = 0x2000;
constexpr auto kHoldToOpen = std::chrono::milliseconds(750);

std::atomic<bool> g_open{false};          // the menu is showing
std::atomic<bool> g_open_request{false};  // Start was held: open on the next draw
std::atomic<uint32_t> g_pad{0};           // buttons (low 16) of all pads, plus stick directions
// Stick directions, folded into g_pad above the buttons.
constexpr uint32_t kStickUp = 1u << 16, kStickDown = 1u << 17, kStickLeft = 1u << 18, kStickRight = 1u << 19;
std::array<std::atomic<uint32_t>, 4> g_pad_by_user{};
// After the menu closes the game keeps getting an idle pad until every button
// is let go, so the press that closed it doesn't reach the game.
std::atomic<bool> g_wait_release{false};

uint32_t Directions(int16_t lx, int16_t ly) {
  constexpr int kDead = 16000;
  uint32_t d = 0;
  if (ly > kDead) d |= kStickUp;
  if (ly < -kDead) d |= kStickDown;
  if (lx < -kDead) d |= kStickLeft;
  if (lx > kDead) d |= kStickRight;
  return d;
}

// ---- settings --------------------------------------------------------------
enum class Kind { Choice, Text, Info, Action };

struct Option {
  const char* label;  // shown
  const char* value;  // cvar text
};

struct Row {
  const char* section;  // header drawn above the first row of a group, or nullptr
  const char* label;
  const char* cvar;     // nullptr for actions and info rows
  Kind kind;
  std::vector<Option> options;  // Choice rows
  bool is_string;               // saved quoted in FNCReborn.toml
  bool restart;                 // takes effect the next time the game starts
  const char* note;
};

enum RowId {
  kFullscreen, kVsync, kFrameRate, kResScale, kAntiAlias, kFpsCounter,
  kCamera, kCameraView, kUnlockAll,
#ifdef FNC_TU2
  kBareKnuckles,
#endif
  kLanPlay, kLanName, kLanAddress, kLanUseAddress, kLanPeers, kLanEaServer, kLanEaStatus, kOwcRecords, kGrowth,
  kClose, kQuit, kRowCount
};

const std::vector<Row>& Rows() {
  static const std::vector<Row> rows = {
      {"DISPLAY", "Display mode", "fullscreen", Kind::Choice, {{"Window", "false"}, {"Fullscreen", "true"}},
       false, false, "F11 also switches between fullscreen and a window."},
      {nullptr, "VSync", "vsync", Kind::Choice, {{"Off", "false"}, {"On", "true"}}, false, false,
       "Waits for the screen's refresh: no tearing, a little more input lag."},
      {nullptr, "Frame rate", "fnc_frame_rate", Kind::Choice,
       {{"30 (original)", "30"}, {"60", "60"}, {"120", "120"}, {"144", "144"}}, false, true,
       "The retail game runs at 30."},
      {nullptr, "Render resolution", "resolution_scale", Kind::Choice,
       {{"720p", "1"}, {"1440p", "2"}, {"2160p", "3"}}, false, true,
       "The game's internal resolution. Higher needs a faster graphics card."},
      {nullptr, "Anti-aliasing", "swap_post_effect", Kind::Choice,
       {{"Off", "none"}, {"FXAA", "fxaa"}, {"FXAA extreme", "fxaa_extreme"}}, true, false,
       "Smooths jagged edges."},
      {nullptr, "FPS counter", "fnc_show_fps", Kind::Choice, {{"Off", "false"}, {"On", "true"}}, false, false,
       "Frames per second, in the top-left corner."},
      {"CAMERA", "Player camera", "fnc_fp_enable", Kind::Choice, {{"Off", "false"}, {"On", "true"}}, false,
       true, "Back on the controller (or F2) switches between the TV camera and the player camera."},
      {nullptr, "Player camera view", "fnc_view_first_person", Kind::Choice,
       {{"Behind your boxer", "false"}, {"First person", "true"}}, false, true,
       "What the player camera shows."},
      {"EXTRAS", "Unlock All", "fnc_unlock_all", Kind::Choice, {{"Off", "false"}, {"On", "true"}}, false, false,
       "Unlock boxers, costumes and venues without changing your save. Reopen the selection screen."},
#ifdef FNC_TU2
      {nullptr, "Bare Knuckles", "fnc_bare_knuckles", Kind::Choice, {{"Off", "false"}, {"On", "true"}}, false, false,
       "Requires Legends Pack. For LAN, both players must choose the same setting before searching. Also applies to local Fight Now."},
#endif
      {"LAN PLAY", "LAN play", "fnc_lan_play", Kind::Choice, {{"Off", "false"}, {"On", "true"}}, false, false,
       "The game's Xbox LIVE menus find and join games hosted on your local network. Change it outside online play."},
      {nullptr, "Your name", "fnc_lan_name", Kind::Text, {}, true, false,
       "Shown to other players. Empty: your profile's name. Enter to type (keyboard)."},
      {nullptr, "This PC's address", nullptr, Kind::Info, {}, false, false,
       "Other players on your network find your games by themselves. Give them this address if they can't."},
      {nullptr, "Use address", "fnc_lan_address", Kind::Text, {}, true, false,
       "The address to give out. Empty: automatic (your VPN LAN address when Other PCs has an address on it). "
       "Type your Radmin/Tailscale address here if the one above is wrong. Restart the game after changing it."},
      {nullptr, "Other PCs", "fnc_lan_peers", Kind::Text, {}, true, false,
       "Addresses to also look for games at, comma separated (VPN LANs, networks that block broadcasts)."},
      {nullptr, "EA server", "fnc_lan_ea_server", Kind::Choice,
       {{"Automatic", "auto"}, {"This PC", "this_pc"}, {"Another PC", "other_pc"}}, true, false,
       "The game goes online through EA's servers, which are gone: one PC on your network runs a stand-in that "
       "everyone uses. Automatic: the first PC to go online. Another PC: only use one found on your network or "
       "at Other PCs."},
      {nullptr, "EA server in use", nullptr, Kind::Info, {}, false, false,
       "Chosen each time the game connects to EA."},
      {nullptr, "OWC records", nullptr, Kind::Info, {}, false, false,
       "Left/right cycles local server records by division (wins, losses, draws and KOs). Reopen to refresh."},
      {nullptr, "OWC stat editor", nullptr, Kind::Action, {}, false, false,
       "Edit XP, skills and athleticism for your local World Championship boxer. Open from the OWC hub."},
      {"", "Close menu", nullptr, Kind::Action, {}, false, false, "Back to the game."},
      {nullptr, "Quit game", nullptr, Kind::Action, {}, false, false, "Closes FNC Reborn."},
  };
  return rows;
}

int CurrentIndex(const Row& r) {
  const std::string cur = rex::cvar::GetFlagByName(r.cvar);
  if (std::string(r.cvar) == "fnc_frame_rate") {  // a double: the nearest option
    const double v = std::atof(cur.c_str());
    int best = 1;
    double bd = 1e9;
    for (int i = 0; i < int(r.options.size()); ++i) {
      const double d = std::fabs(std::atof(r.options[i].value) - v);
      if (d < bd) { bd = d; best = i; }
    }
    return best;
  }
  for (int i = 0; i < int(r.options.size()); ++i)
    if (cur == r.options[i].value) return i;
  return 0;
}

class OptionsMenu : public rex::ui::ImGuiDialog {
 public:
  OptionsMenu(rex::ui::ImGuiDrawer* drawer, rex::ui::Window* window)
      : rex::ui::ImGuiDialog(drawer), window_(window) {}

  void Toggle() {
    if (g_open.load()) Hide(); else Show();
  }

 protected:
  void OnDraw(ImGuiIO& io) override {
    if (g_open_request.exchange(false) && !g_open.load()) Show();
    if (!g_open.load()) return;

    // ---- input
    const uint32_t pad = g_pad.load();
    const uint32_t pressed = pad & ~last_pad_;
    last_pad_ = pad;
    const auto now = Clock::now();
    // Held Up/Down repeat.
    const uint32_t vert = pad & (kUp | kDown | kStickUp | kStickDown);
    if (vert != repeat_dir_) {
      repeat_dir_ = vert;
      repeat_at_ = now + std::chrono::milliseconds(400);
    }
    bool repeat = false;
    if (vert && now >= repeat_at_) {
      repeat = true;
      repeat_at_ = now + std::chrono::milliseconds(110);
    }
    auto key = [&](ImGuiKey k) { return !editing_ && ImGui::IsKeyPressed(k, true); };
    int move = 0, change = 0;
    bool activate = false, back = false;
    if (!wait_release_) {
      if ((pressed & (kUp | kStickUp)) || (repeat && (vert & (kUp | kStickUp))) || key(ImGuiKey_UpArrow)) move = -1;
      if ((pressed & (kDown | kStickDown)) || (repeat && (vert & (kDown | kStickDown))) || key(ImGuiKey_DownArrow)) move = 1;
      if ((pressed & (kLeft | kStickLeft)) || key(ImGuiKey_LeftArrow)) change = -1;
      if ((pressed & (kRight | kStickRight)) || key(ImGuiKey_RightArrow)) change = 1;
      if ((pressed & kA) || key(ImGuiKey_Enter) || key(ImGuiKey_KeypadEnter) || key(ImGuiKey_Space)) activate = true;
      if ((pressed & (kB | kStart | kBack)) || key(ImGuiKey_Escape)) back = true;
    } else if (!(pad & 0xFFFF)) {
      wait_release_ = false;  // the press that opened the menu is let go
    }

    if (growth_open_) { DrawGrowth(io, move, change, activate, back); return; }

    const auto& rows = Rows();
    if (move && !editing_) {
      sel_ = (sel_ + move + kRowCount) % kRowCount;
      quit_armed_ = false;
    }

    // ---- draw
    const float scale = std::clamp(io.DisplaySize.y / 720.f, 1.0f, 3.0f);
    const float width = std::min(io.DisplaySize.x - 40.f, 720.f * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(width, 0), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24 * scale, 18 * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6 * scale);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_AlwaysAutoResize;
    if (ImGui::Begin("##fnc_options", nullptr, flags)) {
      ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.15f * scale);
      const ImU32 accent = IM_COL32(230, 170, 40, 255), dim = IM_COL32(150, 150, 150, 255),
                  text = IM_COL32(235, 235, 235, 255);
      ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.6f * scale);
      ImGui::TextColored(ImColor(accent), "FNC REBORN OPTIONS");
      ImGui::PopFont();
      ImGui::Spacing();

      const float value_x = width * 0.45f;
      for (int i = 0; i < kRowCount; ++i) {
        const Row& r = rows[i];
        if (r.section) {
          ImGui::Spacing();
          if (*r.section) ImGui::TextColored(ImColor(dim), "%s", r.section);
          else ImGui::Separator();
        }
        ImGui::PushID(i);
        const bool selected = i == sel_;
        const ImVec2 row_min = ImGui::GetCursorScreenPos();
        // The whole row is clickable: a click selects and chooses it, a right click goes back.
        if (ImGui::Selectable("##row", selected, ImGuiSelectableFlags_AllowOverlap,
                              ImVec2(0, ImGui::GetTextLineHeightWithSpacing()))) {
          if (!editing_ || sel_ != i) {
            if (editing_) EndEdit(false);
            sel_ = i;
            activate = true;
            change = 0;
          }
        }
        if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right) && sel_ == i) change = -1;
        ImGui::SameLine(0, 0);
        ImGui::SetCursorScreenPos(row_min);
        ImGui::TextColored(ImColor(selected ? accent : text), "%s%s", r.label,
                           r.restart && RestartPending(i) ? "  *" : "");
        if (r.kind != Kind::Action) {
          ImGui::SameLine(value_x);
          if (editing_ && selected) {
            if (focus_edit_) {
              ImGui::SetKeyboardFocusHere();
              focus_edit_ = false;
            }
            ImGui::SetNextItemWidth(width - value_x - 30 * scale);
            const bool done = ImGui::InputText("##edit", edit_buf_.data(), edit_buf_.size(),
                                               ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
            if (done) EndEdit(true);
            else if (ImGui::IsKeyPressed(ImGuiKey_Escape) || (pressed & kB)) EndEdit(false);
          } else {
            const std::string v = ValueText(i);
            ImGui::TextColored(ImColor(selected ? text : dim), r.kind == Kind::Choice ? "< %s >" : "%s", v.c_str());
          }
        } else if (i == kQuit && quit_armed_) {
          ImGui::SameLine(value_x);
          ImGui::TextColored(ImColor(accent), "Press again to quit");
        }
        ImGui::PopID();
      }

      ImGui::Spacing();
      ImGui::Separator();
      const Row& cur = rows[sel_];
      std::string note = cur.note ? cur.note : "";
      if (cur.restart && RestartPending(sel_)) note += "  Applies the next time you start the game.";
      ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - 48 * scale);
      ImGui::TextColored(ImColor(text), "%s", note.c_str());
      ImGui::PopTextWrapPos();
      ImGui::Spacing();
      ImGui::TextColored(ImColor(dim), "%s",
                         editing_ ? "Type, then Enter to keep or Esc to cancel."
                                  : "Up/Down select   Left/Right change   A/Enter choose   B/Esc close   * = after restart");
      ImGui::PopFont();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);

    // ---- act (after drawing, so a click and a key do the same thing)
    if (editing_) return;
    if (back) { Hide(); return; }
    const Row& r = rows[sel_];
    switch (r.kind) {
      case Kind::Choice:
        if (change || activate) Step(sel_, change ? change : 1);
        break;
      case Kind::Text:
        if (activate) StartEdit(sel_);
        break;
      case Kind::Info:
        if (sel_ == kOwcRecords && !standings_.empty() && (change || activate))
          standing_ = (standing_ + (change < 0 ? standings_.size() - 1 : 1)) % standings_.size();
        break;
      case Kind::Action:
        if (!activate) break;
        if (sel_ == kGrowth) {
          SelectDivision(division_);
          if (!draft_.id) for (int d : {1, 0, 2}) if (fnc_blaze::Boxer(d).id) { SelectDivision(d); break; }
          growth_open_ = true;
          boosts_open_ = false;
          cursor_ = 1;
        }
        if (sel_ == kClose) Hide();
        if (sel_ == kQuit) {
          if (quit_armed_) {
            REXLOG_INFO("[FNC-MENU] quit from the options menu");
            if (window_) window_->RequestClose();
          }
          quit_armed_ = !quit_armed_;
        }
        break;
    }
  }

 private:
  std::vector<std::string> standings_;
  size_t standing_ = 0;

  bool growth_open_ = false, boosts_open_ = false;
  int division_ = 1, cursor_ = 1;
  fnc_blaze::Growth original_, draft_;
  std::string message_;

  void SelectDivision(int d) {
    division_ = (d + 3) % 3;
    original_ = draft_ = fnc_blaze::Boxer(division_);
    message_.clear();
  }
  void DrawGrowth(ImGuiIO& io, int move, int change, bool activate, bool back) {
    if (back) {
      if (boosts_open_) { boosts_open_ = false; cursor_ = 22; }
      else growth_open_ = false;
      return;
    }
    static constexpr const char* attributes[] = {
        "Strength", "Speed", "Endurance", "Conditioning", "Toughness", "Reflexes"};
    static constexpr const char* tiers[] = {"Game default", "None", "Bronze +2", "Silver +4", "Gold +6"};
    static constexpr const char* divisions[] = {"Heavyweight", "Middleweight", "Lightweight"};
    static constexpr const char* skills[] = {
        "Jab head", "Straight head", "Jab body", "Straight body",
        "Left hook head", "Right hook head", "Left uppercut head", "Right uppercut head",
        "Left hook body", "Right hook body", "Left uppercut body", "Right uppercut body",
        "Combinations", "Blocking", "Head movement", "Heart", "Chin"};
    // Share the draft, save button and division picker across both pages.
    static constexpr int boost_rows[] = {0,21,26,27,28,29,30,31,32,33,34,23,24,25};
    const int rows = boosts_open_ ? int(sizeof(boost_rows) / sizeof(boost_rows[0])) : 26;
    cursor_ = (cursor_ + move + rows) % rows;
    const float scale = std::clamp(io.DisplaySize.y / 720.f, 0.8f, 3.f);
    const auto gold = ImVec4(0.96f, 0.72f, 0.28f, 1.f);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x/2, io.DisplaySize.y/2), ImGuiCond_Always, ImVec2(.5f,.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(620*scale, io.DisplaySize.x-24),0), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(.97f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20*scale,14*scale));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8*scale, boosts_open_ ? 6*scale : 2*scale));
    if (ImGui::Begin("##owc_growth", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_AlwaysAutoResize)) {
      ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.15f * scale);
      ImGui::TextColored(gold, "WORLD CHAMPIONSHIP    /    %s", boosts_open_ ? "ATHLETICISM BOOSTS" : "STAT EDITOR");
      ImGui::Separator();
      int total = 0;
      for (int value : draft_.skills) total += value;
      for (int row = 0; row < rows; ++row) {
        const int i = boosts_open_ ? boost_rows[row] : row;
        if (i == 2 || i == 19 || i == 24 || i == 26 || i == 32) ImGui::Separator();
        const char* label = i == 0 ? "Division" : i == 1 ? "Available XP" :
            i < 19 ? skills[i-2] : i == 19 ? "Add 100,000 XP" : i == 20 ? "Max all skills" :
            i == 21 ? "Max athleticism" : i == 22 ? "Athleticism boosts  >" :
            i == 23 ? "Undo unsaved edits" : i == 24 ? "Apply changes" :
            i == 25 ? (boosts_open_ ? "Back to skills" : "Back") :
            i < 32 ? attributes[i-26] : i == 32 ? "Equip all gold" :
            i == 33 ? "Remove all boosts" : "Use game defaults";
        ImGui::PushID(i);
        if (ImGui::Selectable(label, cursor_ == row)) { cursor_ = row; activate = true; }
        if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
          cursor_ = row;
          change = -1;
        }
        if (i < 19 || i == 20 || i == 21 || (i >= 26 && i < 32)) {
          ImGui::SameLine(320*scale);
          if (!i) ImGui::Text("< %s >", divisions[division_]);
          else if (!draft_.id) ImGui::TextDisabled("--");
          else if (i >= 26) ImGui::Text("< %s >", tiers[draft_.boosts[i-26]+1]);
          else if (i == 21) ImGui::Text("< %s >", draft_.max_athleticism ? "100 / 100" : "Off");
          else if (i == 20) ImGui::Text("%d / 220 levels", total);
          else if (i == 1) ImGui::TextColored(gold, "< %d >", draft_.xp);
          else ImGui::Text("< %2d / 20 >", draft_.skills[i-2]);
        }
        ImGui::PopID();
      }
      ImGui::Separator();
      ImGui::TextWrapped("%s", !draft_.id ? "Enter the OWC hub with a boxer in this division first." :
          !message_.empty() ? message_.c_str() :
          "Arrows adjust. Click to increase, right-click to decrease. Apply, then reopen Boxer Growth.");
      if (boosts_open_) ImGui::TextWrapped("Ratings cap at 100. Turn Max off to see boost gains. Back keeps pending edits.");
      else ImGui::TextColored(gold,"Max skills exceeds the 220-level budget. B / Esc discards edits.");
      ImGui::PopFont();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    if (!activate && !change) return;
    message_.clear();
    const int step = change ? change : 1;
    const int action = boosts_open_ ? boost_rows[cursor_] : cursor_;
    if (!action) SelectDivision(division_ + step);
    else if (action == 25) {
      if (boosts_open_) { boosts_open_ = false; cursor_ = 22; }
      else growth_open_ = false;
    } else if (action == 22) { boosts_open_ = true; cursor_ = 2; }
    else if (action == 23) SelectDivision(division_);
    else if (!draft_.id) return;
    else if (action >= 26 && action < 32) {
      auto& tier = draft_.boosts[action-26];
      tier = (tier + 1 + step + 5) % 5 - 1;
    } else if (activate && action == 32) draft_.boosts.fill(3);
    else if (activate && action == 33) draft_.boosts.fill(0);
    else if (activate && action == 34) draft_.boosts.fill(-1);
    else if (action == 1) draft_.xp = std::clamp(draft_.xp + 1000*step, 0, 9999999);
    else if (action < 19) {
      auto& v = draft_.skills[action-2];
      v = std::clamp(v + step, 1, 20);
    } else if (activate && action == 19) draft_.xp = std::min(9999999, draft_.xp + 100000);
    else if (activate && action == 20) draft_.skills.fill(20);
    else if (action == 21) draft_.max_athleticism = !draft_.max_athleticism;
    else if (activate && action == 24) {
      if (fnc_blaze::EditBoxer(division_, original_, draft_)) {
        original_ = draft_;
        message_ = "Saved. Reopen Boxer Growth to see the changes.";
      } else message_ = "Could not save. Reload with Undo and check the save folder.";
    }
  }

  void Show() {
    growth_open_ = false;
    standings_ = fnc_blaze::Standings();
    standing_ = 0;
    sel_ = std::clamp(sel_, 0, kRowCount - 1);
    quit_armed_ = false;
    editing_ = false;
    // The press that opened the menu (Start, F1) must not also act in it.
    wait_release_ = true;
    last_pad_ = g_pad.load();
    g_open.store(true);
  }
  void Hide() {
    if (editing_) EndEdit(false);
    g_open.store(false);
    g_wait_release.store(true);
  }

  bool RestartPending(int i) const {
    const Row& r = Rows()[i];
    if (!r.cvar) return false;
    auto it = std::find_if(started_values_.begin(), started_values_.end(),
                           [&](const auto& p) { return p.first == i; });
    return it != started_values_.end() && it->second != rex::cvar::GetFlagByName(r.cvar);
  }

  std::string ValueText(int i) const {
    const Row& r = Rows()[i];
    switch (r.kind) {
      case Kind::Choice: return r.options[CurrentIndex(r)].label;
      case Kind::Text: {
        const std::string v = rex::cvar::GetFlagByName(r.cvar);
        if (!v.empty()) return v;
        if (i == kLanName) return fnc_lan::Name().empty() ? "Profile name" : fnc_lan::Name();
        return "None";
      }
      case Kind::Info: {
        if (i == kOwcRecords) return standings_.empty() ? "No local results" : standings_[standing_];
        if (i == kLanEaStatus) return fnc_blaze::Status();
        std::string a = fnc_lan::Address();
        if (fnc_lan::CopyNumber() > 1) a += "  (copy " + std::to_string(fnc_lan::CopyNumber()) + " on this PC)";
        return a;
      }
      default: return "";
    }
  }

  void RememberStart(int i) {
    const Row& r = Rows()[i];
    if (!r.restart) return;
    for (auto& p : started_values_) if (p.first == i) return;
    started_values_.push_back({i, rex::cvar::GetFlagByName(r.cvar)});
  }

  void Step(int i, int dir) {
    const Row& r = Rows()[i];
    RememberStart(i);
    const int n = int(r.options.size());
    const int next = (CurrentIndex(r) + dir + n) % n;
    const char* v = r.options[next].value;
    fnc_config::SetAndSave(r.cvar, v, r.is_string);
    const bool on = std::string(v) == "true";
    if (i == kFullscreen && window_) window_->SetFullscreen(on);
    if (i == kFpsCounter) fnc_fps::SetVisible(on);
  }

  void StartEdit(int i) {
    const std::string cur = rex::cvar::GetFlagByName(Rows()[i].cvar);
    edit_buf_.fill(0);
    std::memcpy(edit_buf_.data(), cur.data(), std::min(cur.size(), edit_buf_.size() - 1));
    editing_ = true;
    focus_edit_ = true;
  }
  void EndEdit(bool keep) {
    editing_ = false;
    if (!keep) return;
    const Row& r = Rows()[sel_];
    std::string v(edit_buf_.data());
    v.erase(0, v.find_first_not_of(" \t"));
    v.erase(v.find_last_not_of(" \t") + 1);
    if (sel_ == kLanName && v.size() > 15) v.resize(15);  // a gamertag is at most 15 characters
    v.erase(std::remove(v.begin(), v.end(), '"'), v.end());
    fnc_config::SetAndSave(r.cvar, v, r.is_string);
  }

  rex::ui::Window* window_;
  int sel_ = 0;
  bool quit_armed_ = false;
  bool wait_release_ = false;
  bool editing_ = false;
  bool focus_edit_ = false;
  std::array<char, 128> edit_buf_{};
  uint32_t last_pad_ = 0;
  uint32_t repeat_dir_ = 0;
  Clock::time_point repeat_at_{};
  std::vector<std::pair<int, std::string>> started_values_;  // restart rows: value when the game started
};

std::unique_ptr<OptionsMenu> g_menu;

// The runtime's own XamInputGetState.
using Export = void (*)(PPCContext&, uint8_t*);
Export OriginalInputGetState() {
  static const Export f = [] {
    for (const char* dll : {"rexruntime.dll", "rexxam.dll"})
      if (HMODULE m = GetModuleHandleA(dll))
        if (auto p = GetProcAddress(m, "__imp__XamInputGetState")) return reinterpret_cast<Export>(p);
    REXLOG_WARN("[FNC-MENU] runtime XamInputGetState not found");
    return Export(nullptr);
  }();
  return f;
}

inline uint8_t* Host(uint8_t* base, uint32_t a) { return base + a + (a >= 0xE0000000u ? 0x1000u : 0u); }

// ---- test input ------------------------------------------------------------
// For testing without a controller or window focus: with fnc_test_input set to
// a file, button names written to it (a b x y start back up down left right lb
// rb, or "wait") are pressed on pad 1 one at a time, ~150 ms each with ~250 ms
// between, and the file is emptied as they are read.
uint16_t TestButton(const std::string& t) {
  static const std::pair<const char*, uint16_t> names[] = {
      {"a", kA}, {"b", kB}, {"x", 0x4000}, {"y", 0x8000}, {"start", kStart}, {"back", kBack},
      {"up", kUp}, {"down", kDown}, {"left", kLeft}, {"right", kRight}, {"lb", 0x0100}, {"rb", 0x0200}};
  for (auto& [n, b] : names) if (t == n) return b;
  return 0;
}

uint16_t TestInput() {
  const std::string path = REXCVAR_GET(fnc_test_input);
  if (path.empty()) return 0;
  static std::mutex m;
  static std::vector<std::string> queue;
  static Clock::time_point next_read{}, press_end{}, release_end{};
  static uint16_t held = 0;
  std::lock_guard lock(m);
  const auto now = Clock::now();
  if (now >= next_read) {
    next_read = now + std::chrono::milliseconds(100);
    if (FILE* f = std::fopen(path.c_str(), "r+b")) {
      char word[32];
      bool any = false;
      while (std::fscanf(f, "%31s", word) == 1) { queue.push_back(word); any = true; }
      std::fclose(f);
      if (any) if (FILE* t = std::fopen(path.c_str(), "wb")) std::fclose(t);
    }
  }
  if (held && now < press_end) return held;
  if (held) { held = 0; release_end = now + std::chrono::milliseconds(250); }
  if (now < release_end || queue.empty()) return 0;
  const std::string t = queue.front();
  queue.erase(queue.begin());
  if (t == "wait") { release_end = now + std::chrono::seconds(1); return 0; }
  held = TestButton(t);
  press_end = now + std::chrono::milliseconds(150);
  if (held) REXLOG_INFO("[FNC-TEST] press {}", t);
  return held;
}

}  // namespace

namespace fnc_menu {
void Install(rex::ui::ImGuiDrawer* drawer, rex::ui::Window* window) {
  g_menu = std::make_unique<OptionsMenu>(drawer, window);
  rex::ui::RegisterBind("bind_options_menu", "F1", "Open / close the options menu", [] {
    if (g_menu) g_menu->Toggle();
  });
}
}  // namespace fnc_menu

// XamInputGetState(user, flags, XINPUT_STATE*): XINPUT_STATE {u32 packet,
// XINPUT_GAMEPAD {u16 buttons, u8 lt, u8 rt, s16 lx, ly, rx, ry}}, big-endian.
extern "C" REX_FUNC(__imp__XamInputGetState) {
  const uint32_t user = ctx.r3.u32, state = ctx.r5.u32;
  if (auto f = OriginalInputGetState()) f(ctx, base);
  if (!state || ctx.r3.u32 != 0) {
    if (user < 4) g_pad_by_user[user].store(0);
    return;
  }
  uint8_t* s = Host(base, state);
  if (user == 0) {
    if (const uint16_t t = TestInput()) {
      const uint16_t b = uint16_t(((s[4] << 8) | s[5]) | t);
      s[4] = uint8_t(b >> 8);
      s[5] = uint8_t(b);
    }
  }
  const uint16_t buttons = uint16_t((s[4] << 8) | s[5]);
  const int16_t lx = int16_t((s[8] << 8) | s[9]), ly = int16_t((s[10] << 8) | s[11]);
  if (user < 4) {
    g_pad_by_user[user].store(buttons | Directions(lx, ly));
    uint32_t all = 0;
    for (auto& p : g_pad_by_user) all |= p.load();
    g_pad.store(all);
  }

  // Start held for kHoldToOpen opens the menu. While Start is down the game
  // doesn't see it (so a hold doesn't also open the game's pause menu); a short
  // press reaches the game when it is let go, held for kTapLength.
  constexpr auto kTapLength = std::chrono::milliseconds(120);
  static std::atomic<int64_t> start_since{0};   // 0 up, >0 down since, -1 opened the menu
  static std::atomic<int64_t> tap_until{0};
  const int64_t now = Clock::now().time_since_epoch().count();
  bool start_for_game = false;
  if (buttons & kStart) {
    if (!g_open.load()) {
      const int64_t since = start_since.load();
      if (since == 0) start_since.store(now);
      else if (since > 0 && Clock::duration(now - since) >= kHoldToOpen) {
        start_since.store(-1);  // once per hold
        g_open_request.store(true);
      }
    }
  } else {
    const int64_t since = start_since.exchange(0);
    if (since > 0 && !g_open.load()) tap_until.store(now + Clock::duration(kTapLength).count());
    start_for_game = now < tap_until.load();
  }

  // A copy driven by fnc_test_input takes it even when its window isn't in front.
  const bool testing = !std::string(REXCVAR_GET(fnc_test_input)).empty();
  bool blank = g_open.load() || g_open_request.load() || (!testing && fnc_lan::ShouldBlankInput());
  if (g_wait_release.load()) {
    if (buttons) blank = true;
    else g_wait_release.store(false);
  }
  if (blank) {
    std::memset(s + 4, 0, 12);
    return;
  }
  uint16_t game_buttons = uint16_t(buttons & ~kStart);
  if (start_for_game) game_buttons |= kStart;
  if (game_buttons != buttons) {
    s[4] = uint8_t(game_buttons >> 8);
    s[5] = uint8_t(game_buttons);
  }
}
