#pragma once

#include <SearchTransfer.hpp>
#include <SzpontSession/SettingsJournal.hpp>
#include "../szponter/SavedSearches.hpp"
#include "../lib/libszpontterminal/src/SearchBookmarkTransfer.hpp"

namespace SettingsTransfer::AppSearch {
namespace FM = Szponter::SavedSearches;
namespace Term = SzpontTerminal::SearchBookmarks;
using Directory = Szponter::Session::Directory;
enum App { Files, Terminal, Count };
constexpr App apps[] = {Files, Terminal};
constexpr std::string_view markers[] = {"ContainsSzponterSearches\n", "ContainsSzpontermSearches\n"};
constexpr size_t limit = FM::catalog_limit + Term::transfer_limit + 128;
constexpr const char *titles[] = {"Szponter searches", "Szponterm searches"};
constexpr const char *profiles[] = {FM::profile, Term::profile};
constexpr int slots[] = {SETTINGS_SZPONTER_SEARCHES, SETTINGS_TERMINAL_SEARCHES};
constexpr auto changed = "Search profile or folder changed. Reopen the backup.";
using Sections = std::array<std::optional<std::string>, Count>;

// Presence with zero length represents an empty catalog in a restore point.
inline bool append(std::string &bytes, App app, const std::string &data) {
    if (data.size() > (app == Files ? FM::catalog_limit : Term::transfer_limit)) return false;
    uint32_t size = data.size();
    auto hash = settings_hash(data.data(), size);
    bytes += app == Files ? "SFS1" : "STS1";
    bytes.append(reinterpret_cast<const char *>(&size), sizeof(size));
    bytes.append(reinterpret_cast<const char *>(&hash), sizeof(hash));
    bytes += data;
    return true;
}

inline bool consume(std::string_view &tail, Sections &sections) {
    for (auto app : apps) {
        if (!sections[app]) continue;
        uint32_t size;
        uint64_t hash;
        if (tail.size() < 16 || tail.substr(0, 4) != (app == Files ? "SFS1" : "STS1")) return false;
        memcpy(&size, tail.data() + 4, sizeof(size));
        memcpy(&hash, tail.data() + 8, sizeof(hash));
        tail.remove_prefix(16);
        if (size > tail.size() || size > (app == Files ? FM::catalog_limit : Term::transfer_limit) ||
            hash != settings_hash(tail.data(), size)) return false;
        auto &data = *sections[app];
        data.assign(tail.data(), size);
        tail.remove_prefix(size);
        FM::Catalog files;
        Term::Catalog terminal;
        if (size && !(app == Files ? FM::decode_catalog(data, files, true) : Term::unpack_bytes(data, terminal))) return false;
    }
    return true;
}

inline std::string home() {
    const char *path = getenv("HOME");
    return path && FM::valid_base(path) ? path : "";
}

inline std::string hint(const std::string &path) {
    auto root = home();
    if (root.empty()) return {};
    if (path == root) return "/";
    if (root == "/") return path;
    return path.find(root + '/') == 0 ? path.substr(root.size()) : "";
}

inline bool inspect(const std::string &path, file_version_t &id) {
    struct stat st{};
    return FM::valid_base(path) && !hint(path).empty() && !lstat(path.c_str(), &st) && st.st_uid == geteuid() &&
           Szponter::Session::inspect(path, id, true);
}

struct Snapshot {
    SzpontSession::FileSnapshot file;
    file_version_t parent{};
    std::string root;
    FM::Catalog files;
    Term::Catalog terminal;

    bool attached() const {
        file_version_t now{};
        return !root.empty() && root == SzpontUI::ProfileIO::profile_directory() && !home().empty() &&
               settings_config_root(getenv("HOME"), root.c_str(), SETTINGS_OPTIONAL) &&
               (!parent.filesystem || (!szpont_lversion(root.c_str(), &now) && session_same_object(&now, &parent)));
    }
    bool matches() const { return attached() && file.matches(file.base); }

