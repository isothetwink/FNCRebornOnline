// FNC Reborn - saving settings to FNCReborn.toml. See fnc_config.h.

#include "fnc_config.h"

#include <fstream>
#include <mutex>
#include <regex>
#include <sstream>

#include <rex/cvar.h>
#include <rex/logging.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fnc_config {

std::filesystem::path TomlPath() {
#ifdef _WIN32
  wchar_t buf[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  return std::filesystem::path(std::wstring(buf, n)).parent_path() / "FNCReborn.toml";
#else
  return "FNCReborn.toml";
#endif
}

namespace {
std::mutex g_file_mutex;

std::string Quote(std::string_view v) {
  std::string out = "\"";
  for (char c : v) {
    if (c == '"' || c == '\\') out += '\\';
    out += c;
  }
  return out + "\"";
}
}  // namespace

void Save(std::string_view key, std::string_view value, bool is_string) {
  std::lock_guard lock(g_file_mutex);
  const auto path = TomlPath();
  std::string text;
  {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    text = ss.str();
  }
  const std::string k(key);
  const std::string line = k + " = " + (is_string ? Quote(value) : std::string(value));
  // The value up to a trailing comment; the comment is kept.
  const std::regex re("(^|\\n)[ \\t]*" + k + "[ \\t]*=[ \\t]*(\"(?:[^\"\\\\\\n]|\\\\.)*\"|[^#\\r\\n]*?)([ \\t]*(#[^\\r\\n]*)?)(?=\\r?\\n|$)");
  std::smatch m;
  if (std::regex_search(text, m, re)) {
    std::string comment = m[3].str();
    text.replace(size_t(m.position(0)), size_t(m.length(0)), m[1].str() + line + comment);
  } else {
    if (!text.empty() && text.back() != '\n') text += "\n";
    text += line + "\n";
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
}

bool SetAndSave(std::string_view key, std::string_view value, bool is_string) {
  const bool ok = rex::cvar::SetFlagByName(key, value);
  if (ok) Save(key, value, is_string);
  REXLOG_INFO("[FNC-CONFIG] {} = {} ({})", key, value, ok ? "saved" : "refused");
  return ok;
}

}  // namespace fnc_config
