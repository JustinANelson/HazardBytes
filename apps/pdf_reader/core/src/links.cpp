#include "hb/pdf/links.hpp"

#include <algorithm>
#include <cmath>

namespace hb::pdf {
namespace {

bool is_letter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool is_digit(char c) { return c >= '0' && c <= '9'; }
char upper(char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; }

std::string_view trim_marks(std::string_view s) {
    while (!s.empty() && (s.back() == '.' || s.back() == '-')) s.remove_suffix(1);
    while (!s.empty() && (s.front() == '.' || s.front() == '-')) s.remove_prefix(1);
    return s;
}

std::string key_of(std::string_view number) {
    std::string key;
    for (const char c : number) {
        if (c != '-' && c != ' ') key.push_back(upper(c));
    }
    return key;
}

// A-101, M3.02, FP1.01A, E-201.1: up to three letters, a number, and further parts.
bool is_sheet_number(std::string_view s) {
    std::size_t i = 0;
    auto run = [&](auto kind) {
        const std::size_t from = i;
        while (i < s.size() && kind(s[i])) ++i;
        return i - from;
    };
    const auto letters = run(is_letter);
    if (letters < 1 || letters > 3) return false;
    if (i < s.size() && s[i] == '-') ++i;
    const auto digits = run(is_digit);
    if (digits < 1 || digits > 4) return false;
    while (i + 1 < s.size() && (s[i] == '.' || s[i] == '-') && is_digit(s[i + 1])) {
        ++i;
        if (run(is_digit) > 3) return false;
    }
    return run(is_letter) <= 2 && i == s.size() && key_of(s).size() >= 3;
}

struct Token {
    std::string text;
    std::size_t begin = 0;
    PdfRect box;
};

PdfRect box_of(const PageText& page, std::size_t begin, std::size_t end) {
    PdfRect r{};
    bool any = false;
    for (std::size_t i = begin; i < end; ++i) {
        const auto& b = page.boxes[i];
        if (b[2] <= b[0] || b[3] <= b[1]) continue;
        const PdfRect c{b[0] * 0.25f, b[1] * 0.25f, b[2] * 0.25f, b[3] * 0.25f};
        r = any ? PdfRect{std::min(r.left, c.left), std::min(r.bottom, c.bottom),
                          std::max(r.right, c.right), std::max(r.top, c.top)}
                : c;
        any = true;
    }
    return r;
}

float letter_size(const PdfRect& r) { return std::max(0.5f, std::min(r.width(), r.height())); }

std::vector<Token> tokens_of(const PageText& page) {
    const auto part = [](char16_t c) {
        return c < 128 && (is_letter(static_cast<char>(c)) || is_digit(static_cast<char>(c)) || c == u'.' || c == u'-');
    };
    std::vector<Token> out;
    for (std::size_t i = 0; i < page.text.size();) {
        if (!part(page.text[i])) {
            ++i;
            continue;
        }
        const std::size_t from = i;
        std::string raw;
        while (i < page.text.size() && part(page.text[i])) raw.push_back(static_cast<char>(page.text[i++]));
        const auto kept = trim_marks(raw);
        if (kept.empty()) continue;
        Token t;
        t.begin = from + static_cast<std::size_t>(kept.data() - raw.data());
        t.text = std::string(kept);
        t.box = box_of(page, t.begin, t.begin + t.text.size());
        out.push_back(std::move(t));
    }
    return out;
}

// "3", "12", "A" or "B2", as found in the top half of a callout bubble.
bool is_detail_id(std::string_view s) {
    if (s.empty() || s.size() > 3) return false;
    const auto digits = std::count_if(s.begin(), s.end(), is_digit), letters = std::count_if(s.begin(), s.end(), is_letter);
    return digits + letters == static_cast<std::ptrdiff_t>(s.size()) && letters <= 1 && digits <= 2;
}

} // namespace

std::string sheet_number_in(std::string_view name) {
    int words = 0;
    for (std::size_t at = 0; at < name.size() && words < 3;) {
        const auto end = std::min(name.find_first_of(" \t:,_()[]", at), name.size());
        const auto word = trim_marks(name.substr(at, end - at));
        at = end + 1;
        if (word.empty()) continue;
        if (is_sheet_number(word)) return std::string(word);
        ++words;
    }
    return {};
}

std::string title_block_number(const PageText& page, float page_width, float page_height) {
    std::string best;
    float best_size = 0.0f, runner_up = 0.0f;
    for (const auto& t : tokens_of(page)) {
        if ((t.box.left + t.box.right) * 0.5f < page_width * 0.75f || (t.box.bottom + t.box.top) * 0.5f > page_height * 0.3f) continue;
        if (!is_sheet_number(t.text)) continue;
        const float size = letter_size(t.box);
        if (key_of(t.text) == key_of(best)) {
            best_size = std::max(best_size, size);
        } else if (size > best_size) {
            runner_up = best_size;
            best_size = size;
            best = t.text;
        } else {
            runner_up = std::max(runner_up, size);
        }
    }
    return best_size > runner_up * 1.15f ? best : std::string{};
}

void SheetIndex::add(std::string_view number, int page_index) {
    if (const auto key = key_of(number); !key.empty()) pages_.emplace(key, page_index);
}

int SheetIndex::find(std::string_view number) const {
    const auto it = pages_.find(key_of(number));
    return it == pages_.end() ? -1 : it->second;
}

std::vector<SheetLink> find_sheet_links(const PageText& page, int page_index, const SheetIndex& sheets) {
    std::vector<SheetLink> links;
    const auto tokens = tokens_of(page);

    // Returns true if `text` is a sheet of this file, even when no link is needed.
    auto add = [&](std::string_view text, std::size_t begin) {
        if (!is_sheet_number(text)) return false;
        const int target = sheets.find(text);
        if (target < 0) return false;
        if (target == page_index) return true;
        SheetLink link;
        link.target_page = target;
        link.box = box_of(page, begin, begin + text.size());
        if (link.box.width() <= 0.0f || link.box.height() <= 0.0f) return true;

        // "3/M5.01"
        if (begin >= 2 && page.text[begin - 1] == u'/') {
            std::size_t from = begin - 1;
            std::string id;
            while (from > 0 && page.text[from - 1] < 128 && (is_letter(static_cast<char>(page.text[from - 1])) ||
                                                             is_digit(static_cast<char>(page.text[from - 1])))) {
                id.insert(id.begin(), static_cast<char>(page.text[--from]));
            }
            if (is_detail_id(id)) {
                link.detail = id;
                link.box = box_of(page, from, begin + text.size());
            }
        }
        // A bubble: the detail number centred just above the sheet number.
        if (link.detail.empty() && link.box.width() > link.box.height()) {
            const float h = link.box.height(), cx = (link.box.left + link.box.right) * 0.5f;
            float nearest = h * 2.5f;
            const Token* found = nullptr;
            for (const auto& t : tokens) {
                if (t.begin == begin || !is_detail_id(t.text)) continue;
                const float gap = t.box.bottom - link.box.top;
                if (gap < -0.3f * h || gap >= nearest || t.box.height() < h * 0.6f || t.box.height() > h * 3.0f) continue;
                if (std::fabs((t.box.left + t.box.right) * 0.5f - cx) > link.box.width() * 0.3f) continue;
                nearest = gap;
                found = &t;
            }
            if (found != nullptr) {
                link.detail = found->text;
                link.box = PdfRect{std::min(link.box.left, found->box.left), link.box.bottom,
                                   std::max(link.box.right, found->box.right), std::max(link.box.top, found->box.top)};
            }
        }
        links.push_back(std::move(link));
        return true;
    };

    for (const auto& t : tokens) {
        if (add(t.text, t.begin) || t.text.find('-') == std::string::npos) continue;
        // "M5.01-M5.03" is two references.
        for (std::size_t at = 0; at < t.text.size();) {
            const auto end = std::min(t.text.find('-', at), t.text.size());
            add(std::string_view(t.text).substr(at, end - at), t.begin + at);
            at = end + 1;
        }
    }
    return links;
}

bool find_detail_title(const PageText& page, std::string_view detail, PdfRect& where) {
    const auto tokens = tokens_of(page);
    std::vector<const Token*> scales;
    for (const auto& t : tokens) {
        const auto key = key_of(t.text);
        if (key == "SCALE" || key == "NTS" || key == "N.T.S") scales.push_back(&t);
    }
    int found = 0;
    for (const auto& t : tokens) {
        if (key_of(t.text) != key_of(detail)) continue;
        const float h = t.box.height(), cy = (t.box.bottom + t.box.top) * 0.5f;
        const bool titled = std::any_of(scales.begin(), scales.end(), [&](const Token* s) {
            return s->box.height() <= h * 1.1f && s->box.left >= t.box.left - h && s->box.left - t.box.right < h * 12.0f &&
                   std::fabs((s->box.bottom + s->box.top) * 0.5f - cy) < h * 2.5f;
        });
        if (!titled) continue;
        where = t.box;
        ++found;
    }
    return found == 1;
}

} // namespace hb::pdf