    bool capture(App app) {
        *this = {};
        root = SzpontUI::ProfileIO::profile_directory();
        if (session_system_only() || !attached() || session_probe_name(root.c_str(), &parent) ||
            !file.capture(root + '/' + profiles[app] + ".conf", FM::catalog_limit)) return false;
        if (file.base.filesystem) {
            if (file.original.st_uid != geteuid() || file.original.st_nlink != 1 || (file.original.st_mode & 07777) != 0600)
                return false;
            if (app == Files) {
                if (!FM::decode_catalog(file.data, files)) return false;
            } else {
                bool legacy = !file.data.compare(0, 4, "SZS1");
                if ((!legacy && file.data.compare(0, 4, "SZS2")) || !Term::decode(file.data, terminal, !legacy)) return false;
            }
        }
        return matches();
    }

    bool export_to(App app, Sections &out) const {
        if (!matches()) return false;
        auto &data = out[app].emplace();
        if (app == Files && !files.empty()) {
            auto portable = files;
            for (auto &[name, d] : portable) d.base = {hint(d.base.path), {}};
            data = FM::encode_catalog(portable, true);
        } else if (app == Terminal && !terminal.empty() && !Term::pack(terminal, data)) return false;
        return matches();
    }
};

struct Row {
    std::string original, name;
    FM::Definition file;
    Term::Entry terminal;
    Directory mapped;
    bool selected{}, replace{};

    std::string suggested() const {
        auto root = home();
        if (file.base.path.empty() || root.empty()) return {};
        if (file.base.path == "/") return root;
        return root == "/" ? file.base.path : root + file.base.path;
    }
    bool current() const {
        file_version_t now{};
        return inspect(mapped.path, now) && mapped.matches(now);
    }
};

struct Edit {
    Snapshot base;
    std::vector<Row> rows;
    std::string content;
    bool full{};

    bool read(App app, const std::string &data) {
        if (!base.capture(app)) return false;
        if (data.empty()) return true;
        if (app == Files) {
            FM::Catalog records;
            if (!FM::decode_catalog(data, records, true)) return false;
            for (auto &[name, definition] : records) {
                Row row{};
                row.original = row.name = name;
                row.file = std::move(definition);
                rows.push_back(std::move(row));
            }
        } else {
            Term::Catalog records;
            if (!Term::unpack_bytes(data, records)) return false;
            for (auto &entry : records) {
                Row row{};
                row.original = row.name = entry.name;
                row.terminal = std::move(entry);
                rows.push_back(std::move(row));
            }
        }
        return true;
    }
    bool conflict(const std::string &name) const { return base.files.count(name) || Term::named(base.terminal, name); }
    bool current() const {
        if (!base.attached()) return false;
        for (const auto &r : rows) if (r.selected && !r.file.query.empty() && !r.current()) return false;
        return true;
    }
    const char *prepare(App app, bool restore, const std::vector<std::string> *ids = nullptr) {
        if (!base.matches()) return changed;
        full = restore;
        auto files = full ? FM::Catalog{} : base.files;
        auto terminal = full ? Term::Catalog{} : base.terminal;
        Term::Transfer transfer({}, true);
        std::set<std::string> names;
        for (auto &r : rows) {
            if (full) { r.selected = true; r.name = r.original; }
            if (!r.selected) continue;
            if (!names.insert(r.name).second || (!full && conflict(r.name) && (!r.replace || r.name != r.original)))
                return "Name conflict. Rename, replace or skip the search.";
            if (app == Files) {
                if (!FM::valid_text(r.name, 128) || !r.current()) return "Check the search name and choose a valid folder.";
                files[r.name] = r.file;
                files[r.name].base = r.mapped;
            } else {
                transfer.source.push_back(r.terminal);
                transfer.choices.push_back({true, r.name});
            }
        }
        if (!full && names.empty()) return "Select searches first.";
        if (app == Files) {
            if (files.size() > FM::max_entries) return "Too many Szponter searches (maximum 128).";
            content = FM::encode_catalog(files);
        } else {
            std::string id;
            if (!transfer.collect(terminal, id)) return changed;
            if (ids) {
                if (ids->size() != terminal.size()) return changed;
                for (size_t i = 0; i < terminal.size(); ++i) {
                    auto old = full ? nullptr : Term::named(base.terminal, terminal[i].name);
                    if (old && old->id != (*ids)[i]) return changed;
                    terminal[i].id = (*ids)[i];
                }
            }
            if (!Term::encode(terminal, content, true))
                return "Check Szponterm names and the limit of 32 searches.";
        }
        return content == base.file.data ? "No changes." : nullptr;
    }
};
} // namespace SettingsTransfer::AppSearch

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
