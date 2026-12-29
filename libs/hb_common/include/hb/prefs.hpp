#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

namespace hb {

// Simple key=value INI preferences persisted under config/prefs.ini (portable-safe, zero Registry).
class Prefs {
public:
    bool load(const std::filesystem::path& path);
    bool save(const std::filesystem::path& path) const;

    bool get_bool(const std::string& key, bool fallback) const;
    void set_bool(const std::string& key, bool value);

    int get_int(const std::string& key, int fallback) const;
    void set_int(const std::string& key, int value);

    std::string get_string(const std::string& key, std::string_view fallback = {}) const;
    void set_string(const std::string& key, std::string value);

private:
    std::unordered_map<std::string, std::string> values_;
};

} // namespace hb
