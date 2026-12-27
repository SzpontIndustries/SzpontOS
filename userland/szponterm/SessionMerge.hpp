#pragma once

// Merge review compares individual shell slots. Presentation preferences
// follow the account live; the shell of an existing PTY does not. Compare
// the ordered pane identities, never paths, labels, or layout-local IDs.
struct MergeTab {
    TerminalProfile profile;
    std::vector<file_version_t> panes;

    bool matches(const MergeTab &other) const {
        if (!(profile == other.profile) || panes.size() != other.panes.size()) return false;
        for (size_t i = 0; i < panes.size(); ++i) {
            const auto &a = panes[i], &b = other.panes[i];
            if (!a.filesystem || !a.generation || a.filesystem != b.filesystem ||
                a.inode != b.inode || a.generation != b.generation) return false;
        }
        return !panes.empty();
    }
};

// Consume each live instance once so a set with two identical shells can
// supply the second one without adding two more on the next merge.
bool compare_merge(RestorePlan &plan, std::vector<MergeTab> live, bool initial) {
    bool changed = false;
    for (auto &row : plan.repairs) {
        if (!row.error.empty()) continue;
        // Once committed, report stale destinations per slot at launch;
        // one replaced directory must not prevent starting the other tabs.
        if (!plan.approved) row.error = prepare_directory(row.target);
        if (!row.error.empty()) {
            row.selected = row.duplicate = row.equivalent = false;
            continue;
        }
        MergeTab wanted{plan.profile, {row.target.identity}};
        auto match = std::find_if(live.begin(), live.end(), [&](const auto &tab) { return tab.matches(wanted); });
        bool found = match != live.end();
        if (found) live.erase(match);
        if (found != row.equivalent) changed = true;
        row.equivalent = found;
        if (!found) row.duplicate = false;
        if (found && !row.duplicate) row.selected = false;
        if (initial && !found && !row.failure.empty()) row.selected = true;
    }
    return changed;
}
