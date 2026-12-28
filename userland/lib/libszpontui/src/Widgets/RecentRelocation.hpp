#pragma once

// The review indexes only unavailable rows. Publication always looks them up
// by full token in the latest locked MRU, never by their old list position.
struct RecentRelocation {
    std::vector<RecentDocument> originals;
    CollectionRelocation move;

    std::string common_base() const {
        std::string base;
        for (const auto &item : originals) {
            if (!CollectionRelocation::safe(item.path)) continue;
            if (base.empty()) base = parent_dir(item.path);
            while (!CollectionRelocation::below(item.path, base)) base = parent_dir(base);
        }
        return base;
    }

    template<class Read, class Cancel>
    int scan(const RecentProfile &profile, Read read, Cancel cancelled) {
        PickerCollections::Documents docs;
        for (const auto &item : originals) {
            docs.push_back({item.path, {{item.file, item.link, S_IFREG}, {item.parent, item.parent_link, S_IFDIR}}});
        }
        std::vector<CollectionIssue> issues(docs.size(), {picker_text("Unavailable"), {}});
        if (int error = move.scan(docs, issues, {}, read, cancelled)) return error;
        for (auto &proposal : move.rows) {
            if (!proposal.version) continue;
            const auto &v = *proposal.version;
            if (!RecentDocument::capture(proposal.path, v.file, v.parent).recordable() ||
                std::any_of(profile.entries.begin(), profile.entries.end(), [&](const auto &entry) {
                    return entry.path == proposal.path;
                })) {
                proposal = {proposal.path, picker_text("Unavailable or already listed"), {}, false};
            }
        }
        return 0;
    }

    PickerSnapshot::Choice row(size_t i) const {
        const auto &item = originals[i];
        const auto &proposal = move.rows[i];
        auto result = std::make_shared<PickerSnapshot::Row>();
        result->recent = std::make_shared<RecentDocument>(item);
        std::string label = proposal.label ? proposal.label : picker_text("Outside base");
        if (proposal.version) {
            const auto &v = *proposal.version;
            result->identity = v.file;
            result->location = std::make_shared<PickerSnapshot::Location>(PickerSnapshot::Location{proposal.path, v.parent});
            result->preview = std::to_string(v.file.size) + " B";
            label = (proposal.selected ? "[+] " : "[ ] ") + label;
        }
        result->entry = {label + " · " + item.path, proposal.path, ":file"};
        return result;
    }

    bool unresolved(size_t i) const { return move.rows.empty() || !move.rows[i].version; }

    bool requested(size_t i, bool remove) const {
        return remove ? unresolved(i) : !unresolved(i) && move.rows[i].selected;
    }

    // Report the state actually read back after publication, including a
    // concurrent removal, eviction or replacement of any reviewed entry.
    std::string outcome(const RecentProfile &profile, bool remove) const {
        size_t applied = 0, requested_count = 0;
        std::string skipped;
        for (size_t i = 0; i < originals.size(); ++i) {
            if (!requested(i, remove)) continue;
            ++requested_count;
            auto &entries = profile.entries;
            bool done = std::find(entries.begin(), entries.end(), originals[i]) == entries.end();
            if (done && !remove) {
                const auto &row = move.rows[i];
                auto expected = RecentDocument::capture(row.path, row.version->file, row.version->parent);
                done = std::any_of(entries.begin(), entries.end(), [&](const auto &item) {
                    return item.path == expected.path && item.matches(row.version->file, row.version->parent) &&
                           picker_revision(item.file, expected.file);
                });
            }
            if (done) ++applied;
            else if (skipped.empty()) skipped = picker_text(" · Check again: ") + originals[i].path;
        }
        return std::string(remove ? picker_text("Removed ") : picker_text("Repaired ")) + std::to_string(applied) + "/" +
               std::to_string(requested_count) + skipped;
    }

    template<class Read>
    bool merge(RecentProfile &profile, bool remove, Read read) const {
        auto &entries = profile.entries;
        bool changed = false;
        for (size_t i = 0; i < originals.size(); ++i) {
            if (!requested(i, remove)) continue;
            const auto &old = originals[i];
            auto slot = std::find(entries.begin(), entries.end(), old);
            if (slot == entries.end()) continue;
            DocumentVersion now;
            int error = read(old.path, now, true);
            if (error == EAGAIN || error == EINTR || (!error && old.matches(now.file, now.parent))) continue;
            if (remove) {
                entries.erase(slot);
            } else {
                const auto &proposal = move.rows[i];
                if (std::any_of(entries.begin(), entries.end(), [&](const auto &e) { return e.path == proposal.path; }))
                    continue;
                auto epoch = szpont_tree_epoch();
                PickerIdentity base;
                DocumentVersion next;
                if (CollectionRelocation::directories(parent_dir(proposal.path)) ||
                    base.read(move.destination, -1, false) || !(base == move.folder) ||
                    read(proposal.path, next, false) || next.file.multiple ||
                    !proposal.version->same_parent(next) || !proposal.version->file.same_revision(next.file) ||
                    epoch != szpont_tree_epoch()) continue;
                *slot = RecentDocument::capture(proposal.path, next.file, next.parent);
            }
            changed = true;
        }
        return changed;
    }
};
