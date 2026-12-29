#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace hb::pad {

struct NoteMeta {
    std::string name;
    std::filesystem::path path;
};

struct SearchHit {
    std::filesystem::path path;
    std::string note_name;
    int line_number = 1;
    std::string line_preview;
};

void ensure_default_snippets(const std::filesystem::path& data_dir);
std::vector<NoteMeta> list_files(const std::filesystem::path& dir, std::string_view ext_filter = {});
std::string load_text_file(const std::filesystem::path& path);
bool save_text_file(const std::filesystem::path& path, std::string_view content);
bool delete_text_file(const std::filesystem::path& path);
std::vector<NoteMeta> filter_notes(const std::vector<NoteMeta>& notes, std::string_view query);
std::vector<SearchHit> search_all_notes(const std::vector<NoteMeta>& notes,
                                        std::string_view query,
                                        std::size_t max_hits = 64);
std::string toggle_checklist_line(std::string_view content, std::size_t line_index);

} // namespace hb::pad
