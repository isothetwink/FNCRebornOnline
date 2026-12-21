// FNC Reborn - saving settings to FNCReborn.toml (next to the exe).
//
// The SDK reads FNCReborn.toml at startup. Settings changed in game (the
// Settings > DISPLAY tab, the F1 / hold-Start options menu) are set on the
// running cvar and written back to that file, one `key = value` line each,
// keeping the rest of the file (comments included) as it is.

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace fnc_config {

std::filesystem::path TomlPath();

// Rewrites (or appends) one `key = value` line. A string value is quoted.
void Save(std::string_view key, std::string_view value, bool is_string);

// Sets the cvar now and saves it. Returns false if the cvar refused the value.
bool SetAndSave(std::string_view key, std::string_view value, bool is_string);

}  // namespace fnc_config
