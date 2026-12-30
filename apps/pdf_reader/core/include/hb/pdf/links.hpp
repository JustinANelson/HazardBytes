#pragma once

#include "hb/pdf/document.hpp"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// Finds references such as "3/M5.01" in the text of a drawing and works out where they lead.
namespace hb::pdf {

// The first sheet number in a sheet name: "M3.02" in "M3.02 - HVAC PIPING PLAN". Empty if there is none.
std::string sheet_number_in(std::string_view name);

// The sheet number printed in the title block: the largest one near the bottom right corner.
// Empty if there is none, or no clear winner.
std::string title_block_number(const PageText& page, float page_width, float page_height);

// Sheet numbers and their pages. Look-ups ignore case and dashes, so "M-301" and "m301" are the same.
class SheetIndex {
public:
    void clear() { pages_.clear(); }
    void add(std::string_view number, int page_index); // the first sheet with a number keeps it
    int find(std::string_view number) const;           // -1 if unknown

private:
    std::unordered_map<std::string, int> pages_;
};

std::vector<SheetLink> find_sheet_links(const PageText& page, int page_index, const SheetIndex& sheets);

// The title of a detail on its sheet: its number or letter with a scale note beside it. False unless
// exactly one place fits, because a wrong spot is worse than none.
bool find_detail_title(const PageText& page, std::string_view detail, PdfRect& where);

} // namespace hb::pdf
