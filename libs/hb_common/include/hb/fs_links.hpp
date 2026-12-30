#pragma once

#include <filesystem>

namespace hb {

// True if `p` itself is a symlink, NTFS junction or other link to a different location.
// std::filesystem::is_symlink() does not detect junctions under MinGW, so recursive walkers
// (especially ones that delete) must use this instead. OneDrive placeholders are not links.
// Unreadable paths also return true so callers skip them rather than follow them.
bool is_link(const std::filesystem::path& p);

} // namespace hb
