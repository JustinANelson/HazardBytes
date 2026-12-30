#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace hb {

// The path as UTF-8 text. Unlike path::string() it never throws: Windows allows file names that
// are not valid Unicode, and one of those must not end the app.
std::string path_utf8(const std::filesystem::path& p);

// A folder from an environment variable such as APPDATA; empty if it is not set. std::getenv() returns
// Windows' old single-byte text, which breaks for user names with accents or non-Latin letters.
std::filesystem::path env_path(const char* name);

// Writes a neighbouring temporary file first and then swaps it in, so a full disk or a crash
// leaves the existing file as it was.
bool write_file_atomic(const std::filesystem::path& path, std::string_view bytes, std::string* error_out = nullptr);

} // namespace hb
