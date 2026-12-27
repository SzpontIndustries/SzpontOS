#pragma once

#include "DocumentSearch.hpp"
#include <SzpontUI/Core/Utf8.hpp>
#include <charconv>

namespace SzpontDesktop {

class SavedDocumentSearches {
public:
    struct Entry {
        std::string name, query;
        DocumentScope scope{};
        DocumentKind kind{};
        std::string location;
        file_version_t directory{};
        // Preserve units and calendar expressions, not resolved timestamps.
        std::string minimum, maximum, from, to;
        unsigned long revision{};

        const char *parse_ranges(DocumentFilters &filters) const;
        bool location_current() const {
            if (location.empty()) return true;
            char resolved[PATH_MAX];
            struct stat st{};
            file_version_t now{};
            return realpath(location.c_str(), resolved) && location == resolved &&
                   !lstat(location.c_str(), &st) && S_ISDIR(st.st_mode) &&
                   !access(location.c_str(), R_OK | X_OK) && !szpont_lversion(location.c_str(), &now) &&
                   DocumentLaunch::same_object(directory, now);
        }
        bool valid() const {
            DocumentFilters filters{scope, kind, location};
            if (!text(name, 96) || search_key(name).empty() || !text(query, 512) ||
                !text(minimum, 32) || !text(maximum, 32) || !text(from, 32) || !text(to, 32) ||
                parse_ranges(filters) || (search_key(query).empty() &&
                (kind == DocumentKind::Content || !filters.has_range()))) return false;
            if (location.empty()) return !directory.filesystem && !directory.inode && !directory.generation;
            return directory.filesystem && text(location, 255) && location.front() == '/' &&
                   location.back() != '/' && location.find("/.") == location.npos &&
                   location.find("//") == location.npos && (location + '/').find("/Trash/") == location.npos;
        }
    };

    enum class Edit { Create, Update, Rename, Remove };
    using Save = SzpontUI::ProfileSave;
    using List = std::vector<Entry>;
    const List &entries() const { return entries_; }
    bool temporary() const { return temporary_; }

    bool refresh() {
        if (temporary_) return true;
        entries_.clear();
        if (!attached()) return false;
        SzpontUI::ProfileRead status;
        entries_ = SzpontUI::ProfileIO::read_profile<List>(profile_, {}, load, &status);
        return status == SzpontUI::ProfileRead::Loaded || status == SzpontUI::ProfileRead::Missing;
    }

    Save edit(Edit action, int index, Entry value) {
        if ((action == Edit::Rename || action == Edit::Remove) &&
            (index < 0 || size_t(index) >= entries_.size())) return Save::Conflict;
        List next;
        auto prepare = [&](List &current) {
            // Replay just this operation against the locked snapshot. A fresh
            // token also distinguishes a deleted and recreated name.
            if (action != Edit::Create) {
                // Updates carry the revision restored into the editor, independent
                // of list refreshes or selection changes while editing.
                const auto &base = action == Edit::Update ? value : entries_[index];
                auto found = std::find_if(current.begin(), current.end(), [&](const Entry &e) {
                    return e.name == base.name && e.revision == base.revision;
                });
                if (found == current.end()) return Save::Conflict;
                if (action == Edit::Rename) {
                    auto name = std::move(value.name);
                    value = *found;
                    value.name = std::move(name);
                }
                current.erase(found);
            }
            if (action != Edit::Remove) {
                if (current.size() >= limit || !value.valid()) return Save::Failed;
                if (action != Edit::Rename && !value.location_current()) return Save::Failed;
                if (duplicate(current, value.name)) return Save::Conflict;
                if (getentropy(&value.revision, sizeof(value.revision)) || !value.revision) return Save::Failed;
                current.push_back(std::move(value));
            }
            next = std::move(current);
            return Save::Saved;
        };
        if (temporary_) {
            auto copy = entries_;
            auto result = prepare(copy);
            if (result == Save::Saved) entries_ = std::move(next);
            return result;
        }
        if (!attached()) return Save::Failed;
        std::string error;
        return SzpontUI::ProfileIO::update_profile(profile_, entries_, load, prepare, [&](FILE *out) {
            if (fprintf(out, "v1\n") < 0) return false;
            for (const auto &e : next) {
                if (fprintf(out, "%lu\t%u\t%u\t%lu\t%lu\t%lu\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n",
                            e.revision, unsigned(e.scope), unsigned(e.kind), e.directory.filesystem,
                            e.directory.inode, e.directory.generation, e.name.c_str(), e.query.c_str(),
                            e.location.c_str(), e.minimum.c_str(), e.maximum.c_str(), e.from.c_str(),
                            e.to.c_str()) < 0) return false;
            }
            return true;
        }, error, [&](const std::string &path, int) {
            return attached() && path == directory_ + '/' + profile_ + ".conf" &&
                   ((action != Edit::Update && action != Edit::Create) || next.back().location_current());
        });
    }

private:
    static constexpr size_t limit = 32;
    List entries_;
    const uid_t uid_ = geteuid();
    const std::string profile_ = "launcher-searches-" + std::to_string(uid_);
    const std::string directory_ = SzpontUI::ProfileIO::profile_directory();
    const bool temporary_ = getenv("SZPONT_SYSTEM_ONLY") && std::string_view(getenv("SZPONT_SYSTEM_ONLY")) == "1";

