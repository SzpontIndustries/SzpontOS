#pragma once

// Included alongside the private session codecs in TerminalTabs.cpp. SZP1:
// set name, window count, then (tab count, active index, [path, title]...).
// Counts are bytes, strings NUL-terminated, trailer is the LE64 checksum.
// A leading '~' denotes HOME; absolute paths are display-only source labels.
std::string transfer_home() {
    const char *home = getenv("HOME");
    if (!home || *home != '/') return {};
    SessionDirectory root{home};
    if (!prepare_directory(root).empty() || !clean_path(root.path)) return {};
    return root.path;
}

Publication export_set(const std::string &path, const std::string &name, const Layouts &windows) {
    auto home = transfer_home();
    if (home.empty()) return Publication::Failed;
    std::string data = "SZP2" + name + '\0';
    data.push_back(char(windows.size()));
    for (const auto &window : windows) {
        data.push_back(char(window.dirs.size()));
        data.push_back(char(window.active));
        for (const auto &dir : window.dirs) {
            if (!clean_path(dir.path)) return Publication::Failed;
            // Shell cwd samples may retain symlink spellings. Resolve existing
            // paths, but keep missing folders available for destination repair.
            char resolved[PATH_MAX];
            std::string source = realpath(dir.path.c_str(), resolved) ? resolved : dir.path;
            if (!clean_path(source)) return Publication::Failed;
            if (under_prefix(source, home)) {
                data += '~';
                if (source != home) data += source.substr(home == "/" ? 0 : home.size());
            } else data += source;
            data.push_back('\0');
            data.append(dir.name).push_back('\0');
            write_slot(data, dir.slot);
        }
    }
    auto sum = checksum(data);
    for (unsigned shift = 0; shift < 64; shift += 8) data.push_back(char(sum >> shift));

    // Publish a new private file only. Never overwrite a profile or another export.
    Profile output(ProfileKind::Sets, path);
    std::string temp = output.parent + (output.parent == "/" ? "" : "/") + ".szp-XXXXXX";
    file_version_t staged{};
    if (!output.pin() || !stage_file(output, temp, data, staged)) return Publication::Failed;
    if (!output.change(temp, path.c_str(), staged)) {
        file_version_t current{};
        if (!version_at(path, current) || !same_version(current, staged)) {
            output.change(temp, nullptr, staged);
            return Publication::Failed;
        }
    }
    return sync_parent_directory(path) ? Publication::Saved : Publication::Unsynced;
}

// Keep only the first selected spelling of each directory in pane order.
struct ProjectFolders {
    std::vector<file_version_t> identities;
    std::string files0;

    bool add(const SessionDirectory &dir) {
        for (const auto &id : identities)
            if (SzpontDesktop::DocumentLaunch::same_object(id, dir.identity)) return false;
        identities.push_back(dir.identity);
        files0.append(dir.path).push_back('\0');
        return true;
    }
};

Publication export_project(const FilePicker::SaveTarget &target, const ProjectFolders &project, int &error,
                           const std::function<bool()> &still_current) {
    error = EINVAL;
    if (project.files0.empty() || !clean_path(target.path) || target.path == "/") return Publication::Failed;
    error = EAGAIN;
    if (!still_current()) return Publication::Conflict;
    Profile output(ProfileKind::Sets, target.path);
    file_version_t before{};
    if (!output.pin() || szpont_lversion(output.parent.c_str(), &before) ||
        !SzpontDesktop::DocumentLaunch::same_object(before, target.parent) || target.conflict())
        return Publication::Conflict;
    if (int rc = ExportRecovery::capacity(output.parent, project.files0.size())) {
        error = rc;
        return Publication::Failed;
    }
    std::string temp = output.parent + (output.parent == "/" ? "" : "/") + ".files0-XXXXXX";
    file_version_t staged{};
    if (!stage_file(output, temp, project.files0, staged)) {
        error = errno;
        return Publication::Failed;
    }

    // Include the source checks in the namespace epoch guarded by publication.
    // A retry must repeat them, even if only the destination directory changed.
    auto result = Publication::Conflict;
    for (int attempt = 0; attempt < 3; ++attempt) {
        auto epoch = szpont_tree_epoch();
        file_version_t parent{};
        if (!epoch || szpont_lversion(output.parent.c_str(), &parent) ||
            !SzpontDesktop::DocumentLaunch::same_object(parent, target.parent) ||
            parent.changes != before.changes + 1 || !still_current()) break;
        if (!szpont_publish_sibling(temp.c_str(), target.path.c_str(), &staged,
                                    target.version ? &*target.version : nullptr, &parent, epoch))
            return sync_parent_directory(target.path) ? Publication::Saved : Publication::Unsynced;
        if (errno != EAGAIN) { error = errno; result = Publication::Failed; break; }
    }
    output.change(temp, nullptr, staged);
    return result;
}

