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

std::vector<std::string> extract_tags(std::string_view content) {
    std::vector<std::string> tags;
    std::size_t i = 0;
    while (i < content.size()) {
        if (content[i] == '#' && (i == 0 || std::isspace(static_cast<unsigned char>(content[i - 1])))) {
            std::size_t j = i + 1;
            if (j < content.size() && std::isalpha(static_cast<unsigned char>(content[j]))) {
                while (j < content.size() &&
                       (std::isalnum(static_cast<unsigned char>(content[j])) || content[j] == '_' || content[j] == '-')) {
                    ++j;
                }
                std::string t = to_lower(content.substr(i, j - i));
                if (std::find(tags.begin(), tags.end(), t) == tags.end()) tags.push_back(std::move(t));
                i = j;
                continue;
            }
        }
        ++i;
    }
    std::sort(tags.begin(), tags.end());
    return tags;
}

std::vector<std::string> extract_wiki_links(std::string_view content) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < content.size()) {
        const std::size_t s = content.find("[[", pos);
        if (s == std::string_view::npos) break;
        const std::size_t e = content.find("]]", s + 2);
        if (e == std::string_view::npos) break;
        std::string_view target = content.substr(s + 2, e - (s + 2));
        while (!target.empty() && std::isspace(static_cast<unsigned char>(target.front()))) target.remove_prefix(1);
        while (!target.empty() && std::isspace(static_cast<unsigned char>(target.back()))) target.remove_suffix(1);
        if (!target.empty()) {
            std::string ts(target);
            if (std::find(out.begin(), out.end(), ts) == out.end()) out.push_back(std::move(ts));
        }
        pos = e + 2;
    }
    return out;
}

static std::string html_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char ch : s) {
        if (ch == '&') out += "&amp;";
        else if (ch == '<') out += "&lt;";
        else if (ch == '>') out += "&gt;";
        else if (ch == '"') out += "&quot;";
        else out.push_back(ch);
    }
    return out;
}

bool export_markdown_html(std::string_view title,
                          std::string_view markdown,
                          const std::filesystem::path& out_path) {
    std::ostringstream html;
    html << "<!doctype html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">"
         << "<title>" << html_escape(title) << "</title>"
         << "<style>"
         << "body{font-family:Segoe UI,system-ui,sans-serif;max-width:860px;margin:28px auto;padding:0 18px;color:#1c1b19;background:#f7f5f0;line-height:1.5;}"
         << "h1{border-bottom:2px solid #f5a623;padding-bottom:6px;}h2{border-bottom:1px solid #d4d0c5;padding-bottom:4px;margin-top:24px;}"
         << "pre{background:#1c1b19;color:#f5d08a;padding:12px;border-radius:4px;overflow-x:auto;font-family:Consolas,monospace;}"
         << ".chk{font-family:Consolas,monospace;margin-right:6px;}blockquote{border-left:3px solid #f5a623;margin:8px 0;padding:2px 12px;color:#555;}"
         << "@media print{body{background:#fff;margin:12px;}}"
         << "</style></head><body>\n";

    bool in_code = false;
    bool in_list = false;
    auto close_list = [&]() { if (in_list) { html << "</ul>\n"; in_list = false; } };
    std::size_t pos = 0;
    while (pos <= markdown.size()) {
        const std::size_t nl = markdown.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos) ? markdown.substr(pos) : markdown.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

        if (line.rfind("```", 0) == 0) {
            close_list();
            if (!in_code) { html << "<pre><code>"; in_code = true; }
            else { html << "</code></pre>\n"; in_code = false; }
        } else if (in_code) {
            html << html_escape(line) << "\n";
        } else if (line.empty()) {
            close_list();
        } else if (line.rfind("### ", 0) == 0) {
            close_list();
            html << "<h3>" << html_escape(line.substr(4)) << "</h3>\n";
        } else if (line.rfind("## ", 0) == 0) {
            close_list();
            html << "<h2>" << html_escape(line.substr(3)) << "</h2>\n";
        } else if (line.rfind("# ", 0) == 0) {
            close_list();
            html << "<h1>" << html_escape(line.substr(2)) << "</h1>\n";
        } else if (line.rfind("- [x] ", 0) == 0 || line.rfind("- [X] ", 0) == 0 ||
                   line.rfind("* [x] ", 0) == 0 || line.rfind("* [X] ", 0) == 0) {
            if (!in_list) { html << "<ul>\n"; in_list = true; }
            html << "<li><span class=\"chk\">[x]</span><s>" << html_escape(line.substr(6)) << "</s></li>\n";
        } else if (line.rfind("- [ ] ", 0) == 0 || line.rfind("* [ ] ", 0) == 0) {
            if (!in_list) { html << "<ul>\n"; in_list = true; }
            html << "<li><span class=\"chk\">[ ]</span>" << html_escape(line.substr(6)) << "</li>\n";
        } else if (line.rfind("- ", 0) == 0 || line.rfind("* ", 0) == 0) {
            if (!in_list) { html << "<ul>\n"; in_list = true; }
            html << "<li>" << html_escape(line.substr(2)) << "</li>\n";
        } else if (line.rfind("> ", 0) == 0) {
            close_list();
            html << "<blockquote>" << html_escape(line.substr(2)) << "</blockquote>\n";
        } else {
            close_list();
            html << "<p>" << html_escape(line) << "</p>\n";
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    close_list();
    if (in_code) html << "</code></pre>\n";
    html << "</body></html>\n";
    return save_text_file(out_path, html.str());
}

bool rename_text_file(const std::filesystem::path& old_path,
                      const std::string& new_stem,
                      std::filesystem::path& out_new_path) {
    if (old_path.empty() || new_stem.empty()) return false;
    std::string clean = new_stem;
    for (char& ch : clean) {
        if (ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
            ch = '_';
        }
    }
    out_new_path = old_path.parent_path() / (clean + old_path.extension().string());
    std::error_code ec;
    std::filesystem::rename(old_path, out_new_path, ec);
    return !ec;
}

} // namespace hb::pad
