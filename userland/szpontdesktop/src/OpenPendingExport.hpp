#pragma once

// Keep the source journal locked throughout. Stage before taking snapshots:
// creating a sibling can itself advance a strict relocation directory token.
struct PendingExport {
    Options &options;
    OpenCollectionReport &report;
    std::string temp;
    int dir{-1}, fd{-1};
    std::vector<OpenDocument> documents;

    explicit PendingExport(Options &opts) : options(opts), report(opts.failures) {}
    PendingExport(const PendingExport &) = delete;
    ~PendingExport() {
        if (fd >= 0) {
            file_version_t held{};
            if (!temp.empty() && !fversion(fd, &held))
                szpont_publish_file(temp.c_str(), nullptr, 0, &held, nullptr);
            close(fd);
        }
        if (dir >= 0) close(dir);
    }

    bool stage() {
        std::string target = options.export_pending;
        auto slash = target.rfind('/');
        auto leaf = target.substr(slash + 1);
        if (leaf.empty() || leaf == "." || leaf == "..") { errno = EINVAL; return false; }
        struct stat st{};
        if (!lstat(target.c_str(), &st)) { errno = EEXIST; return false; }
        if (errno != ENOENT) return false;
        char parent[PATH_MAX];
        if (!realpath(slash == target.npos ? "." : target.substr(0, slash + 1).c_str(), parent)) return false;
        dir = open(parent, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) return false;
        temp = parent;
        if (temp != "/") temp += '/';
        temp += leaf.front() == '.' ? "_xdg-export.XXXXXX" : ".xdg-export.XXXXXX";
        fd = mkstemp(temp.data());
        return fd >= 0;
    }

    static bool sync(int file) {
        while (fsync(file)) if (errno != EINTR) return false;
        return true;
    }

    bool selected(size_t i, bool unknown) const {
        if (!report.indices.empty() && !report.indices.count(i + 1)) return false;
        if (!unknown || options.retry_unknown) return true;
        fprintf(stderr, "xdg-open: omitting record %zu: unknown delivery; use --retry-unknown to include it\n", i + 1);
        return false;
    }

    static int stale(size_t i) {
        fprintf(stderr, "xdg-open: cannot verify record %zu; no list published\n", i + 1);
        return Conflict;
    }

