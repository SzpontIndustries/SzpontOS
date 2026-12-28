#pragma once

// Keep the source journal locked throughout. Stage before taking snapshots:
// creating a sibling can itself advance a strict relocation directory token.
struct PendingExport {
    Options &options;
    OpenCollectionReport &report;
    OpenCollectionRoot project;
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

    bool prepare_destination() {
        std::string target = options.export_target();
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
        return true;
    }

    bool stage() {
        if (dir < 0 && !prepare_destination()) return false;
        if (options.export_base && !options.export_root.current()) { errno = EAGAIN; return false; }
        fd = mkstemp(temp.data());
        if (fd < 0 || !options.export_base) return fd >= 0;
        // Staging inside the project can change its directory revision. Pin
        // that revision only if the directory held before loading still agrees.
        if (!project.prepare(options.export_base, true)) return false;
        if (project.path() != options.export_root.path() ||
            !DocumentLaunch::same_object(project.version(), options.export_root.version())) {
            errno = EAGAIN;
            return false;
        }
        return true;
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

    bool verify_relative(const OpenDocument &doc, const std::string &record) const {
        std::string resolved;
        file_version_t parent{}, file{};
        // A saved journal parent may predate the staging file. Compare its
        // identity, while requiring the exact saved document revision.
        return project.snapshot(record, resolved, parent, file) && resolved == doc.path &&
               DocumentLaunch::same_object(parent, doc.directory) &&
               DocumentLaunch::same_object(file, doc.version) && file.changes == doc.version.changes;
    }

    static std::string quoted(std::string_view value) {
        std::string word = "'";
        for (char c : value) {
            if (c == '\'') word += "'\\''";
            else word += c;
        }
        return word + "'";
    }

    int publish(const char *name = nullptr, const file_version_t &source = {}) {
        if (documents.empty()) {
            fputs("xdg-open: no records selected; no list published\n", stderr);
            return Conflict;
        }
        std::string bytes;
        const bool versioned = !documents.front().position.metadata.empty();
        if (versioned) bytes.append(DocumentLaunch::position_header);
        std::vector<std::string> relative;
        for (const auto &doc : documents) {
            if (versioned != !doc.position.metadata.empty()) return stale(doc.input_index);
            if (!doc.valid_position_type() || doc.operand.empty() || doc.operand.front() != '/' ||
                doc.operand.size() >= PATH_MAX || (name && DocumentLaunch::same_object(source, doc.version)) ||
                !doc.current()) return stale(doc.input_index);
            if (options.export_base) {
                if (!project.contains(doc.operand) || !project.contains(doc.path)) {
                    fprintf(stderr, "xdg-open: record %zu outside --export-base; no list published\n", doc.input_index + 1);
                    return Conflict;
                }
                auto &record = relative.emplace_back(doc.operand, project.path().size() + (project.path() != "/"));
                if (!project.valid_record(record)) return stale(doc.input_index);
                bytes.append(record);
            } else bytes.append(doc.operand);
            bytes.push_back('\0');
            if (doc.position.line) {
                const auto &pos = doc.position;
                bytes.append(pos.line_field.empty() ? std::to_string(pos.line) : pos.line_field).push_back('\0');
                bytes.append(pos.column_field.empty() ? std::to_string(pos.column) : pos.column_field).push_back('\0');
                if (versioned) bytes.append(pos.metadata).push_back('\0');
            }
            if (bytes.size() > Options::max_bytes) {
                fputs("xdg-open: export exceeds 512 KiB; select fewer indices\n", stderr);
                return DocumentError;
            }
        }
        for (size_t at = 0; at < bytes.size();) {
            ssize_t n = write(fd, bytes.data() + at, bytes.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (!n) errno = EIO;
            if (n <= 0) { perror("xdg-open: writing export"); return DocumentError; }
            at += n;
        }
        file_version_t staged{}, parent{}, named{};
        if (!sync(fd) || fversion(fd, &staged)) { perror("xdg-open: staging export"); return DocumentError; }
        auto epoch = szpont_tree_epoch();
        for (size_t i = 0; i < documents.size(); ++i) {
            const auto &doc = documents[i];
            if (!doc.recheck_type() || !doc.current() ||
                (options.export_base && !verify_relative(doc, relative[i]))) return stale(doc.input_index);
        }
        if (name && (szpont_lversion(name, &named) || !DocumentLaunch::same_object(source, named) ||
                     source.changes != named.changes)) {
            fputs("xdg-open: source changed; no list published\n", stderr);
            return Conflict;
        }
        if (!options.manifest_current() || (options.clipboard && !options.clipboard->confirm())) return Conflict;
        // A null destination version requires an absent name at rename time.
        const char *target = options.export_target();
        if (fversion(dir, &parent) || szpont_publish_sibling(temp.c_str(), target, &staged,
                                                           nullptr, &parent, epoch)) {
            perror("xdg-open: cannot publish export");
            return DocumentError;
        }
        temp.clear();
        if (!sync(dir) || szpont_lversion(target, &named) ||
            !DocumentLaunch::same_object(staged, named) || staged.changes != named.changes) {
            fputs("xdg-open: export published but synchronization or verification failed\n", stderr);
            return DocumentError;
        }
        std::string command = "xdg-open";
        if (options.folder) command += " --show-in-folder";
        if (options.export_base) command += " --base-directory=" + quoted(project.path());
        command += documents.front().position.line ? " --positions0-from=" : " --files0-from=";
        command += quoted(target);
        fprintf(stderr, "xdg-open: exported %zu records; retry with:\n%s\n", documents.size(), command.c_str());
        return 0;
    }

    int from_review(std::vector<OpenDocument> &reviewed, const std::map<std::string, Handler> &handlers) {
        // MIME prompts can interleave records from the same input. Traverse
        // the original sequence and keep each approved hit's own guards.
        for (auto &doc : reviewed) {
            if (!doc.selected && !handlers.at(doc.mime).selected) continue;
            doc.check_access = true;
            documents.push_back(std::move(doc));
        }
        if (!documents.empty() && !stage()) { perror("xdg-open: export destination"); return DocumentError; }
        return publish();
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
            doc.grep = options.grep.get();
            doc.grep_index = i;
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
