// Both directions replace a pinned symlink, never its referent. Undo may
// deliberately restore a dangling or cyclic spelling, including redundant '/'.
Result verify_link(const Receipt &receipt, bool forward) {
    const auto &path = receipt.published;
    const auto &link = receipt.repair;
    auto result = check(path, link.version);
    if (!result.ok) return result;
    char bytes[path_limit + 1];
    auto n = retry([&] { return readlink(path.c_str(), bytes, sizeof(bytes)); });
    if (n < 0) return fail(errno, "read symbolic link");
    if (std::string(bytes, n) != (forward ? link.before : link.after))
        return fail(EAGAIN, "symbolic link changed");
    if (forward) {
        struct stat st{};
        if (!stat(path.c_str(), &st)) return fail(EAGAIN, "link already resolves");
        if (errno != ENOENT && errno != ENOTDIR && errno != ELOOP)
            return fail(errno, "inspect old target");
    }
    return ok();
}

Result verify_repair_target(const Request &req, const std::string &stage) {
    if (req.operation == Operation::RepairLinks) {
        std::string old;
        auto status = missing_link_path(req.source, req.previous_link, old);
        if (!status.ok) return status;
    }
    const auto &path = req.destination;
    if (path == req.source || reserved_trash_path(path) || (!req.trash_root.empty() && inside(path, req.trash_root)))
        return fail(EINVAL, "invalid link target");
    std::string decoded;
    if ((path != "/" && (!fits(path) || !decode_path(encode_path(path), decoded))) ||
        (req.link_text != path && req.link_text != relative_link(req.source, path)) ||
        req.link_text.size() > path_limit) return fail(EINVAL, "invalid target path");

    // Reject aliases at every component. This makes the relative spelling
    // independent of intermediate links and rules out indirect cycles.
    Source folder;
    auto r = directories(parent_of(path), folder);
    if (!r.ok) return r;
    if (!same_object(req.target_parent, folder.version)) return fail(EAGAIN, "target folder replaced");
    struct stat direct{};
    if (lstat(path.c_str(), &direct)) return fail(errno, "inspect selected target");
    if (!S_ISDIR(direct.st_mode) && !S_ISREG(direct.st_mode)) return fail(EINVAL, "select a document or folder");
    auto expected = req.target_version;
    if (!stage.empty() && same_object(expected, req.directory)) ++expected.changes;
    r = check(path, expected);
    if (!r.ok) return r;
    if (access(path.c_str(), S_ISDIR(direct.st_mode) ? R_OK | X_OK : R_OK))
        return fail(errno, "access selected target");
    if (!stage.empty()) {
        struct stat via{};
        if (stat(stage.c_str(), &via)) return fail(errno, "resolve staged link");
        if (via.st_dev != direct.st_dev || via.st_ino != direct.st_ino)
            return fail(EAGAIN, "staged link resolves elsewhere");
    }
    return ok();
}

Result replace_link(Progress &p, UndoJournal &journal, const Receipt &receipt, const Request *req, unsigned long id) {
    const auto &path = receipt.published;
    const auto &link = receipt.repair;
    const auto &text = req ? link.after : link.before;
    if (!fits(path) || reserved_trash_path(path) || !receipt.parent.filesystem || text.empty() ||
        text.size() > path_limit || text.find('\0') != std::string::npos) return fail(EINVAL, "invalid symbolic link");
    p.phase = Phase::Verifying;
    Source parent;
    auto r = pin_parent(path, parent, receipt.parent);
    if (!r.ok) return r;
    if (req && !same(parent.version, receipt.parent)) return fail(EAGAIN, "link folder changed");
    r = verify_link(receipt, req != nullptr);
    if (r.ok && req) r = verify_repair_target(*req, {});
    if (!r.ok) return r;
    if (p.stop) return cancelled();

    unsigned long nonce;
    if (getentropy(&nonce, sizeof(nonce))) return fail(errno, "link staging name");
    Source stage{path.substr(0, path.rfind('/') + 1)};
    auto temporary = "." + std::to_string(nonce) + ".link";
    stage.path += temporary.substr(0, path_limit - stage.path.size());
    if (!fits(stage.path)) return fail(ENAMETOOLONG, "link staging name");
    if (szpont_stage(stage.path.c_str(), text.c_str(), &stage.version)) return fail(errno, "stage link");
    ++parent.version.changes; // Only our exclusive sibling creation is expected.

    // Persist the exact staged identity before the atomic rename. Even a stop
    // after publication leaves an undo record that cannot match a bystander.
    std::vector<UndoGroup> previous;
    if (req) {
        previous = journal.groups;
        auto saved = std::make_shared<Receipt>(receipt);
        saved->repair.version = stage.version;
        if (!journal.groups.empty() && journal.groups.back().id == id) {
            journal.groups.back().transfers.push_back(saved);
            ++journal.groups.back().revision;
        } else {
            if (journal.groups.size() == group_limit) journal.groups.erase(journal.groups.begin());
            journal.groups.push_back({id, 1, {}, {saved}});
        }
        r = journal.save();
    }
    for (int pass = 0; r.ok && pass < 8; ++pass) {
        auto epoch = szpont_tree_epoch();
        Source current;
        r = directories(parent.path, current);
        if (r.ok && !same(current.version, parent.version)) r = fail(EAGAIN, "link folder changed");
        if (r.ok) r = verify_link(receipt, req != nullptr);
        if (r.ok && req) r = verify_repair_target(*req, stage.path);
        if (!r.ok) break;
        if (p.stop || !p.commit()) { r = cancelled(); break; }
        p.phase = Phase::Publishing;
        int rc = szpont_publish_link(stage.path.c_str(), path.c_str(), &stage.version, &link.version, &parent.version, epoch);
        int error = errno;
        // A late filesystem error can be reported after the name was moved.
        // Keep the receipt if the staged identity has already reached its destination.
        if (!rc || (error != EAGAIN && check(path, stage.version).ok)) {
            p.phase = Phase::Syncing;
            r = sync_folder(parent.path, parent.version);
            if (rc && r.ok) r = fail(error, "publish symbolic link");
            r.published = true;
            r.created = stage.version;
            r.sync_failed = !r.ok;
            r.detail = std::string(req ? "Link repaired." : "Original link restored.") +
                       (r.ok ? "" : " Durability uncertain: " + r.detail);
            return r;
        }
        if (error != EAGAIN || pass == 7 || epoch == szpont_tree_epoch()) r = fail(error, "replace symbolic link");
        else p.gate = Gate::Open;
    }
    cleanup(stage, r);
    if (req) {
        journal.groups = std::move(previous);
        auto restored = journal.save();
        if (!restored.ok) {
            r.cleanup_failed = true;
            r.detail += "; check undo history: " + restored.detail;
        }
    }
    return r;
}
