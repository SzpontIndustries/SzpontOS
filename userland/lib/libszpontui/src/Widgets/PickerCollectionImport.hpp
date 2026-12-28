#pragma once

// A files0 list supplies names only. Approvals always come from this account's
// filesystem, and the worker reads the same list again under the catalogue lock.
struct PickerCollectionImport {
    std::string source, base, from, to;
    file_version_t version{};

    bool current() const {
        return version.filesystem && !CollectionRelocation::directories(parent_dir(source)) &&
               PickerJournal::matches(source, version);
    }

    struct Record { std::string original, resolved; };

    bool load(std::vector<Record> &paths, std::string &error) {
        using Move = CollectionRelocation;
        error = picker_text("Enter an absolute list filename and valid absolute folders.");
        if (!Move::safe(source) || source == "/" || (!base.empty() && !Move::safe(base)) ||
            ((!from.empty() || !to.empty()) && (!Move::safe(from) || !Move::safe(to) || from == to))) return false;

        error = picker_text("Cannot read list. Choose a regular file without symbolic links.");
        PickerIdentity named;
        if (Move::directories(parent_dir(source)) || named.read(source, -1, false) || !S_ISREG(named.type)) return false;
        PickerCollectionJournal::Stage file{open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
        if (file.fd < 0) return false;
        struct stat st{};
        file_version_t held{};
        if (fstat(file.fd, &st) || !S_ISREG(st.st_mode) || fversion(file.fd, &held) || !held.filesystem) return false;
        error = picker_text("List changed. Go back and preview again.");
        if (!picker_revision(named.object, held) || (version.filesystem && !picker_revision(version, held))) return false;
        version = held;

        constexpr size_t limit = FilePicker::collection_limit * 256;
        error = picker_text("Empty or oversized list. Limit: ") + std::to_string(FilePicker::collection_limit) + picker_text(" paths.");
        if (st.st_size <= 0 || uint64_t(st.st_size) > limit) return false;
        std::string record;
        size_t total = 0;
        char buffer[4096];
        for (;;) {
            auto n = read(file.fd, buffer, sizeof(buffer));
            if (n < 0 && errno == EINTR) continue;
            error = picker_text("Incomplete list or read error. Every path must end with NUL.");
            if (n < 0 || total + size_t(n) > size_t(st.st_size)) return false;
            if (!n) break;
            total += n;
            for (ssize_t i = 0; i < n; ++i) {
                if (buffer[i]) {
                    if (record.size() == 255) {
                        error = picker_text("List record exceeds 255 bytes.");
                        return false;
                    }
                    record += buffer[i];
                    continue;
                }
                if (paths.size() == FilePicker::collection_limit) {
                    error = picker_text("Too many records in the list.");
                    return false;
                }
                error = picker_text("Invalid or oversized path at record ") + std::to_string(paths.size() + 1);
                if (record.empty()) return false;
                auto path = record.front() == '/' ? record : join_path(base.empty() ? parent_dir(source) : base, record);
                record.clear();
                if (!Move::safe(path) || path == "/") return false;
                auto original = path;
                if (!from.empty() && Move::below(path, from)) {
                    path = join_path(to, path.substr(from.size() + (from != "/")));
                    if (!Move::safe(path)) return false;
                }
                paths.push_back({std::move(original), std::move(path)});
            }
        }
        if (total != size_t(st.st_size) || !record.empty() || paths.empty()) return false;
        error = picker_text("List changed. Preview again.");
        if (fversion(file.fd, &held) || !picker_revision(version, held) || !file.finish() || !current()) return false;
        error.clear();
        return true;
    }

    template<class Reader>
    static int inspect(const std::string &path, DocumentVersion &now, Reader read_version) {
        auto epoch = szpont_tree_epoch();
        if (int rc = CollectionRelocation::directories(parent_dir(path))) return rc;
        if (int rc = read_version(path, now, false)) return rc;
        return epoch == szpont_tree_epoch() ? 0 : EAGAIN;
    }
};
