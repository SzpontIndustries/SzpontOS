#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace SzpontDesktop {

struct ClipboardEntry {
    size_t id{}; // Session-local selection handle, never serialized.
    std::string text, name{};
    uint64_t key{}; // Stable across renames, moves and concurrent sessions.
    bool operator==(const ClipboardEntry &other) const {
        return key == other.key && name == other.name && text == other.text;
    }
};

struct ClipboardPinMerge {
    using List = std::vector<ClipboardEntry>;
    enum class Origin { Shared, Local, Disk, DeletedHere, DeletedElsewhere };
    struct Row {
        ClipboardEntry entry;
        Origin origin;
        int local, disk;
        bool keep{true};
    };
    std::vector<Row> rows;
    bool conflict{}, order_conflict{}, local_order{};

    static int position(const List &list, uint64_t key) {
        for (size_t i = 0; i < list.size(); ++i) if (list[i].key == key) return int(i);
        return -1;
    }

    void reorder(bool local) {
        local_order = local;
        // Keep variants adjacent and append additions absent on the chosen side.
        std::stable_sort(rows.begin(), rows.end(), [local](const Row &a, const Row &b) {
            int x = local ? a.local : a.disk, y = local ? b.local : b.disk;
            if (x == y) return (local ? a.disk : a.local) < (local ? b.disk : b.local);
            return y < 0 || (x >= 0 && x < y);
        });
    }

    List selected() const {
        List list;
        for (const auto &row : rows) if (row.keep) {
            auto entry = row.entry;
            // Keeping both names forks the local version into a separate pin.
            if (row.origin == Origin::Local && std::any_of(rows.begin(), rows.end(), [&](const Row &other) {
                return other.keep && other.origin == Origin::Disk && other.entry.key == entry.key;
            })) {
                entry.key = 0;
                entry.id = 0; // The original selection handle stays with the disk key.
            }
            list.push_back(std::move(entry));
        }
        return list;
    }

    void compare(const List &base, const List &local, const List &disk, bool reviewed = false) {
        *this = {};
        auto moved = [&](const List &side, int pos, int original) {
            for (int i = 0; i < int(side.size()); ++i) {
                int old = position(base, side[i].key);
                if (old >= 0 && (i < pos) != (old < original)) return true;
            }
            return false;
        };
        auto merge = [&](uint64_t key) {
            int b = position(base, key), l = position(local, key), d = position(disk, key);
            auto add = [&](ClipboardEntry entry, Origin origin) {
                if (l >= 0 && local[l].text == entry.text && origin != Origin::Disk) entry.id = local[l].id;
                rows.push_back({std::move(entry), origin, l, d});
            };
            if (l < 0 && d < 0) return;
            if (l < 0 || d < 0) {
                const auto &side = l < 0 ? disk : local;
                int pos = l < 0 ? d : l;
                if (b < 0) add(side[pos], l < 0 ? Origin::Disk : Origin::Local);
                else if (reviewed || !(side[pos] == base[b]) || moved(side, pos, b)) {
                    conflict = true;
                    add(side[pos], l < 0 ? Origin::DeletedHere : Origin::DeletedElsewhere);
                    // Preserve an explicit exclusion when only unrelated pins changed.
                    if (reviewed && l < 0 && side[pos] == base[b]) rows.back().keep = false;
                }
            } else if (local[l] == disk[d]) add(local[l], Origin::Shared);
            else if (!reviewed && b >= 0 && local[l] == base[b]) {
                add(disk[d], Origin::Disk);
                if (local[l].text == disk[d].text) rows.back().entry.id = local[l].id;
            }
            else if (b >= 0 && disk[d] == base[b]) add(local[l], Origin::Local);
            else {
                conflict = true;
                add(local[l], Origin::Local);
                add(disk[d], Origin::Disk);
            }
        };
        for (const auto &entry : base) merge(entry.key);
        for (const auto &entry : disk) if (position(base, entry.key) < 0) merge(entry.key);
        for (const auto &entry : local)
            if (position(base, entry.key) < 0 && position(disk, entry.key) < 0) merge(entry.key);

        // Merge relative order pairwise: either side may reverse a base pair.
        // Disjoint moves compose; a cycle requires an explicit order choice.
        std::vector<std::vector<size_t>> after(rows.size());
        std::vector<int> degree(rows.size());
        for (size_t i = 0; i < rows.size(); ++i) for (size_t j = i + 1; j < rows.size(); ++j) {
            const auto &a = rows[i], &b = rows[j];
            if (a.entry.key == b.entry.key) continue;
            if (a.entry.name == b.entry.name &&
                ((a.origin == Origin::Local && b.origin == Origin::Disk) ||
                 (a.origin == Origin::Disk && b.origin == Origin::Local))) conflict = true;
            bool here = a.local >= 0 && b.local >= 0, there = a.disk >= 0 && b.disk >= 0;
            if (!here && !there) continue;
            bool reverse = (here && a.local > b.local) || (there && a.disk > b.disk);
            after[reverse ? j : i].push_back(reverse ? i : j);
            ++degree[reverse ? i : j];
        }
        std::vector<size_t> order;
        while (order.size() < rows.size()) {
            auto it = std::find(degree.begin(), degree.end(), 0);
            if (it == degree.end()) {
                conflict = order_conflict = true;
                return reorder(false);
            }
            *it = -1;
            order.push_back(it - degree.begin());
            for (auto next : after[order.back()]) --degree[next];
        }
        std::vector<Row> sorted;
        for (auto i : order) sorted.push_back(std::move(rows[i]));
        rows = std::move(sorted);
    }
};

} // namespace SzpontDesktop
