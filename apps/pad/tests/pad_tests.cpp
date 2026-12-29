#include "hb/pad/pad.hpp"

#include <filesystem>
#include <iostream>

#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL [" << __LINE__ << "]: " #c << '\n'; return 1; } } while (0)

int main() {
    const auto tmp = std::filesystem::temp_directory_path() / "hb_pad_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);

    hb::pad::ensure_default_snippets(tmp);
    const auto snips = hb::pad::list_files(tmp / "snippets", ".txt");
    CHECK(snips.size() >= 3);

    const auto note_path = tmp / "notes" / "FieldNote.md";
    CHECK(hb::pad::save_text_file(note_path, "# Field Note\n- [ ] Check footing.\n- [x] Took photos."));
    CHECK(hb::pad::load_text_file(note_path).find("Check footing") != std::string::npos);

    // Atomic overwrite leaves no .tmp file behind
    std::filesystem::path tmp_sibling = note_path;
    tmp_sibling += ".tmp";
    CHECK(!std::filesystem::exists(tmp_sibling, ec));

    // Global content search across notes
    const auto notes = hb::pad::list_files(tmp / "notes", ".md");
    CHECK(hb::pad::filter_notes(notes, "field").size() == 1);
    const auto hits = hb::pad::search_all_notes(notes, "footing");
    CHECK(hits.size() == 1);
    CHECK(hits[0].line_number == 2);

    // Checklist toggling
    const std::string toggled = hb::pad::toggle_checklist_line(hb::pad::load_text_file(note_path), 1);
    CHECK(toggled.find("- [x] Check footing.") != std::string::npos);
    const std::string untoggled = hb::pad::toggle_checklist_line(toggled, 2);
    CHECK(untoggled.find("- [ ] Took photos.") != std::string::npos);

    // #tag extraction & note rename
    const auto tags = hb::pad::extract_tags("# Heading\nCheck #RFI and #punch-list and #rfi.");
    CHECK(tags.size() == 2 && tags[0] == "#punch-list" && tags[1] == "#rfi");

    // [[wiki link]] extraction & clean HTML export
    const auto links = hb::pad::extract_wiki_links("See [[Sheet A1.01]] and [[RFI Log]] and [[Sheet A1.01]].");
    CHECK(links.size() == 2 && links[0] == "Sheet A1.01" && links[1] == "RFI Log");

    const auto html_out = tmp / "export.html";
    CHECK(hb::pad::export_markdown_html("Field Note", "# Title\n- [ ] Check <script>\n", html_out));
    const std::string html_body = hb::pad::load_text_file(html_out);
    CHECK(html_body.find("<!doctype html>") != std::string::npos);
    CHECK(html_body.find("&lt;script&gt;") != std::string::npos);
    CHECK(html_body.find("<script>") == std::string::npos);

    std::filesystem::path renamed;
    CHECK(hb::pad::rename_text_file(note_path, "FieldNoteRenamed", renamed));
    CHECK(std::filesystem::exists(renamed, ec));
    CHECK(hb::pad::delete_text_file(renamed));

    std::filesystem::remove_all(tmp, ec);
    std::cout << "All hb_pad_tests passed.\n";
    return 0;
}
