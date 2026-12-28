#include "hb/disk/ntfs_mft.hpp"

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <winioctl.h>
#endif

namespace hb::disk {

bool decode_ntfs_data_runs(const std::uint8_t* data,
                           std::size_t len,
                           std::vector<std::pair<std::int64_t, std::uint64_t>>& runs_out) {
    runs_out.clear();
    if (data == nullptr || len == 0) {
        return false;
    }

    std::size_t pos = 0;
    std::int64_t current_lcn = 0;

    while (pos < len) {
        const std::uint8_t header = data[pos++];
        if (header == 0) {
            return !runs_out.empty();
        }
        const std::size_t len_bytes = header & 0x0Fu;
        const std::size_t off_bytes = (header >> 4) & 0x0Fu;
        if (len_bytes == 0 || len_bytes > 8 || off_bytes > 8) {
            return false;
        }
        if (pos + len_bytes + off_bytes > len) {
            return false;
        }

        std::uint64_t cluster_count = 0;
        for (std::size_t i = 0; i < len_bytes; ++i) {
            cluster_count |= (static_cast<std::uint64_t>(data[pos + i]) << (i * 8));
        }
        pos += len_bytes;

        if (off_bytes == 0) {
            runs_out.emplace_back(-1, cluster_count);
        } else {
            std::int64_t delta = 0;
            for (std::size_t i = 0; i < off_bytes; ++i) {
                delta |= (static_cast<std::int64_t>(data[pos + i]) << (i * 8));
            }
            // Sign-extend if top bit of the encoded offset is set.
            if (off_bytes < 8 && (data[pos + off_bytes - 1] & 0x80u) != 0) {
                delta |= (~0LL) << (off_bytes * 8);
            }
            pos += off_bytes;
            current_lcn += delta;
            if (current_lcn < 0) {
                return false;
            }
            runs_out.emplace_back(current_lcn, cluster_count);
        }
    }

    return !runs_out.empty();
}

#ifdef _WIN32
namespace {

std::uint16_t read_u16(const std::uint8_t* p) {
    std::uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::uint32_t read_u32(const std::uint8_t* p) {
    std::uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::uint64_t read_u64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::string wide_to_utf8(const wchar_t* wstr, int len) {
    if (wstr == nullptr || len <= 0) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, len, out.data(), needed, nullptr, nullptr);
    return out;
}

bool apply_usa_fixup(std::uint8_t* rec, std::size_t rec_size, std::uint32_t sector_size) {
    if (rec_size < 48 || sector_size < 512) {
        return false;
    }
    const std::uint16_t usa_off = read_u16(rec + 4);
    const std::uint16_t usa_cnt = read_u16(rec + 6);
    if (usa_cnt < 2) {
        return false;
    }
    const std::size_t usa_bytes = static_cast<std::size_t>(usa_cnt) * 2;
    if (usa_off + usa_bytes > rec_size) {
        return false;
    }
    const std::uint16_t usn = read_u16(rec + usa_off);
    const std::size_t num_sectors = static_cast<std::size_t>(usa_cnt - 1);
    if (num_sectors * sector_size > rec_size) {
        return false;
    }
    for (std::size_t i = 0; i < num_sectors; ++i) {
        std::uint8_t* sector_end = rec + (i + 1) * sector_size - 2;
        if (read_u16(sector_end) != usn) {
            return false;
        }
        std::memcpy(sector_end, rec + usa_off + 2 + i * 2, 2);
    }
    return true;
}

bool read_at(HANDLE h, std::uint64_t offset, void* buffer, DWORD bytes_to_read) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) {
        return false;
    }
    std::uint8_t* dst = static_cast<std::uint8_t*>(buffer);
    DWORD remaining = bytes_to_read;
    while (remaining > 0) {
        DWORD got = 0;
        if (!ReadFile(h, dst, remaining, &got, nullptr) || got == 0) {
            return false;
        }
        dst += got;
        remaining -= got;
    }
    return true;
}

struct MftEntry {
    std::uint64_t parent_frn = 0;
    std::uint64_t size = 0;
    std::uint32_t name_offset = 0;
    std::uint32_t mtime_unix = 0;
    std::uint16_t name_len = 0;
    std::uint8_t flags = 0; // bit 0: dir, bit 1: reparse, bit 2: valid
    std::uint8_t name_ns = 255;
};

std::uint32_t raw_filetime_to_unix_sec(std::uint64_t ticks) {
    constexpr std::uint64_t kEpochDiff = 116444736000000000ULL;
    if (ticks <= kEpochDiff) {
        return 0;
    }
    const std::uint64_t sec = (ticks - kEpochDiff) / 10000000ULL;
    return sec > 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<std::uint32_t>(sec);
}

constexpr std::uint8_t kEntryDir = 1u << 0;
constexpr std::uint8_t kEntryReparse = 1u << 1;
constexpr std::uint8_t kEntryValid = 1u << 2;

} // namespace

