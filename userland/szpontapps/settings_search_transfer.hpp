#pragma once

#include <SearchTransfer.hpp>
#include <SzpontSession/SettingsJournal.hpp>

namespace SettingsTransfer::Launcher {
using Catalog = SzpontDesktop::SavedDocumentSearches;
using Transfer = SzpontDesktop::SearchTransfer;
using File = SzpontSession::FileSnapshot;
inline constexpr std::string_view header = "SzpontLauncher/1\n";
inline constexpr size_t limit = 40960 + 64;

// An empty catalog is meaningful in a restore point. Absence never clears it.
struct Section {
    std::string scope;
    std::optional<std::string> catalog;
    explicit operator bool() const { return catalog || !scope.empty(); }
};

inline bool valid_scope(std::string_view value) {
    return value == "both" || value == "standard" || value == "bookmarks";
}

inline std::string encode(const Section &section) {
    std::string body = section.scope + '\n' + (section.catalog ? "1" : "0");
    if (section.catalog) body += *section.catalog;
    uint32_t size = body.size();
    uint64_t hash = settings_hash(body.data(), body.size());
    std::string bytes(header);
    bytes.append(reinterpret_cast<const char *>(&size), sizeof(size));
    bytes.append(reinterpret_cast<const char *>(&hash), sizeof(hash));
    return bytes + body;
}

inline bool consume(std::string_view &tail, Section &section) {
    if (tail.substr(0, header.size()) != header) return true;
    tail.remove_prefix(header.size());
    uint32_t size;
    uint64_t hash;
    if (tail.size() < sizeof(size) + sizeof(hash)) return false;
    memcpy(&size, tail.data(), sizeof(size));
    memcpy(&hash, tail.data() + sizeof(size), sizeof(hash));
    tail.remove_prefix(sizeof(size) + sizeof(hash));
    if (size > tail.size() || size > 40960 + 11 || settings_hash(tail.data(), size) != hash) return false;
    auto body = tail.substr(0, size);
    tail.remove_prefix(size);
    auto pos = body.find('\n');
    if (pos == body.npos || pos + 1 >= body.size()) return false;
    section.scope = body.substr(0, pos);
    if (pos && !valid_scope(section.scope)) return false;
    body.remove_prefix(pos + 1);
    if (body == "0") return pos != 0;
    if (body.front() != '1') return false;
    body.remove_prefix(1);
    if (!body.empty() && !Transfer{}.decode(body)) return false;
    section.catalog = body;
    return true;
}

inline std::string profile(bool scope) {
    return (scope ? "launcher-scope-" : "launcher-searches-") + std::to_string(geteuid());
}

struct Snapshot {
    std::string root, scope;
    file_version_t parent{};
    File searches, defaults;
    Catalog::List entries;

    bool attached() const {
        file_version_t now{}, absent{};
        return !root.empty() && getenv("HOME") && root == SzpontUI::ProfileIO::profile_directory() &&
            settings_config_root(getenv("HOME"), root.c_str(), SETTINGS_OPTIONAL) &&
            (!parent.filesystem || (!szpont_lversion(root.c_str(), &now) && session_same_object(&parent, &now))) &&
            (searches.path.empty() || settings_matches((root + "/." + profile(false) + ".pending.conf").c_str(), &absent));
    }

    bool matches() const {
        return attached() && (searches.path.empty() || searches.matches(searches.base)) &&
               (defaults.path.empty() || defaults.matches(defaults.base));
    }

    bool capture(bool catalog, bool preference) {
        *this = {};
        root = SzpontUI::ProfileIO::profile_directory();
        if (session_system_only() || !attached() || session_probe_name(root.c_str(), &parent)) return false;
        for (bool pref : {false, true}) {
            if (!(pref ? preference : catalog)) continue;
            auto &file = pref ? defaults : searches;
            if (!file.capture(root + '/' + profile(pref) + ".conf", 40960)) return false;
            if (file.base.filesystem && (file.original.st_uid != geteuid() || file.original.st_nlink != 1 ||
                                         (file.original.st_mode & 07077))) return false;
            if (pref) {
                scope = "both";
                if (file.base.filesystem) {
                    SzpontUI::ProfileIO::Entries ini;
                    int fd = open(file.path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
                    if (fd < 0) return false;
                    file_version_t version{};
                    bool valid = !fversion(fd, &version) && session_same_version(&version, &file.base) &&
                                 SzpontUI::ProfileIO::read_ini(fd, ini) && valid_scope(ini["scope"]);
                    if (close(fd) || !valid) return false;
                    scope = ini["scope"];
                }
            } else if (file.base.filesystem && !Catalog::decode(file.data, entries)) return false;
        }
        return matches();
    }

    bool export_to(Section &out, const std::vector<bool> *marks = nullptr) const {
        if (!matches()) return false;
        out.scope = scope;
        if (searches.path.empty()) return true;
        Transfer transfer;
        transfer.prepare_export(entries, -1);
        if (marks && marks->size() != entries.size()) return false;
        for (size_t i = 0; i < entries.size(); ++i) transfer.rows[i].selected = !marks || (*marks)[i];
        out.catalog = transfer.encode();
        return matches() && ((!marks && entries.empty()) || !out.catalog->empty());
    }
};

struct Edit {
    Snapshot base;
    Catalog::List imported;
    std::string content, scope;

    bool current(const SzpontUI::DirectoryBookmarks::Bookmarks *planned = nullptr) const {
        if (!base.attached()) return false;
        if (imported.empty()) return true;
        auto roots = SzpontDesktop::DocumentSearch::account_roots();
        if (planned) {
            namespace DB = SzpontUI::DirectoryBookmarks;
            roots.bookmarks.clear();
            for (const auto &item : *planned)
                if (!item.identity.filesystem || DB::inspect(item.path, item.identity) == DB::State::Available)
                    roots.bookmarks.insert(item.path);
        }
        for (const auto &entry : imported)
            if (!entry.location_current() || (!entry.location.empty() && !roots.includes(entry.scope, entry.location)))
                return false;
        return true;
    }
};
} // namespace SettingsTransfer::Launcher
