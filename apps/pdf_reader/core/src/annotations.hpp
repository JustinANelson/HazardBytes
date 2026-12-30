#pragma once

// Internal: maps MarkupItem to and from standard PDF annotations.

#include "hb/pdf/document.hpp"

#include "fpdf_annot.h"
#include "fpdf_edit.h"
#include "fpdfview.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace hb::pdf::detail {

// Shared helpers implemented in document.cpp.
std::string utf16_to_utf8(const unsigned short* data, std::size_t code_units);
std::vector<FPDF_WCHAR> utf8_to_utf16(std::string_view s);
void unpack_rgba(std::uint32_t rgba, unsigned int& r, unsigned int& g, unsigned int& b, unsigned int& a);
// Builds the page objects that draw a markup. `emit` takes ownership of each object.
void build_markup_objects(FPDF_DOCUMENT doc, FPDF_PAGE page, const MarkupItem& m,
                          const std::function<void(FPDF_PAGEOBJECT)>& emit);

// Adds `m` to the page as an annotation. Everything except comments starts out as a Stamp holding
// the finished appearance; upgrade_annotations() then gives each one its proper type. `index`
// must be the position of `m` in the list later passed to upgrade_annotations().
bool create_markup_annotation(FPDF_DOCUMENT doc, FPDF_PAGE page, const MarkupItem& m, std::size_t index);

// Removes the annotation at `index` and its pop-up window, if any. If the pop-up came first, `index`
// is lowered so that a loop counting down still visits every other annotation exactly once.
void remove_annotation_with_popup(FPDF_PAGE page, int& index);

// Rewrites annotations made by create_markup_annotation() as Line, Polygon, FreeText etc., which
// PDFium's API cannot create. Appends a standard incremental update to `pdf`. Returns false and
// leaves `pdf` alone if the file cannot be safely updated (e.g. it is encrypted).
bool upgrade_annotations(std::vector<std::uint8_t>& pdf, const std::vector<const MarkupItem*>& items);

// Reads an annotation written by HazardBytes, including edits made to it in other PDF editors.
// Returns false for anyone else's annotation, or one changed into something we cannot represent.
// Never modifies the document.
bool read_markup_annotation(FPDF_DOCUMENT doc, FPDF_PAGE page, FPDF_ANNOTATION annot,
                            int page_index, MarkupItem& out);

// Cheap test that avoids loading every page of files that have no HazardBytes markups.
bool may_contain_markups(const std::vector<std::uint8_t>& pdf);

bool same_markup(const MarkupItem& a, const MarkupItem& b);

} // namespace hb::pdf::detail
