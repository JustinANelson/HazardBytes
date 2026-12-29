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
std::vector<std::string> extract_tags(std::string_view content);
std::vector<std::string> extract_wiki_links(std::string_view content);
bool export_markdown_html(std::string_view title,
                          std::string_view markdown,
                          const std::filesystem::path& out_path);
bool rename_text_file(const std::filesystem::path& old_path,
                      const std::string& new_stem,
                      std::filesystem::path& out_new_path);

} // namespace hb::pad
