#include "hb/deck/deck.hpp"
#include "hb/files.hpp"
#include "hb/net/net.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <shellapi.h>
#endif

namespace hb::deck {
namespace {

std::string trim(std::string_view sv) {
    std::size_t a = 0;
    while (a < sv.size() && std::isspace(static_cast<unsigned char>(sv[a]))) ++a;
    std::size_t b = sv.size();
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1]))) --b;
    return std::string(sv.substr(a, b - a));
}

std::string escape_val(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') continue;
        else out.push_back(c);
    }
    return out;
}

std::string unescape_val(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char n = s[i + 1];
            if (n == 'n') { out.push_back('\n'); ++i; continue; }
            if (n == '\\') { out.push_back('\\'); ++i; continue; }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string to_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::vector<std::string> parse_csv_row(const std::string& line) {
    std::vector<std::string> cols;
    std::string cur;
    bool in_q = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (in_q) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    cur.push_back('"');
                    ++i;
                } else {
                    in_q = false;
                }
            } else {
                cur.push_back(c);
            }
        } else {
            if (c == '"') in_q = true;
            else if (c == ',') { cols.push_back(cur); cur.clear(); }
            else if (c != '\r') cur.push_back(c);
        }
    }
    cols.push_back(cur);
    return cols;
}

#ifdef _WIN32
std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool has_wt_exe() {
    wchar_t buf[MAX_PATH]{};
    return SearchPathW(nullptr, L"wt.exe", nullptr, MAX_PATH, buf, nullptr) > 0;
}

bool spawn_cmdline(const std::string& cmdline, const std::filesystem::path& cwd, std::string* err) {
    std::wstring wcmd = utf8_to_wide(cmdline);
    std::vector<wchar_t> buf(wcmd.begin(), wcmd.end());
    buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const std::wstring wdir = cwd.empty() ? std::wstring{} : cwd.wstring();
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        wdir.empty() ? nullptr : wdir.c_str(), &si, &pi)) {
        if (err) *err = "CreateProcessW failed (error " + std::to_string(GetLastError()) + ").";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
#endif

} // namespace

std::string make_entry_id() {
    static std::atomic<std::uint64_t> counter{1};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return "e_" + std::to_string(now) + "_" + std::to_string(counter.fetch_add(1));
}

bool save_deck(const std::filesystem::path& path, const std::vector<DeckEntry>& entries) {
    std::error_code ec;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    std::filesystem::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << "# HazardBytes Deck inventory (Git-friendly plain text)\n";
        for (const auto& e : entries) {
            out << "\n[entry]\n";
            out << "id=" << escape_val(e.id.empty() ? make_entry_id() : e.id) << '\n';
            out << "name=" << escape_val(e.name) << '\n';
            out << "group=" << escape_val(e.group) << '\n';
            out << "kind=" << escape_val(e.kind) << '\n';
            out << "host=" << escape_val(e.host) << '\n';
            out << "ssh_port=" << e.ssh_port << '\n';
            out << "ssh_user=" << escape_val(e.ssh_user) << '\n';
            out << "ssh_key=" << escape_val(e.ssh_key) << '\n';
            out << "check_port=" << e.check_port << '\n';
            out << "web_url=" << escape_val(e.web_url) << '\n';
            out << "smb_path=" << escape_val(e.smb_path) << '\n';
            out << "folder_path=" << escape_val(e.folder_path) << '\n';
            out << "custom_cmd=" << escape_val(e.custom_cmd) << '\n';
            out << "mac=" << escape_val(e.mac) << '\n';
            out << "notes=" << escape_val(e.notes) << '\n';
            for (const auto& sn : e.snippets) {
                if (!sn.empty()) out << "snippet=" << escape_val(sn) << '\n';
            }
        }
        out.flush();
        if (!out) {
            out.close();
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }

#ifdef _WIN32
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
#else
    std::filesystem::rename(tmp, path, ec);
    return !ec;
#endif
}

