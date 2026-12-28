#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include "DocumentLaunch.hpp"
#include <algorithm>
#include <charconv>
#include <optional>
#include <sys/stat.h>

namespace SzpontDesktop {

class PinnedDocuments {
public:
    struct Entry {
        std::string label;
        DocumentLaunch::File file;
        bool folder{};
        off_t size{}; // Live inspection only; pins persist identity, not content.

        bool same_location(const Entry &other) const {
            return file.path == other.file.path && DocumentLaunch::same_object(file.parent, other.file.parent);
        }
        bool replaced_by(const Entry &other) const {
            return !folder && !other.folder && same_location(other) &&
                   !DocumentLaunch::same_object(file.version, other.file.version);
        }

        // Edits to an existing document and changes to directory contents
        // are allowed. Dispatch always carries newly sampled change counters.
        bool matches(const Entry &other) const {
            return folder == other.folder && same_location(other) &&
                   DocumentLaunch::same_object(file.version, other.file.version);
        }
        bool same_revision(const Entry &other) const {
            return matches(other) && file.version.changes == other.file.version.changes && size == other.size;
        }
        bool same_position(const Entry &other) const {
            return file.line == other.file.line && file.column == other.file.column && file.encoding == other.file.encoding &&
                   (!file.line || file.version.changes == other.file.version.changes);
        }
        bool operator==(const Entry &other) const { return label == other.label && matches(other) && same_position(other); }
    };
    using List = std::vector<Entry>;
    using Save = SzpontUI::ProfileSave;
    static constexpr size_t limit = 64;
    List entries;

    static bool valid_position(bool folder, size_t line, size_t column, std::string_view encoding) {
        if (!line) return !column && encoding.empty();
        return !folder && line <= INT64_MAX && column && column <= INT64_MAX &&
               (encoding.empty() || DocumentLaunch::position_encoding(encoding));
    }

    static bool valid_label(const std::string &s) {
        return text(s) && s.find_first_not_of(' ') != s.npos;
    }

    static std::optional<Entry> inspect(const std::string &path) {
        if (!valid_path(path)) return {};
        auto slash = path.rfind('/');
        auto parent = path.substr(0, slash ? slash : 1);
        Entry e{path.substr(slash + 1), {path}};
        struct stat st{};
        char resolved[PATH_MAX];
        file_version_t after{};
        if (szpont_lversion(parent.c_str(), &e.file.parent) || szpont_lversion(path.c_str(), &e.file.version) ||
            !realpath(path.c_str(), resolved) || path != resolved || lstat(path.c_str(), &st) ||
            (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))) return {};
        e.folder = S_ISDIR(st.st_mode);
        e.size = st.st_size;
        if (access(path.c_str(), e.folder ? R_OK | X_OK : R_OK) ||
            szpont_lversion(path.c_str(), &after) || !DocumentLaunch::same_object(after, e.file.version) ||
            after.changes != e.file.version.changes || szpont_lversion(parent.c_str(), &after) ||
            !DocumentLaunch::same_object(after, e.file.parent)) return {};
        e.file.parent = after;
        return e;
    }

    // Append to the locked snapshot, including concurrent relabels and moves.
    // A path already added by another writer keeps that writer's position and label.
    Save transact(std::optional<List> replacement, const List &add,
                  const SzpontUI::BeforePublish &before = {}, bool *full = nullptr) {
        using namespace SzpontUI;
        if (!replacement) entries.clear();
        if (!attached()) return Save::Failed;
        auto name = "launcher-pins-" + std::to_string(uid_);
        if (!replacement && add.empty()) {
            ProfileRead state;
            auto list = ProfileIO::read_profile<List>(name, {}, load, &state);
            if (state != ProfileRead::Loaded && state != ProfileRead::Missing) return Save::Failed;
            entries = std::move(list);
            return Save::Saved;
        }
        std::string error, data;
        return ProfileIO::update_profile(name, entries, load, [&](const List &current) {
            if (!add.empty()) {
                entries = current;
                replacement = current;
                for (const auto &item : add) {
                    auto old = std::find_if(replacement->begin(), replacement->end(), [&](const Entry &e) {
                        return e.file.path == item.file.path;
                    });
                    if (old == replacement->end()) replacement->push_back(item);
                    else if (!old->matches(item)) return Save::Conflict;
                }
            } else if (entries != current) {
                entries = current;
                return Save::Conflict;
            }
            if (replacement->size() > limit) {
                if (full) *full = true;
                return Save::Failed;
            }
            if (!attached()) return Save::Failed;
            bool positioned = std::any_of(replacement->begin(), replacement->end(), [](const auto &e) { return e.file.line; });
            data = positioned ? "pins-v2\n" : "pins-v1\n";
            for (const auto &e : *replacement) {
                if (!valid_label(e.label) || !valid_position(e.folder, e.file.line, e.file.column, e.file.encoding)) return Save::Failed;
                if (std::none_of(current.begin(), current.end(), [&](const Entry &old) { return old.matches(e); })) {
                    auto now = inspect(e.file.path);
                    if (!now || !now->matches(e)) return Save::Conflict;
                }
                data += e.folder ? "d\t" : "f\t";
                for (auto v : {e.file.version, e.file.parent})
                    for (auto n : {v.filesystem, v.inode, v.generation}) data += std::to_string(n) + '\t';
                if (positioned) data += std::to_string(e.file.line) + '\t' + std::to_string(e.file.column) + '\t' +
                    std::to_string(e.file.line ? e.file.version.changes : 0) + '\t' + e.file.encoding + '\t';
                data += e.label + '\t' + e.file.path + '\n';
            }
            return Save::Saved;
        }, [&](FILE *out) { return fwrite(data.data(), 1, data.size(), out) == data.size(); }, error, before);
    }

