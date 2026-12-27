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
        if (i - a <= j - b) {
            for (; a < i; ++a, ++b) changes.push_back({a, a + 1, {side[b]}});
        }
        if (a != i || b != j) changes.push_back({a, i, Expressions(side.begin() + b, side.begin() + j)});
    }
    return changes;
}

struct Fragment {
    size_t first, end;
    Expressions local, disk;
    bool conflict;
};
using Merge = std::vector<Fragment>;

inline Merge merge(const Expressions &base, const Expressions &local, const Expressions &disk) {
    auto left = edits(base, local), right = edits(base, disk);
    Merge plan;
    size_t l = 0, r = 0, cursor = 0;
    auto unchanged = [&](size_t end) {
        if (cursor < end)
            plan.push_back({cursor, end, Expressions(base.begin() + cursor, base.begin() + end), {}, false});
        cursor = end;
    };
    while (l < left.size() || r < right.size()) {
        auto first = std::min(l < left.size() ? left[l].first : base.size(),
                              r < right.size() ? right[r].first : base.size());
        unchanged(first);
        // Insertions at either boundary are independent of a replacement.
        // Only insertions at the very same gap compete with each other.
        auto insertion = [first](const auto &changes, size_t pos) {
            return pos < changes.size() && changes[pos].end == first;
        };
        bool gap = insertion(left, l) || insertion(right, r);
        size_t end = gap ? first : first + 1;
        size_t a = l, b = r;
        auto extend = [&](const auto &changes, size_t &pos) {
            if (gap) { if (insertion(changes, pos)) ++pos; return; }
            while (pos < changes.size() && changes[pos].first < end)
                end = std::max(end, changes[pos++].end);
        };
        do {
            extend(left, l);
            extend(right, r);
        } while (l < left.size() && left[l].first < end);

        auto render = [&](const auto &changes, size_t from, size_t to) {
            Expressions rows;
            size_t at = first;
            for (; from < to; ++from) {
                const auto &edit = changes[from];
                rows.insert(rows.end(), base.begin() + at, base.begin() + edit.first);
                rows.insert(rows.end(), edit.replacement.begin(), edit.replacement.end());
                at = edit.end;
            }
            rows.insert(rows.end(), base.begin() + at, base.begin() + end);
            return rows;
        };
        auto mine = render(left, a, l), theirs = render(right, b, r);
        bool conflict = a != l && b != r && mine != theirs;
        if (a == l) mine = std::move(theirs);
        plan.push_back({first, end, std::move(mine), std::move(theirs), conflict});
        cursor = end;
    }
    unchanged(base.size());
    return plan;
}
} // namespace CalcDocument