std::vector<DeckEntry> load_deck(const std::filesystem::path& path, bool* unreadable) {
    std::vector<DeckEntry> out;
    std::ifstream in(path, std::ios::binary);
    if (unreadable) {
        std::error_code ec;
        *unreadable = !in && std::filesystem::exists(path, ec);
    }
    if (!in) return out;

    DeckEntry cur;
    bool in_entry = false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string t = trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;
        if (t == "[entry]") {
            if (in_entry && !cur.name.empty()) out.push_back(std::move(cur));
            cur = DeckEntry{};
            in_entry = true;
            continue;
        }
        if (!in_entry) continue;
        const std::size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = trim(std::string_view(t).substr(0, eq));
        const std::string v = unescape_val(std::string_view(t).substr(eq + 1));

        if (k == "id") cur.id = v;
        else if (k == "name") cur.name = v;
        else if (k == "group") cur.group = v;
        else if (k == "kind") cur.kind = v;
        else if (k == "host") cur.host = v;
        else if (k == "ssh_port") { try { cur.ssh_port = std::stoi(v); } catch (...) {} }
        else if (k == "ssh_user") cur.ssh_user = v;
        else if (k == "ssh_key") cur.ssh_key = v;
        else if (k == "check_port") { try { cur.check_port = std::stoi(v); } catch (...) {} }
        else if (k == "web_url") cur.web_url = v;
        else if (k == "smb_path") cur.smb_path = v;
        else if (k == "folder_path") cur.folder_path = v;
        else if (k == "custom_cmd") cur.custom_cmd = v;
        else if (k == "mac") cur.mac = v;
        else if (k == "notes") cur.notes = v;
        else if (k == "snippet") cur.snippets.push_back(v);
    }
    if (in_entry && !cur.name.empty()) out.push_back(std::move(cur));
    return out;
}

std::vector<DeckEntry> import_ssh_config(const std::filesystem::path& path) {
    std::vector<DeckEntry> out;
    std::ifstream in(path);
    if (!in) return out;

    DeckEntry cur;
    bool active = false;
    auto flush = [&]() {
        if (!active) return;
        if (cur.host.empty()) cur.host = cur.name;
        if (!cur.name.empty()) {
            if (cur.id.empty()) cur.id = make_entry_id();
            cur.group = "SSH Imported";
            cur.kind = "Host";
            cur.check_port = cur.ssh_port > 0 ? cur.ssh_port : 22;
            out.push_back(std::move(cur));
        }
        cur = DeckEntry{};
        active = false;
    };

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        std::size_t sep = t.find_first_of(" \t=");
        if (sep == std::string::npos) continue;
        const std::string key = to_lower(std::string_view(t).substr(0, sep));
        std::string val = trim(std::string_view(t).substr(sep + 1));
        if (!val.empty() && val.front() == '=') val = trim(std::string_view(val).substr(1));

        if (key == "host") {
            flush();
            if (val.find('*') != std::string::npos || val.find('?') != std::string::npos) {
                active = false;
                continue;
            }
            const std::size_t sp = val.find_first_of(" \t");
            cur.name = (sp == std::string::npos) ? val : val.substr(0, sp);
            cur.host = cur.name;
            active = !cur.name.empty();
        } else if (active) {
            if (key == "hostname") cur.host = val;
            else if (key == "user") cur.ssh_user = val;
            else if (key == "port") { try { cur.ssh_port = std::stoi(val); } catch (...) {} }
            else if (key == "identityfile") cur.ssh_key = val;
        }
    }
    flush();
    return out;
}

std::vector<DeckEntry> import_net_scan_csv(const std::filesystem::path& path) {
    std::vector<DeckEntry> out;
    std::ifstream in(path);
    if (!in) return out;

    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (first) {
            first = false;
            if (to_lower(line).find("ip,") == 0) continue;
        }
        if (trim(line).empty()) continue;
        const auto cols = parse_csv_row(line);
        if (cols.empty() || cols[0].empty()) continue;

        DeckEntry e;
        e.id = make_entry_id();
        e.host = cols[0];
        const std::string hostname = (cols.size() > 1) ? cols[1] : "";
        e.mac = (cols.size() > 2) ? cols[2] : "";
        const std::string vendor = (cols.size() > 3) ? cols[3] : "";
        e.name = !hostname.empty() ? hostname : e.host;
        e.group = "LAN Scan";
        e.kind = "Host";
        if (!vendor.empty()) e.notes = "Vendor: " + vendor;
        out.push_back(std::move(e));
    }
    return out;
}