    bool attached() const {
        const char *home = getenv("HOME");
        if (geteuid() != uid_ || !home || *home != '/' || directory_.find(std::string(home) + '/') != 0 ||
            directory_.find("/../") != directory_.npos || directory_ != SzpontUI::ProfileIO::profile_directory())
            return false;
        for (size_t end = std::string_view(home).size();; end = directory_.find('/', end + 1)) {
            struct stat st{};
            if (lstat(directory_.substr(0, end).c_str(), &st)) return errno == ENOENT && end != std::string_view(home).size();
            if (!S_ISDIR(st.st_mode) || st.st_uid != uid_) return false;
            if (end == directory_.npos) return true;
        }
    }

    static bool text(const std::string &s, size_t max) {
        return s.size() <= max && SzpontUI::Utf8::valid(s) &&
               std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127; });
    }
    static bool duplicate(const List &list, const std::string &name) {
        auto key = search_key(name);
        return std::any_of(list.begin(), list.end(), [&](const Entry &e) { return search_key(e.name) == key; });
    }

    static bool load(int fd, List &list) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
            (st.st_mode & 0077) || st.st_size < 3 || st.st_size > 40960) return false;
        std::string data(st.st_size, '\0');
        for (size_t pos = 0; pos < data.size();) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        if (data.compare(0, 3, "v1\n")) return false;
        std::string_view rest(data.data() + 3, data.size() - 3);
        while (!rest.empty()) {
            auto end = rest.find('\n');
            if (list.size() == limit || end == rest.npos) return false;
            auto row = rest.substr(0, end);
            rest.remove_prefix(end + 1);
            auto number = [&](auto &out) {
                auto [p, ec] = std::from_chars(row.data(), row.data() + row.size(), out);
                if (ec != std::errc{} || p == row.data() + row.size() || *p != '\t') return false;
                row.remove_prefix(p - row.data() + 1);
                return true;
            };
            Entry e;
            unsigned scope, kind;
            if (!number(e.revision) || !e.revision || !number(scope) || scope > unsigned(DocumentScope::Bookmarks) ||
                !number(kind) || kind > unsigned(DocumentKind::Content) || !number(e.directory.filesystem) ||
                !number(e.directory.inode) || !number(e.directory.generation)) return false;
            e.scope = DocumentScope(scope);
            e.kind = DocumentKind(kind);
            for (auto *part : {&e.name, &e.query, &e.location, &e.minimum, &e.maximum, &e.from}) {
                auto tab = row.find('\t');
                if (tab == row.npos) return false;
                *part = row.substr(0, tab);
                row.remove_prefix(tab + 1);
            }
            e.to = row;
            if (!e.valid() || duplicate(list, e.name)) return false;
            list.push_back(std::move(e));
        }
        return true;
    }
};

} // namespace SzpontDesktop
