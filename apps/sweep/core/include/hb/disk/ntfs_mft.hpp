#pragma once

#include "hb/disk/scanner.hpp"
#include "hb/disk/tree.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace hb::disk {

// Decodes NTFS non-resident attribute data runs into (absolute_lcn, cluster_count) pairs.
// Sparse runs (zero-length LCN offset) are emitted with LCN = -1.
bool decode_ntfs_data_runs(const std::uint8_t* data,
                           std::size_t len,
                           std::vector<std::pair<std::int64_t, std::uint64_t>>& runs_out);

// Attempts a read-only direct NTFS Master File Table scan when root_path is an NTFS
// volume root and the process has permission (typically elevated). Returns false on
// non-elevated/non-NTFS/subdirectory paths so callers fall back cleanly.
bool try_scan_ntfs_mft(const std::string& root_path,
                       ScanTree& out_tree,
                       std::atomic<bool>* cancel_flag = nullptr,
                       ScanProgress* progress = nullptr);

} // namespace hb::disk
