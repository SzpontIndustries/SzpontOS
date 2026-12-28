/* Three-way expression alignment for SzpontCalc.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include <algorithm>
#include <string>
#include <vector>

namespace CalcDocument {
using Expressions = std::vector<std::string>;

struct Edit {
    size_t first, end; // half-open base range; an empty range inserts at a gap
    Expressions replacement;
};

inline std::vector<Edit> edits(const Expressions &base, const Expressions &side) {
    size_t i = 0;
    while (i < base.size() && i < side.size() && base[i] == side[i]) ++i;
    size_t j = i, n = base.size(), m = side.size();
    while (n > i && m > j && base[n - 1] == side[m - 1]) { --n; --m; }

    // Suffix LCS, keeping one score row and one traceback bit per pair.
    // Both dimensions are bounded by the worksheet row limit.
    const size_t start = i, width = m - start;
    std::vector<bool> drop((n - start) * width);
    std::vector<size_t> scores(m + 1);
    for (size_t a = n; a > start; --a) {
        size_t diagonal = 0;
        for (size_t b = m; b > start; --b) {
            auto below = scores[b - 1];
            if (base[a - 1] == side[b - 1]) scores[b - 1] = diagonal + 1;
            else if (below >= scores[b]) drop[(a - 1 - start) * width + b - 1 - start] = true;
            else scores[b - 1] = scores[b];
            diagonal = below;
        }
    }
    std::vector<Edit> changes;
    while (i < n || j < m) {
        if (i < n && j < m && base[i] == side[j]) { ++i; ++j; continue; }
        size_t a = i, b = j;
        while (i < n || j < m) {
            if (i < n && j < m && base[i] == side[j]) break;
            if (j == m || (i < n && drop[(i - start) * width + j - start])) ++i;
            else ++j;
        }
        // Pair changed rows positionally before treating surplus rows as
        // insertions. Editing the last row must not hide a competing append.
        for (; a < i && b < j; ++a, ++b) changes.push_back({a, a + 1, {side[b]}});
        // Keep adjacent deletions independent: the other side may have
        // edited just one of them, or inserted between two deleted rows.
        for (; a < i; ++a) changes.push_back({a, a + 1, {}});
        if (b != j) changes.push_back({i, i, Expressions(side.begin() + b, side.begin() + j)});
    }
    return changes;
}

struct Fragment {
    size_t first, end;
    Expressions local, disk;
    bool conflict;
    // How many source rows this fragment consumed, before any resolution.
    size_t local_count, disk_count;
    struct Identity {
        size_t first{}, end{};
        Expressions base, local, disk, before, after;
        bool operator==(const Identity &o) const {
            return first == o.first && end == o.end && base == o.base && local == o.local &&
                   disk == o.disk && before == o.before && after == o.after;
        }
    } identity;
};
using Merge = std::vector<Fragment>;
struct Decision { Fragment::Identity identity; char choice{}; };

inline Fragment::Identity identity(const Expressions &base, const Fragment &part) {
    Fragment::Identity key{part.first, part.end, {}, part.local, part.disk, {}, {}};
    if (part.first) key.before.push_back(base[part.first - 1]);
    if (part.end > part.first) key.base.assign(base.begin() + part.first, base.begin() + part.end);
    if (part.end < base.size()) key.after.push_back(base[part.end]);
    return key;
}

inline size_t decision_index(const std::vector<Decision> &decisions, const Fragment::Identity &key) {
    size_t found = decisions.size();
    for (size_t i = 0; i < decisions.size(); ++i) if (decisions[i].identity == key) {
        if (found != decisions.size()) return decisions.size();
        found = i;
    }
    return found;
}

inline Merge merge(const Expressions &base, const Expressions &local, const Expressions &disk) {
    auto left = edits(base, local), right = edits(base, disk);
    Merge plan;
    size_t l = 0, r = 0, cursor = 0;
    auto unchanged = [&](size_t end) {
        if (cursor < end)
            plan.push_back({cursor, end, Expressions(base.begin() + cursor, base.begin() + end), {}, false,
                            end - cursor, end - cursor, {}});
        cursor = end;
    };
    while (l < left.size() || r < right.size()) {
        auto first = std::min(l < left.size() ? left[l].first : base.size(),
                              r < right.size() ? right[r].first : base.size());
        unchanged(first);
        // Each edit occupies exactly one gap or one row. Consume gaps first.
        bool gap = (l < left.size() && left[l].end == first) ||
                   (r < right.size() && right[r].end == first);
        size_t end = gap ? first : first + 1;
        bool mine = l < left.size() && left[l].first == first && left[l].end == end;
        bool theirs = r < right.size() && right[r].first == first && right[r].end == end;
        Fragment part{first, end, {}, {}, false, mine ? left[l].replacement.size() : end - first,
                      theirs ? right[r].replacement.size() : end - first, {}};
        if (mine) part.local = std::move(left[l++].replacement);
        if (theirs) {
            auto &rows = right[r++].replacement;
            if (!mine) part.local = std::move(rows);
            else if (first == base.size()) {
                // Independent history events, even when the expression repeats.
                part.local.insert(part.local.end(), rows.begin(), rows.end());
            } else if (part.local != rows) {
                part.disk = std::move(rows);
                part.conflict = true;
            }
        }
        if (part.conflict) part.identity = identity(base, part);
        plan.push_back(std::move(part));
        cursor = end;
    }
    unchanged(base.size());
    return plan;
}
} // namespace CalcDocument