    static bool valid_base(const std::string &path) { return path == "/" || valid_path(path); }

private:
    uid_t uid_ = geteuid();
    std::string directory_ = SzpontUI::ProfileIO::profile_directory();

    bool attached() const {
        const char *home = getenv("HOME"), *system = getenv("SZPONT_SYSTEM_ONLY");
        if ((system && std::string_view(system) == "1") || uid_ != geteuid() || !home || *home != '/' ||
            directory_ != SzpontUI::ProfileIO::profile_directory() || directory_.find(std::string(home) + '/') != 0 ||
            (directory_ + '/').find("/../") != directory_.npos) return false;
        size_t start = std::string_view(home).size();
        for (size_t end = start;; end = directory_.find('/', end + 1)) {
            struct stat st{};
            if (lstat(directory_.substr(0, end).c_str(), &st)) return end != start && errno == ENOENT;
            if (!S_ISDIR(st.st_mode) || st.st_uid != uid_) return false;
            if (end == directory_.npos) return true;
        }
    }
    static bool text(const std::string &s) {
        return !s.empty() && s.size() < 256 && SzpontUI::Utf8::valid(s) &&
               std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127; });
    }
    static bool valid_path(const std::string &s) {
        return text(s) && s.front() == '/' && s.back() != '/' && s.find("//") == s.npos &&
               (s + '/').find("/../") == s.npos && (s + '/').find("/./") == s.npos;
    }
    static bool load(int fd, List &out) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
            (st.st_mode & 0077) || st.st_size < 8 || st.st_size > 65536) return false;
        std::string data(st.st_size, '\0');
        for (size_t pos = 0; pos < data.size();) {
            auto count = read(fd, data.data() + pos, data.size() - pos);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return false;
            pos += count;
        }
        bool positioned = !data.compare(0, 8, "pins-v2\n");
        if (!positioned && data.compare(0, 8, "pins-v1\n")) return false;
        std::string_view rest(data);
        rest.remove_prefix(8);
        while (!rest.empty()) {
            auto end = rest.find('\n');
            if (end == rest.npos || end < 2 || out.size() >= limit) return false;
            auto row = rest.substr(0, end);
            rest.remove_prefix(end + 1);
            Entry e;
            e.folder = row[0] == 'd';
            if ((!e.folder && row[0] != 'f') || row[1] != '\t') return false;
            row.remove_prefix(2);
            for (auto v : {&e.file.version, &e.file.parent}) {
                for (auto n : {&v->filesystem, &v->inode, &v->generation}) {
                    auto [p, ec] = std::from_chars(row.data(), row.data() + row.size(), *n);
                    if (ec != std::errc{} || p == row.data() + row.size() || *p != '\t') return false;
                    row.remove_prefix(p - row.data() + 1);
                }
                if (!v->filesystem) return false;
            }
            if (positioned) {
                for (auto n : {&e.file.line, &e.file.column, &e.file.version.changes}) {
                    auto [p, ec] = std::from_chars(row.data(), row.data() + row.size(), *n);
                    if (ec != std::errc{} || p == row.data() + row.size() || *p != '\t') return false;
                    row.remove_prefix(p - row.data() + 1);
                }
                auto end = row.find('\t');
                if (end == row.npos) return false;
                e.file.encoding = row.substr(0, end);
                row.remove_prefix(end + 1);
                if (!valid_position(e.folder, e.file.line, e.file.column, e.file.encoding) ||
                    (!e.file.line && e.file.version.changes)) return false;
                e.file.versioned_position = e.file.line != 0;
            }
            auto tab = row.find('\t');
            if (tab == row.npos) return false;
            e.label = row.substr(0, tab);
            e.file.path = row.substr(tab + 1);
            if (!valid_label(e.label) || !valid_path(e.file.path) ||
                std::any_of(out.begin(), out.end(), [&](const Entry &old) { return old.file.path == e.file.path; })) return false;
            out.push_back(std::move(e));
        }
        return true;
    }
};

} // namespace SzpontDesktop
