#include "hb/disk/startup.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <unordered_map>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace hb::disk {

const char* startup_source_name(StartupSource s) {
    switch (s) {
        case StartupSource::HkcuRun: return "HKCU Run";
        case StartupSource::HkcuRunOnce: return "HKCU RunOnce";
        case StartupSource::HklmRun: return "HKLM Run";
        case StartupSource::HklmRunOnce: return "HKLM RunOnce";
        case StartupSource::HklmRun32: return "HKLM Run (32-bit)";
        case StartupSource::UserStartupFolder: return "User Startup";
        case StartupSource::CommonStartupFolder: return "All Users Startup";
        case StartupSource::ScheduledTask: return "Scheduled Task";
    }
    return "Unknown";
}

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string_view trim_ws(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

bool ends_with_icase(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) {
        return false;
    }
    const std::size_t off = s.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

std::filesystem::path fs_path_from_utf8(std::string_view s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

#ifdef _WIN32

std::string wide_to_utf8(const wchar_t* wstr, int len = -1) {
    if (wstr == nullptr || len == 0) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, len, out.data(), needed, nullptr, nullptr);
    if (len < 0 && !out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

std::wstring utf8_to_wide(std::string_view str) {
    if (str.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), out.data(), needed);
    return out;
}

std::string expand_env_utf8(std::string_view s) {
    if (s.find('%') == std::string_view::npos) {
        return std::string(s);
    }
    const std::wstring in_w = utf8_to_wide(s);
    if (in_w.empty()) {
        return std::string(s);
    }
    const DWORD needed = ExpandEnvironmentStringsW(in_w.c_str(), nullptr, 0);
    if (needed == 0 || needed > 32768) {
        return std::string(s);
    }
    std::wstring out_w(needed, L'\0');
    const DWORD written = ExpandEnvironmentStringsW(in_w.c_str(), out_w.data(), needed);
    if (written == 0) {
        return std::string(s);
    }
    return wide_to_utf8(out_w.c_str());
}

std::string decode_xml_entities(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            if (s.substr(i, 5) == "&amp;") { out.push_back('&'); i += 4; continue; }
            if (s.substr(i, 4) == "&lt;") { out.push_back('<'); i += 3; continue; }
            if (s.substr(i, 4) == "&gt;") { out.push_back('>'); i += 3; continue; }
            if (s.substr(i, 6) == "&quot;") { out.push_back('"'); i += 5; continue; }
            if (s.substr(i, 6) == "&apos;") { out.push_back('\''); i += 5; continue; }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string extract_xml_tag(std::string_view xml, std::string_view tag) {
    const std::string open = "<" + std::string(tag) + ">";
    const std::string close = "</" + std::string(tag) + ">";
    const std::size_t start = xml.find(open);
    if (start == std::string_view::npos) {
        return {};
    }
    const std::size_t val_start = start + open.size();
    const std::size_t end = xml.find(close, val_start);
    if (end == std::string_view::npos) {
        return {};
    }
    return decode_xml_entities(trim_ws(xml.substr(val_start, end - val_start)));
}

std::string read_task_xml_utf8(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        return {};
    }
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (raw.size() >= 2 &&
        static_cast<unsigned char>(raw[0]) == 0xFF &&
        static_cast<unsigned char>(raw[1]) == 0xFE) {
        // UTF-16LE with BOM (standard Windows Task Scheduler format)
        const std::size_t wlen = (raw.size() - 2) / 2;
        if (wlen == 0) {
            return {};
        }
        std::wstring ws(wlen, L'\0');
        std::memcpy(ws.data(), raw.data() + 2, wlen * 2);
        return wide_to_utf8(ws.data(), static_cast<int>(ws.size()));
    }
    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        return raw.substr(3);
    }
    return raw;
}

std::unordered_map<std::string, bool> read_startup_approved_map(HKEY root, const wchar_t* subkey) {
    std::unordered_map<std::string, bool> map;
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return map;
    }

    DWORD index = 0;
    wchar_t name_buf[16384];
    std::uint8_t data_buf[64];
    while (true) {
        DWORD name_len = static_cast<DWORD>(std::size(name_buf));
        DWORD type = 0;
        DWORD data_len = sizeof(data_buf);
        const LONG rc = RegEnumValueW(hKey, index++, name_buf, &name_len, nullptr, &type, data_buf, &data_len);
        if (rc == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (rc == ERROR_SUCCESS && type == REG_BINARY && data_len >= 1) {
            const bool is_enabled = (data_buf[0] & 0x01u) == 0;
            map[to_lower_ascii(wide_to_utf8(name_buf, static_cast<int>(name_len)))] = is_enabled;
        }
    }

    RegCloseKey(hKey);
    return map;
}

void enumerate_registry_run(HKEY root,
                            const wchar_t* run_subkey,
                            const wchar_t* approved_subkey,
                            StartupSource source,
                            bool requires_admin,
                            bool can_toggle,
                            std::vector<StartupEntry>& out) {
    std::unordered_map<std::string, bool> approved;
    if (approved_subkey != nullptr) {
        approved = read_startup_approved_map(root, approved_subkey);
    }

    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, run_subkey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return;
    }

    DWORD index = 0;
    wchar_t name_buf[16384];
    std::vector<wchar_t> val_buf(4096);
    while (true) {
        DWORD name_len = static_cast<DWORD>(std::size(name_buf));
        DWORD type = 0;
        DWORD data_bytes = static_cast<DWORD>(val_buf.size() * sizeof(wchar_t));
        const LONG rc = RegEnumValueW(
            hKey, index++, name_buf, &name_len, nullptr, &type,
            reinterpret_cast<LPBYTE>(val_buf.data()), &data_bytes);
        if (rc == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
            continue;
        }

        StartupEntry e{};
        e.name = wide_to_utf8(name_buf, static_cast<int>(name_len));
        e.command = wide_to_utf8(val_buf.data());
        e.executable_path = extract_executable_path(e.command);
        e.location_detail = wide_to_utf8(run_subkey);
        e.source = source;
        e.requires_admin = requires_admin;
        e.can_toggle = can_toggle;

        const auto it = approved.find(to_lower_ascii(e.name));
        e.enabled = (it != approved.end()) ? it->second : true;

        std::error_code ec;
        e.target_exists = !e.executable_path.empty() &&
                          std::filesystem::exists(fs_path_from_utf8(e.executable_path), ec) && !ec;
        e.suspicious_location = is_suspicious_startup_path(e.executable_path);
        out.push_back(std::move(e));
    }

    RegCloseKey(hKey);
}

