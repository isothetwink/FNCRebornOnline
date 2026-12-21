#pragma once
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xam/content_manager.h>

namespace fnc_dlc {
namespace fs = std::filesystem;
inline bool legends_installed = false;

// Install only local FNC Marketplace packages. The SDK reads the STFS
// directory and license metadata and writes its own common-content headers.
inline void Import(rex::Runtime* runtime, const fs::path& game) {
  auto* kernel = runtime->kernel_state();
  if (!kernel || kernel->title_id() != 0x45410915) return;
  const auto exe = rex::filesystem::GetExecutableFolder();
  const auto common = runtime->user_data_root() / "0000000000000000" / "45410915";
  const auto installed = common / "00000002";
  int added = 0, existing = 0, failed = 0;
  for (const auto& dir : {exe / "dlc" / "00000002", exe.parent_path() / "dlc" / "00000002",
                          game.parent_path().parent_path() / "dlc" / "00000002"}) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) continue;
    fs::directory_iterator it(dir, ec);
    for (; !ec && it != fs::directory_iterator{}; it.increment(ec)) {
      const auto& path = it->path();
      const auto name = rex::path_to_utf8(path.filename());
      if (name.size() != 42 || name.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos ||
          !it->is_regular_file(ec) || it->is_symlink(ec)) continue;
      const auto header = common / "Headers" / "00000002" / (name + ".header");
      if (fs::is_regular_file(installed / name / "info.dlc", ec) &&
          fs::is_regular_file(installed / name / "dlc.toc", ec) && fs::is_regular_file(header, ec)) {
        ++existing;
        continue;
      }
      std::array<char, 0x364> bytes{};
      std::ifstream input(path, std::ios::binary);
      if (!input.read(bytes.data(), bytes.size()) ||
          (memcmp(bytes.data(), "LIVE", 4) && memcmp(bytes.data(), "PIRS", 4)) ||
          memcmp(bytes.data()+0x344, "\0\0\0\2", 4) ||
          memcmp(bytes.data()+0x360, "\x45\x41\x09\x15", 4) ||
          it->file_size(ec) < 0xC000 || ec) {
        REXLOG_WARN("[FNC-DLC] Skipping invalid or foreign content {}", name);
        ++failed;
        continue;
      }
      input.close();
      uint32_t result;
      try {
        result = kernel->content_manager()->InstallContent(path);
      } catch (const std::exception& e) {
        REXLOG_WARN("[FNC-DLC] Cannot import {} ({})", name, e.what());
        ++failed;
        continue;
      }
      if (result == 0 && fs::is_regular_file(header, ec)) ++added;
      else {
        REXLOG_WARN("[FNC-DLC] Could not install {} ({:#x})", name, result);
        ++failed;
      }
    }
    if (ec) REXLOG_WARN("[FNC-DLC] Cannot finish scanning directory ({})", ec.message());
    REXLOG_INFO("[FNC-DLC] {} installed, {} already installed, {} failed", added, existing, failed);
    break;
  }
  std::error_code ec;
  const auto legends = installed / "E40F674A98DA244CD018C51ACA9815966328CED345" / "dlc/data/xenon";
  legends_installed = fs::is_regular_file(legends / "dlc_main.big", ec) &&
                      fs::is_regular_file(legends / "gameexplorer/char/dlc_ge_char.big", ec);
  REXLOG_INFO("[FNC-DLC] Legends Pack archives present = {}", legends_installed);
}
}  // namespace fnc_dlc