bool try_scan_ntfs_mft(const std::string& root_path,
                       ScanTree& out_tree,
                       std::atomic<bool>* cancel_flag,
                       ScanProgress* progress) {
    // Only valid for a local drive root like "C:\" or "D:/" or "C:".
    if (root_path.size() < 2 || root_path[1] != ':') {
        return false;
    }
    if (root_path.size() > 3) {
        return false;
    }
    if (root_path.size() == 3 && root_path[2] != '\\' && root_path[2] != '/') {
        return false;
    }
    const char drive_letter = root_path[0];
    if (!((drive_letter >= 'A' && drive_letter <= 'Z') || (drive_letter >= 'a' && drive_letter <= 'z'))) {
        return false;
    }

    const char upper_drive = (drive_letter >= 'a' && drive_letter <= 'z')
                                 ? static_cast<char>(drive_letter - 'a' + 'A')
                                 : drive_letter;

    wchar_t fs_root[4] = {static_cast<wchar_t>(upper_drive), L':', L'\\', L'\0'};
    wchar_t fs_name[32]{};
    if (!GetVolumeInformationW(fs_root, nullptr, 0, nullptr, nullptr, nullptr, fs_name, 32)) {
        return false;
    }
    if (_wcsicmp(fs_name, L"NTFS") != 0) {
        return false;
    }

    wchar_t vol_path[8] = {L'\\', L'\\', L'.', L'\\', static_cast<wchar_t>(upper_drive), L':', L'\0'};
    HANDLE hVol = CreateFileW(
        vol_path,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (hVol == INVALID_HANDLE_VALUE) {
        return false; // Not elevated or locked down; caller falls back cleanly.
    }

    NTFS_VOLUME_DATA_BUFFER vdata{};
    DWORD bytes_returned = 0;
    if (!DeviceIoControl(hVol, FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0, &vdata, sizeof(vdata), &bytes_returned, nullptr)) {
        CloseHandle(hVol);
        return false;
    }

    const std::uint32_t sector_size = vdata.BytesPerSector;
    const std::uint32_t cluster_size = vdata.BytesPerCluster;
    const std::uint32_t rec_size = vdata.BytesPerFileRecordSegment;
    if (sector_size < 512 || cluster_size < sector_size || rec_size < 512 || rec_size > 16384) {
        CloseHandle(hVol);
        return false;
    }

    // Read MFT record 0 ($MFT) to extract the complete list of $MFT cluster runs.
    std::vector<std::uint8_t> rec0(rec_size);
    const std::uint64_t mft_byte_offset =
        static_cast<std::uint64_t>(vdata.MftStartLcn.QuadPart) * cluster_size;
    if (!read_at(hVol, mft_byte_offset, rec0.data(), rec_size) ||
        std::memcmp(rec0.data(), "FILE", 4) != 0 ||
        !apply_usa_fixup(rec0.data(), rec_size, sector_size)) {
        CloseHandle(hVol);
        return false;
    }

    std::vector<std::pair<std::int64_t, std::uint64_t>> mft_runs;
    {
        std::size_t off = read_u16(rec0.data() + 20);
        while (off + 8 <= rec_size) {
            const std::uint32_t attr_type = read_u32(rec0.data() + off);
            if (attr_type == 0xFFFFFFFFu) {
                break;
            }
            const std::uint32_t attr_len = read_u32(rec0.data() + off + 4);
            if (attr_len < 16 || off + attr_len > rec_size) {
                break;
            }
            const std::uint8_t non_res = rec0[off + 8];
            const std::uint8_t name_len = rec0[off + 9];
            if (attr_type == 0x80u && name_len == 0 && non_res != 0 && off + 34 <= rec_size) {
                const std::uint16_t run_off = read_u16(rec0.data() + off + 32);
                if (run_off < attr_len) {
                    decode_ntfs_data_runs(rec0.data() + off + run_off, attr_len - run_off, mft_runs);
                }
                break;
            }
            off += attr_len;
        }
    }

    if (mft_runs.empty()) {
        CloseHandle(hVol);
        return false;
    }

    const std::uint64_t est_records =
        static_cast<std::uint64_t>(vdata.MftValidDataLength.QuadPart) / rec_size;
    std::vector<MftEntry> entries;
    std::vector<char> name_pool;
    if (est_records > 0 && est_records < 20'000'000ULL) {
        entries.reserve(static_cast<std::size_t>(est_records));
        name_pool.reserve(static_cast<std::size_t>(est_records) * 20u);
    }

    // Read $MFT extents in ~2 MB chunks aligned to record size.
    constexpr std::size_t kTargetChunk = 2u * 1024u * 1024u;
    const std::size_t chunk_size = std::max<std::size_t>(rec_size, (kTargetChunk / rec_size) * rec_size);
    std::vector<std::uint8_t> chunk(chunk_size);
    std::uint64_t frn = 0;
    std::uint64_t files_count = 0;
    std::uint64_t dirs_count = 0;
    std::uint64_t bytes_total = 0;
    bool cancelled = false;

    const std::uint64_t valid_bytes = static_cast<std::uint64_t>(vdata.MftValidDataLength.QuadPart);
    std::uint64_t mft_pos_bytes = 0;

    for (const auto& [lcn, cluster_cnt] : mft_runs) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            cancelled = true;
            break;
        }
        const std::uint64_t run_bytes = cluster_cnt * cluster_size;
        if (lcn < 0) {
            const std::uint64_t skip_recs = run_bytes / rec_size;
            frn += skip_recs;
            mft_pos_bytes += run_bytes;
            entries.resize(entries.size() + static_cast<std::size_t>(skip_recs));
            continue;
        }

        std::uint64_t run_off = 0;
        const std::uint64_t run_disk_base = static_cast<std::uint64_t>(lcn) * cluster_size;
        while (run_off < run_bytes && mft_pos_bytes < valid_bytes) {
            if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
                cancelled = true;
                break;
            }
            const std::uint64_t rem_run = run_bytes - run_off;
            const std::uint64_t rem_valid = valid_bytes - mft_pos_bytes;
            const DWORD to_read = static_cast<DWORD>(
                std::min<std::uint64_t>(chunk_size, std::min(rem_run, rem_valid)));
            const DWORD aligned_read = (to_read / rec_size) * rec_size;
            if (aligned_read == 0) {
                break;
            }

            if (!read_at(hVol, run_disk_base + run_off, chunk.data(), aligned_read)) {
                CloseHandle(hVol);
                return false;
            }

            const std::size_t count = aligned_read / rec_size;
            for (std::size_t i = 0; i < count; ++i, ++frn) {
                std::uint8_t* rec = chunk.data() + i * rec_size;
                MftEntry e{};

                if (std::memcmp(rec, "FILE", 4) == 0 && apply_usa_fixup(rec, rec_size, sector_size)) {
                    const std::uint16_t rec_flags = read_u16(rec + 22);
                    const bool in_use = (rec_flags & 0x01u) != 0;
                    const bool is_dir = (rec_flags & 0x02u) != 0;

                    if (in_use) {
                        std::size_t off = read_u16(rec + 20);
                        std::uint64_t file_size = 0;
                        bool has_name = false;
                        bool is_reparse = false;
                        std::uint8_t best_ns = 255;
                        std::uint64_t best_parent = 0;
                        std::uint32_t best_mtime = 0;
                        std::string best_name;

                        while (off + 8 <= rec_size) {
                            const std::uint32_t attr_type = read_u32(rec + off);
                            if (attr_type == 0xFFFFFFFFu) {
                                break;
                            }
                            const std::uint32_t attr_len = read_u32(rec + off + 4);
                            if (attr_len < 16 || off + attr_len > rec_size) {
                                break;
                            }
                            const std::uint8_t non_res = rec[off + 8];
                            const std::uint8_t attr_name_len = rec[off + 9];

                            if (attr_type == 0x30u && non_res == 0 && off + 24 <= rec_size) {
                                // $FILE_NAME attribute
                                const std::uint32_t val_len = read_u32(rec + off + 16);
                                const std::uint16_t val_off = read_u16(rec + off + 20);
                                if (val_off + val_len <= attr_len && val_len >= 66) {
                                    const std::uint8_t* fn = rec + off + val_off;
                                    const std::uint64_t parent_ref = read_u64(fn) & 0x0000FFFFFFFFFFFFULL;
                                    const std::uint8_t fn_len = fn[64];
                                    const std::uint8_t fn_ns = fn[65];
                                    if (66u + static_cast<std::size_t>(fn_len) * 2u <= val_len) {
                                        // Prefer Win32 (1), POSIX (0), Win32&DOS (3) over DOS-only (2).
                                        const bool better =
                                            !has_name ||
                                            (best_ns == 2 && fn_ns != 2);
                                        if (better) {
                                            has_name = true;
                                            best_ns = fn_ns;
                                            best_parent = parent_ref;
                                            best_mtime = raw_filetime_to_unix_sec(read_u64(fn + 16));
                                            best_name = wide_to_utf8(
                                                reinterpret_cast<const wchar_t*>(fn + 66), fn_len);
                                        }
                                    }
                                }
                            } else if (attr_type == 0x80u && attr_name_len == 0) {
                                // Unnamed $DATA attribute (only primary stream).
                                if (non_res == 0) {
                                    if (off + 20 <= rec_size) {
                                        file_size = read_u32(rec + off + 16);
                                    }
                                } else {
                                    if (off + 56 <= rec_size) {
                                        const std::uint64_t start_vcn = read_u64(rec + off + 16);
                                        if (start_vcn == 0) {
                                            file_size = read_u64(rec + off + 48); // real/logical size
                                        }
                                    }
                                }
                            } else if (attr_type == 0xC0u) {
                                is_reparse = true;
                            }

                            off += attr_len;
                        }

                        if (has_name && (frn >= 16 || frn == 5)) {
                            e.parent_frn = best_parent;
                            e.size = is_dir ? 0 : file_size;
                            e.mtime_unix = best_mtime;
                            e.name_offset = static_cast<std::uint32_t>(name_pool.size());
                            const std::size_t clamped_len = std::min<std::size_t>(best_name.size(), 65535);
                            e.name_len = static_cast<std::uint16_t>(clamped_len);
                            name_pool.insert(name_pool.end(), best_name.data(), best_name.data() + clamped_len);
                            e.flags = static_cast<std::uint8_t>(
                                kEntryValid | (is_dir ? kEntryDir : 0) | (is_reparse ? kEntryReparse : 0));
                            e.name_ns = best_ns;

                            if (is_dir) {
                                ++dirs_count;
                            } else {
                                ++files_count;
                                bytes_total += file_size;
                            }
                        }
                    }
                }

                entries.push_back(e);
            }

            run_off += aligned_read;
            mft_pos_bytes += aligned_read;

            if (progress != nullptr) {
                progress->files_scanned.store(files_count, std::memory_order_relaxed);
                progress->dirs_scanned.store(dirs_count, std::memory_order_relaxed);
                progress->bytes_scanned.store(bytes_total, std::memory_order_relaxed);
            }
        }
        if (cancelled) {
            break;
        }
    }

    CloseHandle(hVol);

    if (entries.size() <= 5 || (entries[5].flags & kEntryValid) == 0) {
        return false;
    }

    // Build ScanTree from entries reachable from NTFS root directory (FRN 5).
    out_tree.clear();
    out_tree.method = ScanMethod::NtfsMft;
    out_tree.root_path = std::string(1, upper_drive) + ":\\";
    out_tree.nodes.reserve(files_count + dirs_count + 1);
    out_tree.name_pool.reserve(name_pool.size());

    std::vector<std::uint32_t> frn_to_node(entries.size(), kInvalidNode);
    frn_to_node[5] = out_tree.add_node(kInvalidNode, out_tree.root_path, true, 0);

    // Group valid child FRNs by parent FRN using a flat CSR-style pass or vector of vectors.
    // To stay memory-compact, map only directory FRNs to their child list lazily via sorting indices.
    struct Edge {
        std::uint32_t parent;
        std::uint32_t child;
    };
    std::vector<Edge> edges;
    edges.reserve(files_count + dirs_count);
    for (std::size_t i = 16; i < entries.size(); ++i) {
        const MftEntry& e = entries[i];
        if ((e.flags & kEntryValid) == 0) {
            continue;
        }
        if (e.parent_frn < entries.size() && e.parent_frn != i) {
            edges.push_back(Edge{static_cast<std::uint32_t>(e.parent_frn), static_cast<std::uint32_t>(i)});
        }
    }
    std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) {
        return a.parent < b.parent;
    });

    // BFS from FRN 5 so only reachable files/folders are attached (ignores orphaned deleted refs).
    std::vector<std::uint32_t> queue;
    queue.reserve(dirs_count + 16);
    queue.push_back(5);
    std::size_t q_head = 0;

    while (q_head < queue.size()) {
        const std::uint32_t parent_frn = queue[q_head++];
        const std::uint32_t parent_node = frn_to_node[parent_frn];
        if (parent_node == kInvalidNode) {
            continue;
        }

        auto it = std::lower_bound(edges.begin(), edges.end(), parent_frn,
                                   [](const Edge& e, std::uint32_t val) { return e.parent < val; });
        while (it != edges.end() && it->parent == parent_frn) {
            const std::uint32_t child_frn = it->child;
            ++it;
            if (frn_to_node[child_frn] != kInvalidNode) {
                continue;
            }
            const MftEntry& ce = entries[child_frn];
            const std::string_view cname(name_pool.data() + ce.name_offset, ce.name_len);
            const bool is_dir = (ce.flags & kEntryDir) != 0;
            const std::uint16_t extra = (ce.flags & kEntryReparse) != 0 ? kFlagReparse : 0;
            const std::uint32_t cid = out_tree.add_node(parent_node, cname, is_dir, ce.size, extra, ce.mtime_unix);
            frn_to_node[child_frn] = cid;
            if (is_dir && (ce.flags & kEntryReparse) == 0) {
                queue.push_back(child_frn);
            }
        }
    }

    if (progress != nullptr) {
        progress->set_current_path(out_tree.root_path + " (NTFS MFT)");
    }

    out_tree.finalize_totals_and_sort();
    return true;
}

#else

bool try_scan_ntfs_mft(const std::string& /*root_path*/,
                       ScanTree& /*out_tree*/,
                       std::atomic<bool>* /*cancel_flag*/,
                       ScanProgress* /*progress*/) {
    return false;
}

#endif

} // namespace hb::disk
