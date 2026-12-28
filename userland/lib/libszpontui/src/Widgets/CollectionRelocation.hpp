#pragma once

// A proposal is indexed like the working list. No entry is replaced until the
// worker has checked the selected revisions a second time.
struct CollectionRelocation {
    struct Proposal {
        std::string path;
        const char *label{};
        std::optional<DocumentVersion> version;
        bool selected{};
    };
    std::string source, destination;
    PickerIdentity folder;
    std::vector<Proposal> rows;

    static bool safe(const std::string &path) {
        if (!PickerCollections::valid_path(path) || path.front() != '/') return false;
        if (path == "/") return true;
        for (size_t start = 1;;) {
            auto end = path.find('/', start);
            auto part = std::string_view(path).substr(start, end - start);
            if (part.empty() || part == "." || part == ".." || part.size() >= 128) return false;
            if (end == path.npos) return true;
            start = end + 1;
        }
    }

    static bool below(const std::string &path, const std::string &base) {
        return path.size() > base.size() && !path.compare(0, base.size(), base) &&
               (base == "/" || path[base.size()] == '/');
    }

    // Reject link traversal even in intermediate components. Check the tree
    // epoch around each lookup so a concurrent rename cannot splice paths.
    static int directories(const std::string &path) {
        for (size_t start = 1;;) {
            auto end = path.find('/', start);
            PickerIdentity dir;
            if (int error = dir.read(path.substr(0, end), -1, false)) return error;
            if (!S_ISDIR(dir.type)) return ENOTDIR;
            if (end == path.npos) return 0;
            start = end + 1;
        }
    }

    template<class ReadDocument, class Cancelled>
    int scan(PickerCollections::Documents &docs, const std::vector<CollectionIssue> &issues,
             const std::optional<FilePicker::Filter> &filter, ReadDocument read_document, Cancelled cancelled) {
        if (!safe(source) || !safe(destination) || source == destination) return EINVAL;
        bool applying = !rows.empty();
        if (!applying) rows.resize(docs.size());
        std::set<std::string> occupied;
        for (const auto &doc : docs) occupied.insert(doc.path);
        for (size_t i = 0; i < docs.size(); ++i) {
            if (cancelled()) return ECANCELED;
            auto &row = rows[i];
            auto &doc = docs[i];
            if (applying && !row.selected) continue;
            if (!issues[i].reason || !below(doc.path, source) ||
                (filter && !filter->matches_extension(picker_key(doc.path.substr(doc.path.rfind('/') + 1))))) {
                if (applying) return EAGAIN;
                continue;
            }
            if (!applying) {
                row.label = picker_text("Ambiguous");
                if (!safe(doc.path)) continue;
                auto relative = doc.path.substr(source == "/" ? 1 : source.size() + 1);
                row.path = join_path(destination, relative);
                if (!safe(row.path) || occupied.count(row.path)) continue;
            }
            auto epoch = szpont_tree_epoch();
            PickerIdentity base;
            DocumentVersion current;
            int error = directories(parent_dir(row.path));
            if (!error && (base.read(destination, -1, false) || !(base == folder))) return EAGAIN;
            if (!error) error = read_document(row.path, current, false);
            if (epoch != szpont_tree_epoch()) return EAGAIN;
            if (error || current.file.link.inode || current.parent.link.inode || current.file.multiple) {
                if (applying) return EAGAIN;
                if (error == ENOENT || error == ENOTDIR) row.label = picker_text("Missing");
                else if (error == EACCES || error == EPERM) row.label = picker_text("Unreadable");
                continue;
            }
            if (applying) {
                if (!row.version || !row.version->same_parent(current) ||
                    !row.version->file.same_revision(current.file)) return EAGAIN;
                if (!doc.approved.file.same_revision(current.file)) doc.positions.clear();
                doc.path = row.path;
                doc.approved = current;
            } else {
                row.version = current;
                row.selected = doc.approved.same_parent(current) && doc.approved.file.same_revision(current.file);
                row.label = row.selected ? picker_text("Match") : !(doc.approved.file == current.file) ? picker_text("Replaced") :
                            !doc.approved.same_parent(current) ? picker_text("Folder changed") : picker_text("Changed");
            }
        }
        return 0;
    }
};
