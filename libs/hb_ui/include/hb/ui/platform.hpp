#pragma once

#include <filesystem>
#include <string>

namespace hb::ui {

bool reveal_in_file_manager(const std::filesystem::path& path);
bool open_path(const std::filesystem::path& path);

bool is_running_elevated();
bool relaunch_elevated(const std::string& args);
bool move_to_recycle_bin(const std::filesystem::path& path, std::string* error_out = nullptr);

} // namespace hb::ui
