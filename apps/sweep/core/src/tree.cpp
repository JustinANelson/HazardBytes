#include "hb/disk/tree.hpp"

#include <algorithm>
#include <cstring>

namespace hb::disk {

void ScanTree::clear() {
    nodes.clear();
    name_pool.clear();
    root_path.clear();
    method = ScanMethod::Win32Fast;
    elapsed_sec = 0.0;
    error_count = 0;
}

std::uint32_t ScanTree::add_node(std::uint32_t parent,
                                 std::string_view name_utf8,
                                 bool is_dir,
                                 std::uint64_t size,
                                 std::uint16_t extra_flags,
                                 std::uint32_t mtime_unix) {
    const auto id = static_cast<std::uint32_t>(nodes.size());
    const std::size_t max_len = std::numeric_limits<std::uint16_t>::max();
    if (name_utf8.size() > max_len) {
        name_utf8 = name_utf8.substr(0, max_len);
    }

    const auto offset = static_cast<std::uint32_t>(name_pool.size());
    name_pool.insert(name_pool.end(), name_utf8.begin(), name_utf8.end());

    Node node{};
    node.parent = parent;
    node.first_child = kInvalidNode;
    node.next_sibling = kInvalidNode;
    node.name_offset = offset;
    node.name_len = static_cast<std::uint16_t>(name_utf8.size());
    node.flags = static_cast<std::uint16_t>(extra_flags | (is_dir ? kFlagDir : 0));
    node.size = is_dir ? 0 : size;
    node.file_count = is_dir ? 0 : 1;
    node.dir_count = 0;
    node.mtime_unix = mtime_unix;

    if (parent != kInvalidNode && parent < nodes.size()) {
        node.next_sibling = nodes[parent].first_child;
        nodes[parent].first_child = id;
    }

    nodes.push_back(node);
    return id;
}

std::string_view ScanTree::name_of(std::uint32_t node_id) const noexcept {
    if (!valid(node_id)) {
        return {};
    }
    const Node& n = nodes[node_id];
    if (static_cast<std::size_t>(n.name_offset) + n.name_len > name_pool.size()) {
        return {};
    }
    return std::string_view(name_pool.data() + n.name_offset, n.name_len);
}

std::string ScanTree::full_path(std::uint32_t node_id) const {
    if (!valid(node_id)) {
        return {};
    }
    if (node_id == 0) {
        return root_path;
    }

    std::vector<std::string_view> parts;
    std::uint32_t cur = node_id;
    while (cur != 0 && valid(cur)) {
        parts.push_back(name_of(cur));
        cur = nodes[cur].parent;
    }

    std::string out = root_path;
#ifdef _WIN32
    constexpr char kSep = '\\';
#else
    constexpr char kSep = '/';
#endif
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (!out.empty() && out.back() != '\\' && out.back() != '/') {
            out.push_back(kSep);
        }
        out.append(it->data(), it->size());
    }
    return out;
}

std::vector<std::uint32_t> ScanTree::children_of(std::uint32_t node_id, bool skip_deleted) const {
    std::vector<std::uint32_t> out;
    if (!valid(node_id)) {
        return out;
    }
    std::uint32_t child = nodes[node_id].first_child;
    while (child != kInvalidNode && valid(child)) {
        if (!skip_deleted || !nodes[child].is_deleted()) {
            out.push_back(child);
        }
        child = nodes[child].next_sibling;
    }
    return out;
}

