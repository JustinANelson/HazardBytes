#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace hb::deck {

struct DeckEntry {
    std::string id;
    std::string name;
    std::string group;       // e.g. "Homelab", "Networking", "Projects"
    std::string kind = "Host"; // "Host", "Service", "Project"
    std::string host;
    int ssh_port = 22;
    std::string ssh_user;
    std::string ssh_key;
    int check_port = 0;      // 0 = ICMP ping, >0 = TCP port check
    std::string web_url;
    std::string smb_path;
    std::string folder_path;
    std::string custom_cmd;
    std::string mac;
    std::string notes;
    std::vector<std::string> snippets;
};

enum class HealthState : std::uint8_t {
    Unknown = 0,
    Checking = 1,
    Up = 2,
    Down = 3,
    Local = 4,
};

struct HealthResult {
    HealthState state = HealthState::Unknown;
    int rtt_ms = -1;
    std::string detail;
};

std::string make_entry_id();

bool save_deck(const std::filesystem::path& path, const std::vector<DeckEntry>& entries);
std::vector<DeckEntry> load_deck(const std::filesystem::path& path, bool* unreadable = nullptr);

std::vector<DeckEntry> import_ssh_config(const std::filesystem::path& path);
std::vector<DeckEntry> import_net_scan_csv(const std::filesystem::path& path);

HealthResult check_entry_health(const DeckEntry& entry, int timeout_ms = 600);

std::string build_ssh_command_args(const DeckEntry& e);
bool launch_ssh(const DeckEntry& e, std::string* err = nullptr);
bool launch_rdp(const DeckEntry& e, std::string* err = nullptr);
bool launch_url_or_path(const std::string& target, std::string* err = nullptr);
bool launch_terminal_in_folder(const std::filesystem::path& dir, std::string* err = nullptr);
bool launch_custom_command(const std::string& cmd, const std::filesystem::path& cwd, std::string* err = nullptr);

} // namespace hb::deck
