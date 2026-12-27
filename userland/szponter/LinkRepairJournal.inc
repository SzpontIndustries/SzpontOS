// Only a missing suffix is relocatable. Never collapse '..' across an alias
// or a missing directory, or guess a replacement from a matching basename.
Result missing_link_path(const std::string &link, const std::string &text, std::string &path) {
    if (text.empty() || text.size() > path_limit) return fail(EINVAL, "Invalid link text");
    path = text.front() == '/' ? "/" : parent_of(link);
    bool missing = false;
    for (size_t pos = 0; pos < text.size();) {
        auto end = text.find('/', pos);
        auto part = text.substr(pos, end - pos);
        pos = end == text.npos ? text.size() : end + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (missing) return fail(EINVAL, "Ambiguous parent traversal");
            path = parent_of(path);
            continue;
        }
        path += (path == "/" ? "" : "/") + part;
        if (!fits(path)) return fail(ENAMETOOLONG, "Old target");
        if (missing) continue;
        struct stat st{};
        if (lstat(path.c_str(), &st)) {
            if (errno != ENOENT) return fail(errno, "Inspect old target");
            missing = true;
        } else if (S_ISLNK(st.st_mode)) return fail(ELOOP, "Ambiguous or cyclic target");
        else if (end != text.npos && !S_ISDIR(st.st_mode)) return fail(ENOTDIR, "Old target");
    }
    return missing ? ok() : fail(EAGAIN, "Target already exists");
}

Result verify_repair_target(const Request &, const std::string &);
struct UndoJournal;
Result replace_link(Progress &, UndoJournal &, const Receipt &, const Request *, unsigned long);

Request link_request(const LinkProposal &item, const std::string &trash) {
    Request req{Operation::RepairLinks, item.link.path, item.target.path, item.link.version, item.parent};
    req.previous_link = item.before;
    req.link_text = item.after;
    req.target_version = item.target.version;
    req.target_parent = item.target_parent;
    req.trash_root = trash;
    return req;
}

constexpr size_t repair_limit = 256;

// Keep each proposal on one logical report row even for unusual filenames.
std::string repair_label(const std::string &path) {
    return std::any_of(path.begin(), path.end(), [](unsigned char c) {
        return c < 32 || c == 127 || c == '%';
    }) ? encode_path(path) : path;
}

struct LinkScan {
    Progress &p;
    const Request &req;
    Result result{ok()};
    std::set<std::pair<dev_t, ino_t>> visited{};
    size_t links{}, skipped{};
    bool limited{};

    bool excluded(const std::string &path) const {
        return reserved_trash_path(path) || (!req.trash_root.empty() && inside(path, req.trash_root));
    }

    void skip(const std::string &path, const std::string &reason) {
        if (++skipped <= 512) result.report.push_back("Skipped: " + repair_label(path) + " · " + repair_label(reason));
    }

    void inspect_link(Source link, file_version_t parent) {
        if (++links > repair_limit) { limited = true; return; }
        const auto &path = link.path;
        Source folder;
        auto r = pin_parent(path, folder, parent);
        if (!r.ok || !parent.filesystem || !check(path, link.version).ok) return skip(path, "Link or parent changed");
        struct stat st{};
        if (!stat(path.c_str(), &st)) {
            if (!req.sources.empty()) skip(path, "Target already exists");
            return;
        }
        if (errno != ENOENT) return skip(path, errno == ELOOP ? "Cyclic link" : strerror(errno));
        char bytes[path_limit + 1];
        auto n = retry([&] { return readlink(path.c_str(), bytes, sizeof(bytes)); });
        if (n <= 0 || size_t(n) > path_limit) return skip(path, "Unreadable or oversized link");
        LinkProposal item{link, {}, folder.version, {}, std::string(bytes, n), {}};
        std::string old;
        r = missing_link_path(path, item.before, old);
        if (!r.ok) return skip(path, r.detail);
        if (!inside(old, req.old_prefix) || excluded(old)) return skip(path, "Outside old folder: " + old);
        auto suffix = old.substr(req.old_prefix.size());
        auto &target = item.target.path;
        target = req.destination == "/" && !suffix.empty() ? suffix : req.destination + suffix;
        if (target != "/" && !fits(target)) return skip(path, "Target too long");
        Source owner;
        r = pin_parent(target, owner);
        if (!r.ok) return skip(path, target + " · " + r.detail);
        item.target_parent = owner.version;
        if (lstat(target.c_str(), &st) || szpont_lversion(target.c_str(), &item.target.version))
            return skip(path, target + " · " + strerror(errno));
        if (S_ISLNK(st.st_mode)) return skip(path, "Ambiguous or cyclic destination: " + target);
        if ((suffix.empty() || item.before.back() == '/' || (n >= 2 && item.before.substr(n - 2) == "/.")) && !S_ISDIR(st.st_mode))
            return skip(path, "Expected a folder: " + target);
        item.after = item.before.front() == '/' ? target : relative_link(path, target);
        r = verify_repair_target(link_request(item, req.trash_root), {});
        if (!r.ok) return skip(path, target + " · " + r.detail);
        if (!check(path, link.version).ok || !check(folder.path, folder.version).ok)
            return skip(path, "Link or folder changed");
        result.report.push_back(repair_label(path) + " · " + repair_label(item.before) + " → " +
                                repair_label(item.after) + " [" + repair_label(target) + "]");
        result.repairs.push_back(std::move(item));
    }