void ScanTree::finalize_totals_and_sort() {
    if (nodes.empty()) {
        return;
    }

    // Iterative post-order traversal avoids stack overflow on deeply nested drives.
    std::vector<std::uint32_t> order;
    order.reserve(nodes.size());
    std::vector<std::uint32_t> stack;
    stack.push_back(0);

    while (!stack.empty()) {
        const std::uint32_t id = stack.back();
        stack.pop_back();
        order.push_back(id);
        for (std::uint32_t c = nodes[id].first_child; c != kInvalidNode; c = nodes[c].next_sibling) {
            if (nodes[c].is_dir()) {
                stack.push_back(c);
            }
        }
    }

    std::vector<std::uint32_t> scratch;
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        const std::uint32_t id = *it;
        Node& dir = nodes[id];
        if (dir.is_deleted()) {
            dir.size = 0;
            dir.file_count = 0;
            dir.dir_count = 0;
            continue;
        }

        std::uint64_t total_size = 0;
        std::uint32_t total_files = 0;
        std::uint32_t total_dirs = 0;

        scratch.clear();
        for (std::uint32_t c = dir.first_child; c != kInvalidNode; c = nodes[c].next_sibling) {
            if (nodes[c].is_deleted()) {
                continue;
            }
            scratch.push_back(c);
            total_size += nodes[c].size;
            total_files += nodes[c].file_count;
            if (nodes[c].is_dir()) {
                total_dirs += 1 + nodes[c].dir_count;
            }
        }

        dir.size = total_size;
        dir.file_count = total_files;
        dir.dir_count = total_dirs;

        if (scratch.size() > 1) {
            std::sort(scratch.begin(), scratch.end(), [&](std::uint32_t a, std::uint32_t b) {
                if (nodes[a].size != nodes[b].size) {
                    return nodes[a].size > nodes[b].size;
                }
                return name_of(a) < name_of(b);
            });
            dir.first_child = scratch.front();
            for (std::size_t i = 0; i + 1 < scratch.size(); ++i) {
                nodes[scratch[i]].next_sibling = scratch[i + 1];
            }
            nodes[scratch.back()].next_sibling = kInvalidNode;
        } else if (scratch.size() == 1) {
            dir.first_child = scratch.front();
            nodes[scratch.front()].next_sibling = kInvalidNode;
        } else {
            dir.first_child = kInvalidNode;
        }
    }
}

void ScanTree::mark_deleted_and_recompute(std::uint32_t node_id) {
    if (!valid(node_id) || nodes[node_id].is_deleted()) {
        return;
    }

    const std::uint64_t delta_size = nodes[node_id].size;
    const std::uint32_t delta_files = nodes[node_id].file_count;
    const std::uint32_t delta_dirs = nodes[node_id].is_dir() ? (1u + nodes[node_id].dir_count) : 0u;
    const std::uint32_t parent_id = nodes[node_id].parent;

    // Iteratively mark subtree as deleted.
    std::vector<std::uint32_t> stack;
    stack.push_back(node_id);
    while (!stack.empty()) {
        const std::uint32_t cur = stack.back();
        stack.pop_back();
        Node& n = nodes[cur];
        if (n.is_deleted()) {
            continue;
        }
        n.flags |= kFlagDeleted;
        n.size = 0;
        n.file_count = 0;
        n.dir_count = 0;
        for (std::uint32_t c = n.first_child; c != kInvalidNode; c = nodes[c].next_sibling) {
            stack.push_back(c);
        }
    }

    // Subtract deltas up ancestor chain and re-sort each affected parent's child list.
    std::vector<std::uint32_t> scratch;
    std::uint32_t cur_parent = parent_id;
    while (valid(cur_parent)) {
        Node& p = nodes[cur_parent];
        p.size = (p.size >= delta_size) ? (p.size - delta_size) : 0;
        p.file_count = (p.file_count >= delta_files) ? (p.file_count - delta_files) : 0;
        p.dir_count = (p.dir_count >= delta_dirs) ? (p.dir_count - delta_dirs) : 0;

        scratch.clear();
        for (std::uint32_t c = p.first_child; c != kInvalidNode; c = nodes[c].next_sibling) {
            if (!nodes[c].is_deleted()) {
                scratch.push_back(c);
            }
        }
        if (scratch.empty()) {
            p.first_child = kInvalidNode;
        } else {
            std::sort(scratch.begin(), scratch.end(), [&](std::uint32_t a, std::uint32_t b) {
                if (nodes[a].size != nodes[b].size) {
                    return nodes[a].size > nodes[b].size;
                }
                return name_of(a) < name_of(b);
            });
            p.first_child = scratch.front();
            for (std::size_t i = 0; i + 1 < scratch.size(); ++i) {
                nodes[scratch[i]].next_sibling = scratch[i + 1];
            }
            nodes[scratch.back()].next_sibling = kInvalidNode;
        }

        cur_parent = p.parent;
    }
}

} // namespace hb::disk
