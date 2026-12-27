#pragma once

#include <cstdio>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include <algorithm>
#include <SzpontUI/Core/Utf8.hpp>

namespace SzponTerm {

inline constexpr size_t max_tabs = 128, max_depth = 8, max_name = 255;

// Root-to-leaf pairs: L/R (columns) or T/B (rows), then first-child percent.
struct PaneSlot {
    std::string path{};
    bool focused{true};
    bool first() const {
        for (size_t i = 0; i < path.size(); i += 2)
            if (path[i] == 'R' || path[i] == 'B') return false;
        return true;
    }
    bool operator==(const PaneSlot &other) const { return path == other.path && focused == other.focused; }
    bool operator!=(const PaneSlot &other) const { return !(*this == other); }
};

inline bool valid_name(const std::string &name) {
    return name.size() <= max_name && SzpontUI::Utf8::valid(name) &&
           std::none_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

inline void write_slot(std::string &data, const PaneSlot &slot) {
    data.push_back(char(slot.path.size() | (slot.focused ? 128 : 0)));
    data += slot.path;
}

inline bool read_slot(const std::string &data, size_t &pos, PaneSlot &slot) {
    if (pos >= data.size()) return false;
    unsigned char tag = data[pos++];
    size_t length = tag & 127;
    if (length % 2 || length > 2 * max_depth || length > data.size() - pos) return false;
    slot = {data.substr(pos, length), bool(tag & 128)};
    pos += length;
    return true;
}

// Consume exactly one complete, ordered binary tree with one selected leaf.
template<typename Directory>
bool valid_tab_slots(const std::vector<Directory> &dirs, size_t &i) {
    size_t focused = 0;
    auto visit = [&](auto &&visit, const std::string &prefix) -> bool {
        if (i >= dirs.size()) return false;
        const auto &slot = dirs[i].slot;
        if (slot.path.compare(0, prefix.size(), prefix)) return false;
        if (slot.path == prefix) {
            focused += slot.focused;
            ++i;
            return true;
        }
        if (prefix.size() >= 2 * max_depth || slot.path.size() < prefix.size() + 2) return false;
        char side = slot.path[prefix.size()], ratio = slot.path[prefix.size() + 1];
        if ((side != 'L' && side != 'T') || ratio < 10 || ratio > 90) return false;
        return visit(visit, prefix + side + ratio) && visit(visit, prefix + (side == 'L' ? 'R' : 'B') + ratio);
    };
    return visit(visit, {}) && focused == 1;
}

// Only user-assigned names, never dynamic titles, commands or live IDs.
struct ClosedPane {
    std::string path;
    file_version_t identity{};
    std::string name;
    PaneSlot slot;
};

struct ClosedTab {
    std::vector<ClosedPane> panes;
    int position{};
    uint64_t generation{}, id{};
    uint64_t revision{}, owner{};
    std::string failure{};

    bool matches(const ClosedTab &other) const {
        return generation == other.generation && id == other.id && revision == other.revision && owner == other.owner;
    }
};

struct ClosedTabHistory {
    static constexpr size_t capacity = 32;
    static constexpr size_t limit = 22 + capacity * (10 + 16 + 256 + max_tabs * (24 + 256 + 256 + 1 + 2 * max_depth));
    uint64_t generation{1}, last_id{};
    bool enabled{true};
    std::vector<ClosedTab> entries; // oldest first

    // Apply only reviewed pane locations. A fresh revision invalidates stale
    // selections in other windows before they can claim the old paths.
    ClosedTab *repair(const ClosedTab &source, const std::vector<size_t> &indices) {
        if (!enabled || source.owner || generation != source.generation ||
            indices.empty() || last_id == UINT64_MAX) return nullptr;
        auto it = std::find_if(entries.begin(), entries.end(), [&](const auto &e) { return e.matches(source); });
        if (it == entries.end() || it->panes.size() != source.panes.size()) return nullptr;
        for (auto i : indices) {
            if (i >= source.panes.size()) return nullptr;
            const auto &pane = source.panes[i];
            if (!pane.identity.filesystem || !pane.identity.generation || pane.path.empty() ||
                pane.path.front() != '/' || !valid_name(pane.path)) return nullptr;
        }
        for (auto i : indices) {
            it->panes[i].path = source.panes[i].path;
            it->panes[i].identity = source.panes[i].identity;
        }
        it->revision = ++last_id;
        it->failure.clear();
        return &*it;
    }

    // SZH1: enabled, generation and high-water mark (LE64), count, then
    // ID, directory identity, strip position and absolute NUL-terminated path.
    std::string encode() const {
        // SZH2 adds a claim revision from the same high-water sequence,
        // the restoring PID and a bounded diagnostic after each path.
        // SZH3 groups named directory/slot records under one ID and claim.
        std::string bytes = "SZH3";
        auto put = [&](uint64_t value) {
            for (unsigned shift = 0; shift < 64; shift += 8) bytes.push_back(char(value >> shift));
        };
        bytes.push_back(enabled);
        put(generation);
        put(last_id);
        bytes.push_back(char(entries.size()));
        for (const auto &entry : entries) {
            put(entry.id);
            bytes.push_back(char(entry.position));
            bytes.push_back(char(entry.panes.size()));
            for (const auto &pane : entry.panes) {
                put(pane.identity.filesystem);
                put(pane.identity.inode);
                put(pane.identity.generation);
                bytes += pane.path;
                bytes.push_back('\0');
                bytes += pane.name;
                bytes.push_back('\0');
                write_slot(bytes, pane.slot);
            }
            put(entry.revision);
            put(entry.owner);
            bytes += entry.failure;
            bytes.push_back('\0');
        }
        return bytes;
    }

    bool decode(const std::string &bytes) {
        bool legacy = !bytes.compare(0, 4, "SZH1");
        bool grouped = !bytes.compare(0, 4, "SZH3");
        if (bytes.size() < 22 || bytes.size() > limit || (!legacy && !grouped && bytes.compare(0, 4, "SZH2"))) return false;
        size_t pos = 4;
        auto byte = [&] { return static_cast<unsigned char>(bytes[pos++]); };
        auto get = [&] {
            uint64_t value = 0;
            for (unsigned shift = 0; shift < 64; shift += 8) value |= uint64_t(byte()) << shift;
            return value;
        };
        auto flag = byte();
        generation = get();
        last_id = get();
        size_t count = byte();
        if (!generation || flag > 1 || (!flag && count) || count > capacity) return false;
        enabled = flag;
        entries.clear();
        while (entries.size() < count) {
            if (bytes.size() - pos < 35) return false;
            ClosedTab entry;
            entry.generation = generation;
            entry.id = get();
            if (grouped) entry.position = byte();
            size_t panes = grouped ? byte() : 1;
            if (!entry.id || entry.id > last_id || (!entries.empty() && entries.back().id >= entry.id) ||
                !panes || panes > max_tabs) return false;
            for (size_t i = 0; i < panes; ++i) {
                if (bytes.size() - pos < 26) return false;
                auto &pane = entry.panes.emplace_back();
                pane.identity = {get(), get(), get(), 0};
                if (!grouped) entry.position = byte();
                auto end = bytes.find('\0', pos);
                if (!pane.identity.filesystem || !pane.identity.generation || bytes[pos] != '/' ||
                    end == std::string::npos || end - pos > 255) return false;
                pane.path = bytes.substr(pos, end - pos);
                pos = end + 1;
                if (grouped) {
                    end = bytes.find('\0', pos);
                    if (end == std::string::npos || end - pos > max_name) return false;
                    pane.name = bytes.substr(pos, end - pos);
                    pos = end + 1;
                    if (!valid_name(pane.name) || !read_slot(bytes, pos, pane.slot)) return false;
                }
            }
            size_t consumed = 0;
            if (entry.position >= int(max_tabs) || !valid_tab_slots(entry.panes, consumed) || consumed != panes) return false;
            if (!legacy) {
                if (bytes.size() - pos < 17) return false;
                entry.revision = get();
                entry.owner = get();
                auto end = bytes.find('\0', pos);
                if (end == std::string::npos || end - pos > 255 || entry.owner > INT32_MAX ||
                    entry.revision > last_id || (entry.revision && entry.revision <= entry.id) ||
                    (entry.owner && (!entry.revision || end != pos))) return false;
                entry.failure = bytes.substr(pos, end - pos);
                pos = end + 1;
            }
            entries.push_back(std::move(entry));
        }
        return pos == bytes.size();
    }
};

} // namespace SzponTerm