    int publish(const char *name, const file_version_t &source) {
        if (documents.empty()) {
            fputs("xdg-open: no pending records selected; no list published\n", stderr);
            return Conflict;
        }
        std::string bytes;
        for (const auto &doc : documents) {
            if (!doc.valid_position_type() || doc.operand.empty() || doc.operand.front() != '/' ||
                doc.operand.size() >= PATH_MAX || DocumentLaunch::same_object(source, doc.version) ||
                !doc.current()) return stale(doc.input_index);
            bytes.append(doc.operand).push_back('\0');
            if (doc.position.line) {
                bytes.append(std::to_string(doc.position.line)).push_back('\0');
                bytes.append(std::to_string(doc.position.column)).push_back('\0');
            }
            if (bytes.size() > Options::max_bytes) {
                fputs("xdg-open: export exceeds 512 KiB; select fewer indices\n", stderr);
                return DocumentError;
            }
        }
        for (size_t at = 0; at < bytes.size();) {
            ssize_t n = write(fd, bytes.data() + at, bytes.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { perror("xdg-open: writing export"); return DocumentError; }
            at += n;
        }
        file_version_t staged{}, parent{}, named{};
        if (!sync(fd) || fversion(fd, &staged)) { perror("xdg-open: staging export"); return DocumentError; }
        auto epoch = szpont_tree_epoch();
        for (const auto &doc : documents)
            if (!doc.recheck_type() || !doc.current()) return stale(doc.input_index);
        if (szpont_lversion(name, &named) || !DocumentLaunch::same_object(source, named) ||
            source.changes != named.changes) {
            fputs("xdg-open: source changed; no list published\n", stderr);
            return Conflict;
        }
        // A null destination version requires an absent name at rename time.
        if (fversion(dir, &parent) || szpont_publish_sibling(temp.c_str(), options.export_pending, &staged,
                                                           nullptr, &parent, epoch)) {
            perror("xdg-open: cannot publish export");
            return DocumentError;
        }
        temp.clear();
        if (!sync(dir) || szpont_lversion(options.export_pending, &named) ||
            !DocumentLaunch::same_object(staged, named) || staged.changes != named.changes) {
            fputs("xdg-open: export published but synchronization or verification failed\n", stderr);
            return DocumentError;
        }
        fprintf(stderr, "xdg-open: exported %zu records; retry with %s--%s0-from\n", documents.size(),
                options.folder ? "--show-in-folder " : "", documents.front().position.line ? "positions" : "files");
        return 0;
    }

    int from_report() {
        if (!stage()) { perror("xdg-open: export destination"); return DocumentError; }
        if (report.relocate && !report.roots[report.relocate].prepare(report.relocate, true)) {
            perror("xdg-open: relocation directory");
            return DocumentError;
        }
        if (report.rooted) options.base_directory = report.base.c_str();
        for (size_t i = 0; i < report.items.size(); ++i) {
            const auto &item = report.items[i];
            if (report.historical(item) || !selected(i, item.uncertain)) continue;
            const OpenCollectionRoot *root = &options.root;
            if (report.rooted || !item.mapped.empty()) root = report.retry_root(i);
            else if (!root->version().filesystem && !options.root.prepare(report.base.c_str())) return stale(i);
            auto &doc = documents.emplace_back(item.position);
            doc.input_index = i;
            const auto &record = !report.relocate && !item.replacement.empty() ? item.replacement : options.operands[i];
            if (!root || !doc.prepare_path(record, options, root) ||
                (!item.mime.empty() && item.mime != doc.source_mime)) return stale(i);
            // A once-missing file can become readable. Never relax a saved
            // guard, and require a complete identity for a move to a new base.
            if (report.relocate) {
                if (report.conflict(item, root->version(), doc.directory, doc.version)) return stale(i);
            } else if (report.changed_guard(item, root->version(), doc) != report.Unsent) return stale(i);
            if (!doc.root) doc.root = root;
        }
        return publish(report.name, report.report_file);
    }
};

int Dispatch::export_pending(Options &options, const std::vector<Batch> &saved, const file_version_t &source) {
    const auto &selection = options.failures;
    if (!journal.aliases(source)) return Conflict;
    if ((!selection.indices.empty() && *selection.indices.rbegin() > items.size()) ||
        (selection.relocate && base.empty())) {
        fputs("xdg-open: index outside journal or missing collection base for relocation\n", stderr);
        return Usage;
    }
    PendingExport output(options);
    if (!output.stage()) { perror("xdg-open: export destination"); return DocumentError; }
    std::vector<const OpenDocument *> original(items.size());
    for (const auto &batch : saved) for (const auto &doc : batch.documents) original[doc.input_index] = &doc;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto &item = items[i];
        if (!item.group || item.result == Confirmed || !output.selected(i, item.result == Unknown)) continue;
        auto &doc = output.documents.emplace_back(*original[i]);
        doc.check_access = true;
        if (selection.relocate || doc.mapped_record) {
            const auto &record = selection.relocate ? options.operands[i] : item.record;
            auto [it, fresh] = roots.try_emplace(selection.relocate ? std::string(selection.relocate) : item.destination);
            auto &root = it->second;
            file_version_t parent{}, file{};
            if ((fresh && !root.prepare(it->first.c_str(), true)) ||
                !DocumentLaunch::same_object(item.destination.empty() ? identity : item.root, root.version()) ||
                !root.snapshot(record, doc.path, parent, file, &doc.operand) ||
                !DocumentLaunch::same_object(doc.directory, parent) || !DocumentLaunch::same_object(doc.version, file) ||
                doc.version.changes != file.changes) return output.stale(i);
            doc.root = &root;
            doc.mapped_record = &record;
            doc.directory = parent;
            doc.parent = doc.path.substr(0, std::max<size_t>(1, doc.path.rfind('/')));
        } else if (!base.empty()) {
            auto &root = options.root;
            if ((!root.version().filesystem && !root.prepare(base.c_str())) || root.path() != canonical ||
                !DocumentLaunch::same_object(identity, root.version()) || !root.valid_record(options.operands[i]) ||
                root.join(options.operands[i]) != doc.operand || !root.contains(doc.path)) return output.stale(i);
        }
    }
    return output.publish(options.review_state, source);
}