    void walk(int fd, const std::string &path) {
        struct stat st{};
        file_version_t parent{};
        if (fstat(fd, &st) || fversion(fd, &parent) || !visited.emplace(st.st_dev, st.st_ino).second) {
            close(fd);
            return skip(path, "Unavailable or repeated folder");
        }
        DIR *dir = fdopendir(fd);
        if (!dir) { close(fd); return skip(path, "Cannot read folder"); }
        while (!p.stop && !limited) {
            errno = 0;
            auto *entry = readdir(dir);
            if (!entry) {
                if (errno == EINTR) continue;
                if (errno) skip(path, strerror(errno));
                break;
            }
            auto name = entry->d_name;
            if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
            if (++p.total_entries > 32768) { limited = true; break; }
            Source child{(path == "/" ? path : path + "/") + name};
            if (excluded(child.path)) continue;
            if (!fits(child.path)) { skip(child.path, "Path limit"); continue; }
            if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) { skip(child.path, strerror(errno)); continue; }
            if (S_ISDIR(st.st_mode)) {
                int sub = openat(fd, name, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                if (sub < 0) skip(child.path, strerror(errno));
                else walk(sub, child.path);
            } else if (S_ISLNK(st.st_mode)) {
                if (szpont_lversion(child.path.c_str(), &child.version)) skip(child.path, strerror(errno));
                else inspect_link(child, parent);
            }
        }
        if (closedir(dir)) skip(path, "Folder close failed");
    }

    Result run() {
        std::string checked;
        if (!decode_path(encode_path(req.old_prefix), checked) || excluded(checked) || excluded(req.destination))
            return fail(EINVAL, "Invalid folder mapping");
        Source root;
        auto r = directories(req.destination, root);
        if (!r.ok || !same_object(root.version, req.target_version)) return fail(EAGAIN, "New folder changed");
        auto destination_version = root.version;
        result.report.push_back(repair_label(req.old_prefix) + " → " + repair_label(req.destination));
        if (req.sources.empty()) {
            r = directories(req.source, root);
            if (!r.ok || excluded(req.source) || !same_object(root.version, req.version)) return fail(EAGAIN, "Scan root changed");
            int fd = open(root.path.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) return fail(errno, "Open scan root");
            if (!check(root.path, root.version, fd).ok) { close(fd); return fail(EAGAIN, "Scan root changed"); }
            walk(fd, root.path);
        } else {
            if (req.sources.size() != req.source_parents.size()) return fail(EINVAL, "Missing link parents");
            for (size_t i = 0; i < req.sources.size() && !p.stop && !limited; ++i) {
                p.item = i + 1;
                auto &link = req.sources[i];
                if (excluded(link.path)) skip(link.path, "Protected location");
                else inspect_link(link, req.source_parents[i]);
            }
        }
        if (p.stop) return cancelled();
        if (!check(req.destination, destination_version).ok) return fail(EAGAIN, "New folder changed during scan");
        if (limited) result.report.push_back("Incomplete scan: limit of 256 links or 32768 entries reached.");
        if (skipped > 512) result.report.push_back("Only the first 512 skipped paths are listed.");
        result.detail = std::string(limited ? "Partial preview" : "Preview") + " · ready: " +
            std::to_string(result.repairs.size()) + " · skipped: " + std::to_string(skipped);
        return std::move(result);
    }
};

// Each forward publish saves its staged identity in the same locked group.
// Undo consumes only confirmed publications, retaining conflicts for retry.
Result repair_group(Progress &p, UndoJournal &journal, const Request &req, unsigned long id, Receipts *undo) {
    const size_t count = undo ? undo->size() : req.repairs.size();
    if (!count || count > repair_limit) return fail(EINVAL, "Invalid repair count");
    Result result = ok();
    size_t changed = 0;
    std::vector<file_version_t> published_parents;
    for (size_t i = 0; i < count; ++i) {
        if (p.stop) { result.error = ECANCELED; break; }
        p.item = i + 1;
        size_t index = count - i - 1;
        Result step;
        std::string path;
        if (undo) {
            path = (*undo)[index]->published;
            step = replace_link(p, journal, *(*undo)[index], nullptr, 0);
            if (step.published) undo->erase(undo->begin() + index);
        } else {
            auto one = link_request(req.repairs[i], req.trash_root);
            path = one.source;
            // Earlier siblings mutate the same directory. Refresh its counter
            // only after verifying the identity frozen by the preview.
            Source parent;
            step = one.directory.filesystem ? pin_parent(path, parent, one.directory) : fail(EINVAL, "Missing link parent");
            if (step.ok) {
                one.directory = parent.version;
                // A moved folder can itself contain links in this batch. Only
                // discount our own stage + rename, never external mutations.
                for (const auto &published : published_parents)
                    if (same_object(published, one.target_version)) one.target_version.changes += 2;
                Receipt receipt;
                receipt.published = path;
                receipt.parent = parent.version;
                receipt.repair = {one.version, one.previous_link, one.link_text};
                step = replace_link(p, journal, receipt, &one, id);
                if (step.published) published_parents.push_back(parent.version);
            }
        }
        if (step.published) ++changed;
        result.report.push_back(repair_label(path) + " · " + step.detail);
        if (!step.ok) result.error = step.error;
        result.cleanup_failed |= step.cleanup_failed;
        result.sync_failed |= step.sync_failed;
        if (step.cleanup_failed || step.sync_failed || step.error == ECANCELED || step.error == ENOSPC) break;
        Gate committed = Gate::Committed;
        p.gate.compare_exchange_strong(committed, Gate::Open);
    }
    result.published = changed != 0;
    result.ok = changed == count && !result.error;
    result.partial = !result.ok && result.published;
    result.detail = std::string(result.error == ECANCELED ? "Cancelled · " : "") +
        (undo ? "Restored: " : "Repaired: ") + std::to_string(changed) + " / " + std::to_string(count);
    return result;
}
