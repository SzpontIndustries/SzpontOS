Result clipboard_document(Progress &p, const Request &req) {
    const auto &path = req.destination;
    if (!req.clipboard_owner || !req.clipboard_bytes || req.clipboard_bytes->empty() ||
        req.clipboard_bytes->size() > (8u << 20) || !req.directory.filesystem ||
        !fits(path) || path.front() != '/' || path.find('\0') != std::string::npos || reserved_trash_path(path))
        return fail(EINVAL, tr("Invalid clipboard document or destination", "Błędny dokument schowka lub cel"));
    const auto &bytes = *req.clipboard_bytes;
    p.phase = Phase::Verifying;
    p.total_entries = 1;
    p.total_bytes = bytes.size();
    if (req.clipboard_png) {
        if (!readable_clipboard_png(bytes, p.stop))
            return p.stop ? cancelled() : fail(EINVAL, tr("Invalid or unsupported PNG", "Błędny lub nieobsługiwany PNG"));
    } else if (!SzpontUI::Utf8::valid(bytes)) {
        return fail(EINVAL, tr("Clipboard is not UTF-8 text", "Schowek nie zawiera tekstu UTF-8"));
    }
    if (p.cancelled()) return cancelled();
    Source parent;
    auto r = pin_parent(path, parent, req.directory);
    if (!r.ok) return r;
    Publication target(path, Naming::Fixed);
    auto replace = req.target_version;
    if (replace.filesystem) {
        struct stat st{};
        if (lstat(path.c_str(), &st)) return fail(errno, tr("inspect destination", "sprawdzanie celu"));
        if (!S_ISREG(st.st_mode)) return fail(EINVAL, tr("Not a regular document", "To nie jest zwykły dokument"));
        r = check(path, replace);
        if (!r.ok) return r;
        Conflict conflict{};
        conflict.incoming = {{req.clipboard_png ? "Clipboard.png" : "Clipboard.txt"}, bytes.size(), time(nullptr)};
        conflict.existing = {{path, replace}, static_cast<unsigned long>(st.st_size), st.st_mtime};
        conflict.encoding = req.clipboard_png ? "PNG" : "UTF-8";
        conflict.keep_only = st.st_nlink != 1;
        auto choice = ask_conflict(p, std::move(conflict));
        if (p.stop) return cancelled();
        if (choice == Decision::KeepBoth) {
            target.limit = std::min(component_limit, path_limit - target.prefix.size());
            r = target.alternate(p);
            if (!r.ok) return r;
            replace = {};
        } else if (choice != Decision::Replace || st.st_nlink != 1) {
            r.skipped = true;
            return r;
        }
    }

    unsigned long nonce{};
    if (getentropy(&nonce, sizeof(nonce))) return fail(errno, tr("temporary document name", "nazwa dokumentu tymczasowego"));
    auto leaf = ".szp-clip-" + std::to_string(nonce);
    auto tmp = target.prefix + leaf;
    if (!fits(tmp) || tmp == target.path) return fail(ENAMETOOLONG, tr("temporary document", "dokument tymczasowy"));
    int dir = retry([&] { return open(parent.path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); });
    if (dir < 0) return fail(errno, tr("open destination folder", "otwieranie katalogu docelowego"));
    r = check(parent.path, parent.version, dir);
    auto verify = [&](size_t pending) {
        if (int error = check_export_destination(dir, parent.path, target.path, replace.filesystem, pending))
            return fail(error, tr("check destination space and access", "kontrola miejsca i dostępu do celu"));
        if (replace.filesystem) return check(target.path, replace);
        struct stat st{};
        if (!lstat(target.path.c_str(), &st)) return fail(EEXIST, tr("destination appeared", "cel pojawił się"));
        return errno == ENOENT ? ok() : fail(errno, tr("inspect destination", "sprawdzanie celu"));
    };
    if (r.ok) r = verify(bytes.size());
    if (r.ok && p.cancelled()) r = cancelled();
    int fd = -1;
    if (r.ok) {
        fd = retry([&] { return openat(dir, leaf.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600); });
        if (fd < 0) r = fail(errno, tr("create temporary document", "tworzenie dokumentu tymczasowego"));
    }
    if (!r.ok) { finish(dir, r); return r; }
    ++parent.version.changes; // Our exclusive insertion is the only expected mutation.
    Entry entry{};
    auto &staged = entry.source;
    if (retry([&] { return fversion(fd, &staged); })) r = fail(errno, tr("identify temporary document", "rozpoznawanie dokumentu tymczasowego"));
    else if (staged.changes) {
        staged = {};
        r = fail(EAGAIN, tr("temporary document changed", "dokument tymczasowy zmieniony"));
    }
    p.phase = Phase::Copying;
    for (size_t pos = 0; r.ok && pos < bytes.size();) {
        if (p.cancelled()) { r = cancelled(); break; }
        auto count = std::min<size_t>(65536, bytes.size() - pos);
        auto n = retry([&] { return write(fd, bytes.data() + pos, count); });
        if (n <= 0) { r = fail(n ? errno : EIO, tr("write clipboard document", "zapis dokumentu schowka")); break; }
        ++staged.changes;
        pos += n;
        p.bytes = pos;
    }
    p.phase = Phase::Syncing;
    flush(fd, r);
    if (r.ok && fstat(fd, &entry.st)) r = fail(errno, tr("inspect temporary document", "sprawdzanie dokumentu tymczasowego"));
    if (r.ok && (entry.st.st_nlink != 1 || size_t(entry.st.st_size) != bytes.size()))
        r = fail(EAGAIN, tr("temporary document changed", "dokument tymczasowy zmieniony"));
    if (r.ok) r = check(tmp, staged, fd);
    finish(fd, r);
    flush(dir, r);

    bool published = false;
    p.phase = Phase::Verifying;
    if (p.stop) r = cancelled();
    for (int attempt = 0; r.ok && attempt < 8; ++attempt) {
        auto epoch = szpont_tree_epoch();
        if (!epoch) { r = fail(EAGAIN, tr("verify destination namespace", "sprawdzanie przestrzeni nazw celu")); break; }
        Source current;
        r = pin_parent(target.path, current, parent.version);
        if (r.ok && !same(current.version, parent.version)) r = fail(EAGAIN, tr("destination folder changed", "katalog docelowy zmieniony"));
        if (r.ok) r = verify(0);
        if (!r.ok) break;
        if (!p.commit()) { r = cancelled(); break; }
        p.phase = Phase::Publishing;
        if (!szpont_publish_sibling(tmp.c_str(), target.path.c_str(), &staged,
                                    replace.filesystem ? &replace : nullptr, &parent.version, epoch)) {
            published = true;
            break;
        }
        int error = errno;
        if (error == EAGAIN && attempt < 7 && epoch != szpont_tree_epoch()) continue;
        r = fail(error, tr("publish clipboard document", "publikowanie dokumentu schowka"));
        // A filesystem may report a late flush error after the rename.
        published = !r.conflict && check(target.path, staged).ok && szpont_lversion(tmp.c_str(), &current.version) && errno == ENOENT;
    }
    if (!published) {
        p.phase = Phase::Cleanup;
        if (!staged.filesystem || szpont_publish_file(tmp.c_str(), nullptr, 0, &staged, nullptr)) {
            r.cleanup_failed = true;
            r.detail += tr("; check temporary document: ", "; sprawdź dokument tymczasowy: ") + tmp;
        }
        finish(dir, r);
        return r;
    }
    p.phase = Phase::Syncing;
    auto synced = ok();
    flush(dir, synced);
    finish(dir, synced);
    if (r.ok) r = synced;
    r.sync_failed = !r.ok;
    r.published = true;
    r.created = staged;
    r.published_name = target.path.substr(target.prefix.size());
    p.entries = 1;
    // Never adopt the version of a subsequent edit or undo a replacement.
    if (replace.filesystem) p.irreversible = true;
    else p.journal.push_back(std::make_shared<Receipt>(Receipt{target.path, {}, parent.version, {}, Tree{entry}}));
    return r;
}
