#pragma once

// A retry can span several previously approved destinations. Pin each once,
// including a failed first lookup. Keep strict roots distinct from the plan.
inline const OpenCollectionRoot *OpenCollectionReport::retry_root(size_t i) {
    const auto &item = items[i];
    const std::string &destination = item.mapped.empty() ? base : item.mapped;
    auto [it, fresh] = roots.try_emplace(relocate ? std::string(relocate) : item.mapped);
    auto &root = it->second;
    if (fresh && !root.prepare(destination.c_str(), !item.mapped.empty())) {
        perror("xdg-open: collection base unavailable");
        return nullptr;
    }
    if (!root.version().filesystem || !root.current()) return nullptr;
    identity = root.version();
    return &root;
}

// A directory rename changes the absolute spelling, not the document,
// its immediate parent or the held collection identity.
inline const char *OpenCollectionReport::conflict(const Item &item, const file_version_t &root,
                                           const file_version_t &parent, const file_version_t &file) {
    if (!item.file.filesystem || !item.parent.filesystem || !item.base.filesystem) return "unverified";
    if (file.filesystem != item.file.filesystem) return "different-volume";
    if (!DocumentLaunch::same_object(item.file, file)) return "different-document";
    if (item.file.changes != file.changes) return "content-changed";
    if (!DocumentLaunch::same_object(item.base, root)) return "different-base";
    if (!DocumentLaunch::same_object(item.parent, parent)) return "different-parent";
    return nullptr;
}

inline int OpenCollectionReport::preview(const std::vector<std::string> &args) const {
    const auto &root = roots.at(relocate);
    printf("relocation/1\tbase=%s\tproposed=%s", escaped(base).c_str(), escaped(root.path()).c_str());
    show_version("destination", root.version());
    putchar('\n');
    for (size_t i = 0; i < items.size(); ++i) {
        const auto &item = items[i];
        printf("%zu\t%s\t%s", i + 1, labels[item.reason], escaped(args[i]).c_str());
        show_position(item);
        if (!item.path.empty()) printf("\tfrom=%s", escaped(item.path).c_str());
        if (historical(item)) { puts("\tunchanged-history"); continue; }
        if (item.uncertain) printf("\trequires=--retry-unknown");
        std::string path;
        file_version_t parent{}, file{};
        if (!root.snapshot(args[i], path, parent, file)) {
            int error = errno;
            printf("\t%s\n", error == ELOOP ? "symlink-rejected" : error == EINVAL ? "invalid-record" :
                   labels[issue(error, Changed)]);
            continue;
        }
        printf("\tto=%s", escaped(path).c_str());
        if (DocumentLaunch::same_object(report_file, file)) printf("\treport-rejected");
        else if (!item.position.matches(file)) printf("\tstale-position:review-new-list");
        else if (const char *why = conflict(item, root.version(), parent, file))
            printf("\t%s\trequires=--index=%zu --accept-changed", why, i + 1);
        else printf("\t%s", path == item.path ? "same-document" : "moved");
        show_version("previous", item.file);
        show_version("candidate", file);
        putchar('\n');
    }
    if (fflush(stdout) || ferror(stdout)) return DocumentError;
    if (!root.current() || !attached()) {
        fputs("xdg-open: report or destination changed; discard this preview\n", stderr);
        return Conflict;
    }
    return 0;
}

inline bool OpenCollectionReport::capture_mapped(size_t i, const OpenCollectionRoot &root, const Document &doc,
                                          bool ready, int error) {
    auto &item = items[i];
    if (!ready || !root.current() || !doc.current()) {
        mark(i, !ready ? issue(error, Recognition) : Changed);
        return false;
    }
    const char *why = conflict(item, root.version(), doc.directory, doc.version);
    if (!why && !relocate && item.path != doc.path) why = "path-changed";
    if (why && !(accept && indices.count(i + 1))) {
        mark(i, Changed);
        fprintf(stderr, "xdg-open: record %zu: %s; review before --index=%zu --accept-changed\n", i + 1, why, i + 1);
        return false;
    }
    item.path = doc.path;
    item.base = root.version();
    item.parent = doc.directory;
    item.file = doc.version;
    if (relocate) {
        item.mapped = root.path();
        item.remapped = true;
    }
    mark(i, Unsent);
    return true;
}
