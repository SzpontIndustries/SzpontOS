#pragma once

#include "SavedDocumentSearches.hpp"

namespace SzpontDesktop {

class SearchTransfer {
    using Searches = SavedDocumentSearches;
    using Entry = Searches::Entry;
    using Save = Searches::Save;
    static constexpr size_t max_bytes = 40960;
    static constexpr std::string_view magic = "SzpontSearches/1\t";

    // Check the whole payload, including row boundaries, before offering any entries.
    static uint64_t checksum(std::string_view bytes) {
        uint64_t hash = 14695981039346656037ULL;
        for (unsigned char byte : bytes) hash = (hash ^ byte) * 1099511628211ULL;
        return hash;
    }

    struct Folder {
        std::string path;
        file_version_t version;
    };
    std::vector<Folder> folders_;
    DocumentSearch::AccountRoots roots_;

    std::string identifier(const Entry &e) const {
        if (e.location.empty()) return "ALL";
        if (e.scope != DocumentScope::Bookmarks)
            for (const auto &[id, path] : roots_.named)
                if (path == e.location) return id;
        // A bookmark label is only a hint, never an authority to open a path.
        return "other:" + e.location.substr(e.location.rfind('/') + 1);
    }

public:
    struct Row {
        Entry entry;
        std::string source;
        bool selected;
        bool missing() const { return source != "ALL" && entry.location.empty(); }
    };
    std::vector<Row> rows;
    bool importing{};
    file_version_t preview{};

    bool conflict(size_t i, const Searches::List &catalog) const {
        const auto &name = rows[i].entry.name;
        if (Searches::duplicate(catalog, name)) return true;
        auto key = search_key(name);
        for (size_t n = 0; n < rows.size(); ++n)
            if (i != n && rows[n].selected && search_key(rows[n].entry.name) == key) return true;
        return false;
    }

    std::vector<std::string> choices(const Row &row) const {
        std::vector<std::string> paths;
        for (const auto &folder : folders_)
            if (roots_.includes(row.entry.scope, folder.path)) paths.push_back(folder.path);
        return paths;
    }

    void map(Row &row, const std::string &path) const {
        for (const auto &folder : folders_) {
            if (folder.path != path || !roots_.includes(row.entry.scope, path)) continue;
            row.entry.location = path;
            row.entry.directory = folder.version;
            return;
        }
    }

    bool prepare_export(const Searches::List &catalog, int selected) {
        roots_ = DocumentSearch::account_roots();
        for (const auto &e : catalog) rows.push_back({e, identifier(e), int(rows.size()) == selected});
        return !rows.empty();
    }

    std::string encode() const {
        std::string body;
        for (const auto &row : rows) {
            if (!row.selected) continue;
            const auto &e = row.entry;
            body += std::to_string(unsigned(e.scope)) + '\t' + std::to_string(unsigned(e.kind)) + '\t';
            for (const auto *field : {&row.source, &e.name, &e.query, &e.minimum, &e.maximum, &e.from})
                body += *field + '\t';
            body += e.to + '\n';
        }
        if (body.empty()) return {};
        auto bytes = std::string(magic) + std::to_string(checksum(body)) + '\n' + body;
        if (bytes.size() > max_bytes) return {};
        return bytes;
    }

    Save write_file(const std::string &path) const {
        if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX || path.back() == '/') return Save::Failed;
        auto bytes = encode();
        if (bytes.empty()) return Save::Failed;
        auto temp = path.substr(0, path.rfind('/') + 1) + ".searches-XXXXXX";
        int fd = mkstemp(temp.data());
        if (fd < 0) return Save::Failed;
        size_t pos = 0;
        while (pos < bytes.size()) {
            auto n = write(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            pos += n;
        }
        file_version_t staged{};
        bool ok = !fversion(fd, &staged) && pos == bytes.size() && !fsync(fd);
        if (close(fd)) ok = false;
        if (ok && !szpont_publish_file(temp.c_str(), path.c_str(), RENAME_NOREPLACE, &staged, nullptr))
            return SzpontUI::sync_parent_directory(path) ? Save::Saved : Save::PublishedUnsynced;
        if (staged.filesystem) szpont_publish_file(temp.c_str(), nullptr, 0, &staged, nullptr);
        return Save::Failed;
    }

    bool read_file(const std::string &path, file_version_t version) {
        if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX) return false;
        int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return false;
        struct stat st{};
        file_version_t before{}, after{};
        std::string bytes;
        bool ok = !fversion(fd, &before) && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
                  st.st_size > 0 && size_t(st.st_size) <= max_bytes;
        if (ok) {
            bytes.resize(st.st_size);
            ok = SearchProfileJournal::read_bytes(fd, bytes.data(), bytes.size()) && !fversion(fd, &after) &&
                 SearchProfileJournal::same(before, after);
        }
        if (close(fd) || !ok) return false;
        return decode(bytes, version);
    }

    bool decode(std::string_view data, file_version_t version = {}) {
        if (data.size() > max_bytes) return false;
        folders_.clear();
        auto end = data.find('\n');
        if (end == data.npos || data.substr(0, end) != std::string(magic) + std::to_string(checksum(data.substr(end + 1))))
            return false;
        data.remove_prefix(end + 1);
        roots_ = DocumentSearch::account_roots();
        auto paths = roots_.standard;
        paths.insert(roots_.bookmarks.begin(), roots_.bookmarks.end());
        for (const auto &p : paths) {
            Entry candidate;
            candidate.location = p;
            if (!szpont_lversion(p.c_str(), &candidate.directory) && candidate.location_current())
                folders_.push_back({p, candidate.directory});
        }
        std::vector<Row> parsed;
        while (!data.empty()) {
            end = data.find('\n');
            if (end == data.npos || parsed.size() >= Searches::limit) return false;
            auto line = data.substr(0, end);
            data.remove_prefix(end + 1);
            if (line.size() < 4 || line[1] != '\t' || line[3] != '\t' ||
                unsigned(line[0] - '0') > unsigned(DocumentScope::Bookmarks) ||
                unsigned(line[2] - '0') > unsigned(DocumentKind::Content)) return false;
            Row row{{}, {}, true};
            auto &e = row.entry;
            e.scope = DocumentScope(line[0] - '0');
            e.kind = DocumentKind(line[2] - '0');
            line.remove_prefix(4);
            for (auto *field : {&row.source, &e.name, &e.query, &e.minimum, &e.maximum, &e.from}) {
                auto tab = line.find('\t');
                if (tab == line.npos) return false;
                *field = line.substr(0, tab);
                line.remove_prefix(tab + 1);
            }
            e.to = line;
            if (!e.valid()) return false;
            if (row.source.compare(0, 6, "other:") == 0) {
                if (row.source.size() <= 6 || row.source.size() > 261 || !SzpontUI::Utf8::valid(row.source) ||
                    std::any_of(row.source.begin(), row.source.end(), [](unsigned char c) {
                        return c < 32 || c == 127 || c == '/';
                    })) return false;
            } else if (row.source != "ALL") {
                auto it = roots_.named.find(row.source);
                if (it == roots_.named.end() || e.scope == DocumentScope::Bookmarks) return false;
                map(row, it->second);
            }
            parsed.push_back(std::move(row));
        }
        if (parsed.empty()) return false;
        importing = true;
        preview = version;
        rows = std::move(parsed);
        return true;
    }
};

} // namespace SzpontDesktop