bool preview_set(const std::string &path, std::string &name, RestorePlan &plan) {
    std::string data;
    file_version_t version{};
    if (!read_snapshot(path, version, data, max_profile, false) || data.size() < 13 ||
        (data.compare(0, 4, "SZP1") && data.compare(0, 4, "SZP2"))) return false;
    uint64_t sum = 0;
    for (int i = 0; i < 8; ++i) {
        sum = (sum << 8) | static_cast<unsigned char>(data.back());
        data.pop_back();
    }
    if (sum != checksum(data)) return false;
    size_t pos = 4;
    auto text = [&](std::string &out) {
        auto end = data.find('\0', pos);
        if (end == std::string::npos || end - pos > max_directory + 1) return false;
        out = data.substr(pos, end - pos);
        pos = end + 1;
        return true;
    };
    if (!text(name) || !valid_set(name) || pos == data.size()) return false;
    size_t count = static_cast<unsigned char>(data[pos++]);
    if (!count || count > max_tabs) return false;
    for (size_t w = 0; w < count; ++w) {
        if (data.size() - pos < 2) return false;
        size_t tabs = static_cast<unsigned char>(data[pos++]);
        size_t active = static_cast<unsigned char>(data[pos++]);
        if (active >= tabs || plan.repairs.size() + tabs > max_tabs) return false;
        plan.windows.push_back({{}, active});
        for (size_t t = 0; t < tabs; ++t) {
            SessionDirectory dir{};
            if (!text(dir.path) || !text(dir.name) || !valid_name(dir.name)) return false;
            if (data[3] == '2' && !read_slot(data, pos, dir.slot)) return false;
            if (dir.path != "~" && !clean_path(dir.path) &&
                (dir.path.compare(0, 2, "~/") || dir.path == "~/" || !clean_path(dir.path.substr(1)))) return false;
            plan.windows.back().dirs.push_back(std::move(dir));
            plan.repairs.push_back({w, t, "External · assign a folder"});
        }
        if (!valid_slots(plan.windows.back())) return false;
    }
    if (pos != data.size()) return false;

    auto home = transfer_home();
    for (auto &row : plan.repairs) {
        const auto &source = plan.windows[row.window].dirs[row.tab].path;
        if (source.front() != '~') {
            row.error = row.reason;
            continue;
        }
        row.reason = "HOME";
        if (home.empty()) {
            row.error = "HOME unavailable";
            continue;
        }
        row.target.path = home == "/" && source != "~" ? source.substr(1) : home + source.substr(1);
        row.error = prepare_directory(row.target);
        if (row.error.empty() && (!clean_path(row.target.path) || !under_prefix(row.target.path, home)))
            row.error = "Outside HOME · assign a folder";
        row.selected = row.error.empty();
    }
    return true;
}

Layouts selected_layouts(const RestorePlan &plan, std::vector<size_t> *slots = nullptr) {
    LayoutIds ids;
    Layouts result;
    size_t previous = max_tabs;
    size_t previous_tab = max_tabs, first = 0;
    auto finish_tab = [&] {
        if (result.empty()) return;
        auto &window = result.back();
        std::vector<PaneSlot *> kept;
        for (size_t j = first; j < window.dirs.size(); ++j) kept.push_back(&window.dirs[j].slot);
        prune_slots(kept);
        if (window.active >= first)
            for (size_t j = first; j < window.dirs.size(); ++j)
                if (window.dirs[j].slot.focused) window.active = j;
    };
    if (slots) slots->clear();
    for (size_t i = 0; i < plan.repairs.size(); ++i) {
        const auto &row = plan.repairs[i];
        if (!row.selected || !row.error.empty()) continue;
        if (plan.joining && row.equivalent && !row.duplicate) continue;
        if (slots) slots->push_back(i);
        const auto &source = plan.windows[row.window];
        size_t tab = row.tab;
        while (tab && !source.dirs[tab].slot.first()) --tab;
        if (previous != row.window || previous_tab != tab) {
            finish_tab();
            if (previous != row.window) result.push_back({{}, 0, ids.allocate_id()});
            first = result.back().dirs.size();
            previous = row.window;
            previous_tab = tab;
        }
        auto &window = result.back();
        // If the active tab was skipped, prefer its closest surviving predecessor.
        if (row.tab <= source.active) window.active = window.dirs.size();
        window.dirs.push_back({row.target.path, row.target.identity, plan.joining ? 0 : ids.allocate_id(), source.dirs[row.tab].name});
        window.dirs.back().slot = source.dirs[row.tab].slot;
    }
    finish_tab();
    return result;
}
