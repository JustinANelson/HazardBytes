#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace hb {

std::filesystem::path get_executable_path(); // empty if unknown
std::filesystem::path get_executable_dir();
bool is_portable_mode(int argc, char** argv);
std::filesystem::path resolve_config_dir(std::string_view app_name, bool portable);
std::string format_bytes(std::uint64_t bytes);

} // namespace hb