void enumerate_startup_folder(const std::filesystem::path& folder,
                              HKEY approved_root,
                              StartupSource source,
                              bool requires_admin,
                              std::vector<StartupEntry>& out) {
    std::error_code ec;
    if (folder.empty() || !std::filesystem::is_directory(folder, ec) || ec) {
        return;
    }
    const auto approved = read_startup_approved_map(
        approved_root,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder");

    for (const auto& entry : std::filesystem::directory_iterator(folder, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (!entry.is_regular_file(ec) || ec) {
            ec.clear();
            continue;
        }
        const std::string fname = entry.path().filename().string();
        if (to_lower_ascii(fname) == "desktop.ini") {
            continue;
        }
        StartupEntry e{};
        e.name = fname;
        e.command = entry.path().string();
        e.executable_path = e.command;
        e.location_detail = folder.string();
        e.source = source;
        e.requires_admin = requires_admin;
        e.can_toggle = true;
        e.target_exists = true;
        e.suspicious_location = is_suspicious_startup_path(e.executable_path);

        const auto it = approved.find(to_lower_ascii(fname));
        e.enabled = (it != approved.end()) ? it->second : true;
        out.push_back(std::move(e));
    }
}

void enumerate_scheduled_tasks(bool include_microsoft, std::vector<StartupEntry>& out) {
    const std::string windir = expand_env_utf8("%SystemRoot%");
    const std::filesystem::path tasks_root = fs_path_from_utf8(windir) / "System32" / "Tasks";
    std::error_code ec;
    if (!std::filesystem::is_directory(tasks_root, ec) || ec) {
        return;
    }

    std::filesystem::recursive_directory_iterator it(
        tasks_root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        const auto rel = std::filesystem::relative(it->path(), tasks_root, entry_ec);
        if (entry_ec) {
            continue;
        }
        const std::string rel_str = rel.string();
        if (!include_microsoft) {
            const std::string rel_low = to_lower_ascii(rel_str);
            if (rel_low == "microsoft" || rel_low.rfind("microsoft\\", 0) == 0) {
                if (it->is_directory(entry_ec)) {
                    it.disable_recursion_pending();
                }
                continue;
            }
        }
        if (!it->is_regular_file(entry_ec) || entry_ec) {
            continue;
        }

        const std::string xml = read_task_xml_utf8(it->path());
        if (xml.empty()) {
            continue;
        }
        const std::string cmd = extract_xml_tag(xml, "Command");
        if (cmd.empty()) {
            continue;
        }
        const std::string args = extract_xml_tag(xml, "Arguments");
        const std::string enabled_str = to_lower_ascii(extract_xml_tag(xml, "Enabled"));

        StartupEntry e{};
        e.name = it->path().filename().string();
        e.command = args.empty() ? cmd : (cmd + " " + args);
        e.executable_path = extract_executable_path(cmd);
        e.location_detail = "\\" + rel_str;
        e.source = StartupSource::ScheduledTask;
        e.enabled = (enabled_str != "false");
        e.can_toggle = false; // XML task toggling left read-only in v0.4 for safety.
        e.requires_admin = true;

        std::error_code ex_ec;
        e.target_exists = !e.executable_path.empty() &&
                          std::filesystem::exists(fs_path_from_utf8(e.executable_path), ex_ec) && !ex_ec;
        e.suspicious_location = is_suspicious_startup_path(e.executable_path);
        out.push_back(std::move(e));
    }
}

#endif // _WIN32

} // namespace

std::string extract_executable_path(std::string_view command_line) {
    command_line = trim_ws(command_line);
    if (command_line.empty()) {
        return {};
    }

    std::string raw;
    if (command_line.front() == '"') {
        const std::size_t close = command_line.find('"', 1);
        if (close != std::string_view::npos) {
            raw = std::string(command_line.substr(1, close - 1));
        } else {
            raw = std::string(command_line.substr(1));
        }
    } else {
        // Look for common unquoted executable extensions before a space.
        static constexpr const char* kExts[] = {".exe", ".bat", ".cmd", ".vbs", ".ps1", ".msc", ".com"};
        std::size_t best_end = std::string_view::npos;
        const std::string low = to_lower_ascii(command_line);
        for (const char* ext : kExts) {
            const std::size_t ext_len = std::strlen(ext);
            std::size_t pos = 0;
            while ((pos = low.find(ext, pos)) != std::string::npos) {
                const std::size_t end_pos = pos + ext_len;
                if (end_pos == command_line.size() ||
                    std::isspace(static_cast<unsigned char>(command_line[end_pos]))) {
                    if (best_end == std::string_view::npos || end_pos < best_end) {
                        best_end = end_pos;
                    }
                    break;
                }
                pos = end_pos;
            }
        }
        if (best_end != std::string_view::npos) {
            raw = std::string(command_line.substr(0, best_end));
        } else {
            const std::size_t sp = command_line.find_first_of(" \t");
            raw = std::string(sp == std::string_view::npos ? command_line : command_line.substr(0, sp));
        }
    }

#ifdef _WIN32
    raw = expand_env_utf8(raw);
#endif
    return std::string(trim_ws(raw));
}

bool is_suspicious_startup_path(std::string_view exe_path) {
    if (exe_path.empty()) {
        return false;
    }
    std::string p = to_lower_ascii(exe_path);
    std::replace(p.begin(), p.end(), '/', '\\');
    static constexpr const char* kMarkers[] = {
        "\\temp\\",
        "\\tmp\\",
        "\\downloads\\",
        "\\users\\public\\",
        "\\$recycle.bin\\",
    };
    for (const char* m : kMarkers) {
        if (p.find(m) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::vector<StartupEntry> enumerate_startup_entries(bool include_microsoft_tasks) {
    std::vector<StartupEntry> entries;
#ifdef _WIN32
    enumerate_registry_run(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run",
        StartupSource::HkcuRun, false, true, entries);
    enumerate_registry_run(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce",
        nullptr,
        StartupSource::HkcuRunOnce, false, false, entries);
    enumerate_registry_run(
        HKEY_LOCAL_MACHINE,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run",
        StartupSource::HklmRun, true, true, entries);
    enumerate_registry_run(
        HKEY_LOCAL_MACHINE,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce",
        nullptr,
        StartupSource::HklmRunOnce, true, false, entries);
    enumerate_registry_run(
        HKEY_LOCAL_MACHINE,
        L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run",
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run32",
        StartupSource::HklmRun32, true, true, entries);

    if (const char* appdata = std::getenv("APPDATA"); appdata != nullptr && *appdata != '\0') {
        enumerate_startup_folder(
            std::filesystem::path(appdata) / "Microsoft" / "Windows" / "Start Menu" / "Programs" / "Startup",
            HKEY_CURRENT_USER, StartupSource::UserStartupFolder, false, entries);
    }
    if (const char* progdata = std::getenv("PROGRAMDATA"); progdata != nullptr && *progdata != '\0') {
        enumerate_startup_folder(
            std::filesystem::path(progdata) / "Microsoft" / "Windows" / "Start Menu" / "Programs" / "Startup",
            HKEY_LOCAL_MACHINE, StartupSource::CommonStartupFolder, true, entries);
    }

    enumerate_scheduled_tasks(include_microsoft_tasks, entries);
#else
    (void)include_microsoft_tasks;
#endif
    return entries;
}

void verify_startup_signatures(std::vector<StartupEntry>& entries, std::atomic<bool>* cancel_flag) {
    std::unordered_map<std::string, SignatureInfo> cache;
    for (auto& e : entries) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            return;
        }
        if (!e.target_exists || e.executable_path.empty()) {
            e.signature = SignatureInfo{SignatureStatus::Unknown, {}, "Target file not found."};
            continue;
        }
        // Skip signature check for .lnk / script shortcuts that aren't PE binaries.
        if (ends_with_icase(e.executable_path, ".lnk")) {
            e.signature = SignatureInfo{SignatureStatus::Unknown, {}, "Shortcut (.lnk)"};
            continue;
        }
        const std::string key = to_lower_ascii(e.executable_path);
        const auto it = cache.find(key);
        if (it != cache.end()) {
            e.signature = it->second;
            continue;
        }
        SignatureInfo info = verify_authenticode_offline(fs_path_from_utf8(e.executable_path));
        cache[key] = info;
        e.signature = std::move(info);
    }
}

bool set_startup_entry_enabled(const StartupEntry& entry, bool enable, std::string* error_out) {
#ifdef _WIN32
    HKEY root = nullptr;
    const wchar_t* subkey = nullptr;
    switch (entry.source) {
        case StartupSource::HkcuRun:
            root = HKEY_CURRENT_USER;
            subkey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
            break;
        case StartupSource::HklmRun:
            root = HKEY_LOCAL_MACHINE;
            subkey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
            break;
        case StartupSource::HklmRun32:
            root = HKEY_LOCAL_MACHINE;
            subkey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run32";
            break;
        case StartupSource::UserStartupFolder:
            root = HKEY_CURRENT_USER;
            subkey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder";
            break;
        case StartupSource::CommonStartupFolder:
            root = HKEY_LOCAL_MACHINE;
            subkey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder";
            break;
        default:
            if (error_out != nullptr) *error_out = "This startup entry type is read-only.";
            return false;
    }

    HKEY hKey = nullptr;
    const LONG open_rc = RegCreateKeyExW(
        root, subkey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr);
    if (open_rc != ERROR_SUCCESS) {
        if (error_out != nullptr) {
            *error_out = (open_rc == ERROR_ACCESS_DENIED)
                             ? "Administrator privileges required (click Admin (MFT) to relaunch elevated)."
                             : ("Registry open failed: error " + std::to_string(open_rc));
        }
        return false;
    }

    // Standard 12-byte Windows Task Manager StartupApproved format:
    // byte 0 = 0x02 (enabled) or 0x03 (disabled), remaining bytes = timestamp (0 = unspecified).
    std::array<std::uint8_t, 12> blob{};
    blob[0] = enable ? 0x02u : 0x03u;

    const std::wstring val_name = utf8_to_wide(entry.name);
    const LONG set_rc = RegSetValueExW(
        hKey, val_name.c_str(), 0, REG_BINARY, blob.data(), static_cast<DWORD>(blob.size()));
    RegCloseKey(hKey);

    if (set_rc != ERROR_SUCCESS) {
        if (error_out != nullptr) {
            *error_out = "Registry write failed: error " + std::to_string(set_rc);
        }
        return false;
    }
    return true;
#else
    (void)entry;
    (void)enable;
    if (error_out != nullptr) *error_out = "Startup toggling is Windows-only.";
    return false;
#endif
}

static std::string startup_tsv_clean(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        if (ch == '\t' || ch == '\r' || ch == '\n') ch = ' ';
    }
    return out;
}

static std::string startup_csv_escape(std::string_view s) {
    bool q = false;
    for (char ch : s) if (ch == ',' || ch == '"' || ch == '\n' || ch == '\r') { q = true; break; }
    if (!q) return std::string(s);
    std::string out = "\"";
    for (char ch : s) {
        if (ch == '"') out.push_back('"');
        out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

bool save_startup_baseline(const std::vector<StartupEntry>& entries, const std::filesystem::path& out_path) {
    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    for (const auto& e : entries) {
        out << startup_tsv_clean(startup_source_name(e.source)) << '\t'
            << startup_tsv_clean(e.name) << '\t'
            << (e.enabled ? "1" : "0") << '\t'
            << startup_tsv_clean(e.command) << '\n';
    }
    out.flush();
    return static_cast<bool>(out);
}

std::vector<StartupDiffItem> diff_startup_baseline(const std::vector<StartupEntry>& current,
                                                   const std::filesystem::path& baseline_path) {
    std::vector<StartupDiffItem> out;
    std::ifstream in(baseline_path, std::ios::binary);
    if (!in) return out;

    struct OldRow { std::string src; std::string name; std::string en; std::string cmd; };
    std::unordered_map<std::string, OldRow> old_map;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::size_t t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        const std::size_t t2 = line.find('\t', t1 + 1);
        if (t2 == std::string::npos) continue;
        const std::size_t t3 = line.find('\t', t2 + 1);
        if (t3 == std::string::npos) continue;
        OldRow row{line.substr(0, t1), line.substr(t1 + 1, t2 - t1 - 1),
                   line.substr(t2 + 1, t3 - t2 - 1), line.substr(t3 + 1)};
        const std::string key = to_lower_ascii(row.src + "|" + row.name);
        old_map[key] = std::move(row);
    }

    std::set<std::string> seen_keys;
    for (const auto& e : current) {
        const std::string src = startup_source_name(e.source);
        const std::string key = to_lower_ascii(src + "|" + e.name);
        seen_keys.insert(key);
        const auto it = old_map.find(key);
        if (it == old_map.end()) {
            out.push_back(StartupDiffItem{"ADDED", e.name, src, e.command});
        } else {
            const std::string en = e.enabled ? "1" : "0";
            if (it->second.en != en || to_lower_ascii(it->second.cmd) != to_lower_ascii(e.command)) {
                out.push_back(StartupDiffItem{"CHANGED", e.name, src,
                                              (it->second.en != en ? (e.enabled ? "Enabled (was OFF)" : "Disabled (was ON)")
                                                                   : ("Command changed: " + e.command))});
            }
        }
    }
    for (const auto& [k, r] : old_map) {
        if (!seen_keys.count(k)) {
            out.push_back(StartupDiffItem{"REMOVED", r.name, r.src, r.cmd});
        }
    }
    return out;
}

bool export_startup_csv(const std::vector<StartupEntry>& entries, const std::filesystem::path& out_path) {
    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "Enabled,Name,Source,Signature,Signer,Command\n";
    for (const auto& e : entries) {
        out << (e.enabled ? "Yes" : "No") << ','
            << startup_csv_escape(e.name) << ','
            << startup_csv_escape(startup_source_name(e.source)) << ','
            << startup_csv_escape(signature_status_name(e.signature.status)) << ','
            << startup_csv_escape(e.signature.signer) << ','
            << startup_csv_escape(e.command) << '\n';
    }
    out.flush();
    return static_cast<bool>(out);
}

} // namespace hb::disk
