#include "hb/pad/pad.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace hb::pad {
namespace {

std::string to_lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

} // namespace

void ensure_default_snippets(const std::filesystem::path& data_dir) {
    std::error_code ec;
    const auto notes_dir = data_dir / "notes";
    const auto snips_dir = data_dir / "snippets";
    std::filesystem::create_directories(notes_dir, ec);
    std::filesystem::create_directories(snips_dir, ec);

    auto seed = [&](const std::filesystem::path& p, const char* body) {
        if (!std::filesystem::exists(p, ec)) save_text_file(p, body);
    };

    seed(snips_dir / "RFI Request Template.txt",
         "RFI #: \nProject: \nDrawing / Sheet Ref: \nDate: \n\nQuestion:\n- \n\nProposed Resolution:\n- \n\nImpact (Schedule / Cost):\n- TBD\n");
    seed(snips_dir / "Punch List Item.txt",
         "- [ ] Location: \n  Trade: \n  Issue: \n  Required Action: \n  Photo Ref: \n");
    seed(snips_dir / "Field Verification Note.txt",
         "FIELD VERIFIED\nDate: \nInspector: \nMeasured Dimension: \nCondition: Conforms / Deviation Noted\nNotes: \n");
    seed(notes_dir / "Welcome.md",
         "# HazardBytes Pad\n\nFast, offline plain-text/Markdown scratchpad and snippet library.\n\n- Notes live as normal `.md` files you own.\n- Click any snippet on the left to copy or insert it.\n");
}

std::vector<NoteMeta> list_files(const std::filesystem::path& dir, std::string_view ext_filter) {
    std::vector<NoteMeta> out;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec) return out;
    const std::string ext_low = to_lower(ext_filter);
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec) || ec) continue;
        if (!ext_low.empty() && to_lower(entry.path().extension().string()) != ext_low) continue;
        out.push_back(NoteMeta{entry.path().stem().string(), entry.path()});
    }
    std::sort(out.begin(), out.end(), [](const NoteMeta& a, const NoteMeta& b) {
        return to_lower(a.name) < to_lower(b.name);
    });
    return out;
}

std::string load_text_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::ostringstream oss;
    oss << in.rdbuf();
    return oss.str();
}

bool save_text_file(const std::filesystem::path& path, std::string_view content) {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);

    // Atomic write to temp sibling then replace so crashes never truncate notes.
    std::filesystem::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out) {
            out.close();
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }

#ifdef _WIN32
    if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    std::filesystem::remove(tmp, ec);
    return false;
#else
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
#endif
}

bool delete_text_file(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::remove(path, ec) && !ec;
}

std::vector<NoteMeta> filter_notes(const std::vector<NoteMeta>& notes, std::string_view query) {
    if (query.empty()) return notes;
    const std::string q = to_lower(query);
    std::vector<NoteMeta> out;
    for (const auto& n : notes) {
        if (to_lower(n.name).find(q) != std::string::npos) out.push_back(n);
    }
    return out;
}

std::vector<SearchHit> search_all_notes(const std::vector<NoteMeta>& notes,
                                        std::string_view query,
                                        std::size_t max_hits) {
    std::vector<SearchHit> out;
    if (query.empty() || max_hits == 0) return out;
    const std::string q = to_lower(query);
    for (const auto& n : notes) {
        const std::string body = load_text_file(n.path);
        std::size_t pos = 0;
        int line_no = 1;
        while (pos < body.size() && out.size() < max_hits) {
            const std::size_t nl = body.find('\n', pos);
            std::string_view line = (nl == std::string::npos)
                                        ? std::string_view(body).substr(pos)
                                        : std::string_view(body).substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (to_lower(line).find(q) != std::string::npos) {
                std::string prev(line.substr(0, 72));
                out.push_back(SearchHit{n.path, n.name, line_no, std::move(prev)});
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
            ++line_no;
        }
        if (out.size() >= max_hits) break;
    }
    return out;
}

std::string toggle_checklist_line(std::string_view content, std::size_t line_index) {
    std::string out;
    out.reserve(content.size());
    std::size_t pos = 0;
    std::size_t cur_line = 0;
    while (pos <= content.size()) {
        const std::size_t nl = content.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
                                    ? content.substr(pos)
                                    : content.substr(pos, nl - pos);
        if (cur_line == line_index) {
            std::string mod(line);
            const std::size_t open_box = mod.find("[ ]");
            const std::size_t done_box_l = mod.find("[x]");
            const std::size_t done_box_u = mod.find("[X]");
            if (open_box != std::string::npos) mod[open_box + 1] = 'x';
            else if (done_box_l != std::string::npos) mod[done_box_l + 1] = ' ';
            else if (done_box_u != std::string::npos) mod[done_box_u + 1] = ' ';
            out += mod;
        } else {
            out += line;
        }
        if (nl == std::string_view::npos) break;
        out.push_back('\n');
        pos = nl + 1;
        ++cur_line;
    }
    return out;
}

} // namespace hb::pad
