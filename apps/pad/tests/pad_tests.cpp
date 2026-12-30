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

    // Renaming never replaces another note
    {
        const auto dir = tmp / "safe";
        const auto a = dir / "A.md", b = dir / "B.md";
        CHECK(hb::pad::save_text_file(a, "text of A") && hb::pad::save_text_file(b, "text of B"));
        std::filesystem::path moved;
        CHECK(!hb::pad::rename_text_file(a, "B", moved));
        CHECK(!hb::pad::rename_text_file(a, "b", moved));
        CHECK(hb::pad::load_text_file(a) == "text of A" && hb::pad::load_text_file(b) == "text of B");
        CHECK(hb::pad::rename_text_file(a, "a", moved)); // only the capitalization

        // Names cannot leave the notes folder or be invalid
        CHECK(hb::pad::note_path(dir, "../x") == dir / ".._x.md");
        CHECK(hb::pad::note_path(dir, "a:b?. ") == dir / "a_b_.md");
        CHECK(hb::pad::note_path(dir, " . ").filename() == " .md" || hb::pad::note_path(dir, " . ").filename() == "Note.md");

        // Text that may not replace the note goes next to it, every time under a new name
        const auto c1 = hb::pad::save_aside(b, "mine 1"), c2 = hb::pad::save_aside(b, "mine 2");
        CHECK(c1.filename() == "B (my changes).md" && c2.filename() == "B (my changes 2).md");
        CHECK(hb::pad::load_text_file(c1) == "mine 1" && hb::pad::load_text_file(c2) == "mine 2");
        CHECK(hb::pad::load_text_file(b) == "text of B");

        // Unreadable and non-UTF-8 files are reported instead of looking empty
        std::string text = "before", why;
        CHECK(!hb::pad::read_text_file(dir / "missing.md", text, &why) && text == "before" && !why.empty());
        CHECK(hb::pad::save_text_file(dir / "utf16.md", std::string_view("\xFF\xFEh\0i\0", 6)));
        CHECK(!hb::pad::read_text_file(dir / "utf16.md", text, &why) && text == "before");
        const std::string large(300 * 1024, 'x');
        CHECK(hb::pad::save_text_file(dir / "large.md", large));
        CHECK(hb::pad::read_text_file(dir / "large.md", text) && text == large);

        // A name that is not valid Unicode is listed, not a crash
        CHECK(hb::pad::save_text_file(dir / L"odd\xD800.md", "x"));
        CHECK(hb::pad::list_files(dir, ".md").size() == 7);
    }

    std::filesystem::remove_all(tmp, ec);
    std::cout << "All hb_pad_tests passed.\n";
    return 0;
}