HealthResult check_entry_health(const DeckEntry& entry, int timeout_ms) {
    HealthResult res;
    if (entry.check_port > 0 && !entry.host.empty()) {
        std::atomic<int> done{0};
        std::atomic<bool> cancel{false};
        const auto probed = hb::net::probe_ports(
            entry.host, {static_cast<std::uint16_t>(std::clamp(entry.check_port, 1, 65535))},
            timeout_ms, done, cancel);
        if (!probed.empty() && probed[0].open) {
            res.state = HealthState::Up;
            res.rtt_ms = probed[0].rtt_ms;
            res.detail = "TCP " + std::to_string(entry.check_port) + " open";
        } else {
            res.state = HealthState::Down;
            res.detail = "TCP " + std::to_string(entry.check_port) + " closed";
        }
        return res;
    }

    if (!entry.host.empty()) {
        const auto p = hb::net::ping_once(entry.host, 1, timeout_ms);
        if (p.ok) {
            res.state = HealthState::Up;
            res.rtt_ms = p.rtt_ms;
            res.detail = "ICMP TTL " + std::to_string(p.ttl);
        } else {
            res.state = HealthState::Down;
            res.detail = p.error;
        }
        return res;
    }

    if (!entry.folder_path.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(entry.folder_path, ec) && !ec) {
            res.state = HealthState::Local;
            res.detail = "Folder ready";
        } else {
            res.state = HealthState::Down;
            res.detail = "Folder missing";
        }
        return res;
    }

    res.state = HealthState::Unknown;
    res.detail = "No check target";
    return res;
}

std::string build_ssh_command_args(const DeckEntry& e) {
    std::string cmd = "ssh";
    if (e.ssh_port > 0 && e.ssh_port != 22) {
        cmd += " -p " + std::to_string(e.ssh_port);
    }
    if (!e.ssh_key.empty()) {
        cmd += " -i \"" + e.ssh_key + "\"";
    }
    cmd += " ";
    if (!e.ssh_user.empty()) {
        cmd += e.ssh_user + "@";
    }
    cmd += e.host;
    return cmd;
}

bool launch_ssh(const DeckEntry& e, std::string* err) {
    if (e.host.empty()) {
        if (err) *err = "No host configured.";
        return false;
    }
#ifdef _WIN32
    const std::string ssh_args = build_ssh_command_args(e);
    if (has_wt_exe()) {
        return spawn_cmdline("wt.exe new-tab --title \"" + e.name + "\" " + ssh_args, {}, err);
    }
    return spawn_cmdline("cmd.exe /k " + ssh_args, {}, err);
#else
    (void)err;
    return false;
#endif
}

bool launch_rdp(const DeckEntry& e, std::string* err) {
    if (e.host.empty()) {
        if (err) *err = "No host configured.";
        return false;
    }
#ifdef _WIN32
    return spawn_cmdline("mstsc.exe /v:" + e.host, {}, err);
#else
    (void)err;
    return false;
#endif
}

bool launch_url_or_path(const std::string& target, std::string* err) {
    if (target.empty()) {
        if (err) *err = "Empty target.";
        return false;
    }
#ifdef _WIN32
    const std::wstring wtarget = utf8_to_wide(target);
    const HINSTANCE hi = ShellExecuteW(nullptr, L"open", wtarget.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<std::intptr_t>(hi) <= 32) {
        if (err) *err = "ShellExecuteW failed for: " + target;
        return false;
    }
    return true;
#else
    (void)err;
    return false;
#endif
}

bool launch_terminal_in_folder(const std::filesystem::path& dir, std::string* err) {
    if (dir.empty()) {
        if (err) *err = "No folder path configured.";
        return false;
    }
#ifdef _WIN32
    if (has_wt_exe()) {
        std::string quoted = hb::path_utf8(dir);
        if (quoted.ends_with('\\')) quoted += '\\'; // in C:\" the backslash would escape the quote
        return spawn_cmdline("wt.exe -d \"" + quoted + "\"", dir, err);
    }
    return spawn_cmdline("cmd.exe", dir, err);
#else
    (void)err;
    return false;
#endif
}

bool launch_custom_command(const std::string& cmd, const std::filesystem::path& cwd, std::string* err) {
    if (cmd.empty()) {
        if (err) *err = "No command configured.";
        return false;
    }
#ifdef _WIN32
    return spawn_cmdline("cmd.exe /k " + cmd, cwd, err);
#else
    (void)cwd;
    (void)err;
    return false;
#endif
}

} // namespace hb::deck
