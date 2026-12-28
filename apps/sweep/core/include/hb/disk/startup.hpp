#pragma once

#include "hb/disk/triage.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hb::disk {

enum class StartupSource : std::uint8_t {
    HkcuRun = 0,
    HkcuRunOnce = 1,
    HklmRun = 2,
    HklmRunOnce = 3,
    HklmRun32 = 4,
    UserStartupFolder = 5,
    CommonStartupFolder = 6,
    ScheduledTask = 7,
};

struct StartupEntry {
    std::string name;
    std::string command;
    std::string executable_path;
    std::string location_detail;
    StartupSource source = StartupSource::HkcuRun;
    bool enabled = true;
    bool can_toggle = false;
    bool requires_admin = false;
    bool target_exists = false;
    bool suspicious_location = false;
    SignatureInfo signature{};
};

const char* startup_source_name(StartupSource s);
std::string extract_executable_path(std::string_view command_line);
bool is_suspicious_startup_path(std::string_view exe_path);
std::vector<StartupEntry> enumerate_startup_entries(bool include_microsoft_tasks = false);
void verify_startup_signatures(std::vector<StartupEntry>& entries, std::atomic<bool>* cancel_flag = nullptr);
bool set_startup_entry_enabled(const StartupEntry& entry, bool enable, std::string* error_out = nullptr);

} // namespace hb::disk
