#pragma once

#include "settings_directories_transfer.hpp"
#include <SzpontUI/DirectoryBookmarks.hpp>

namespace SettingsTransfer::Bookmarks {
namespace DB = SzpontUI::DirectoryBookmarks;
namespace IO = SzpontUI::ProfileIO;
using SzpontUI::ProfileRead;
using SzpontUI::ProfileSave;
using Roots = Directories::Locations;
struct Item { std::string name, location; };
using Items = std::vector<Item>;
using Section = std::optional<Items>;
inline constexpr std::string_view header = "SzpontBookmarks/1\n";
inline constexpr size_t limit = header.size() + 32 + DB::limit * 544;

inline bool clean(const std::string &path) {
    if (!DB::valid_bookmark(path) || (path.size() > 1 && path.back() == '/') || path.find("//") != path.npos ||
        (path + '/').find("/../") != path.npos || (path + '/').find("/./") != path.npos) return false;
    for (unsigned char c : path) if (c < 32 || c == 127) return false;
    return true;
}

inline std::string key(size_t index) {
    return index == std::size(Directories::names) ? "$HOME" : std::string("$XDG_") + Directories::names[index] + "_DIR";
}

// The UI derives titles from basenames. Preserve that source label for
// comparison even when the destination uses a localized XDG directory name.
inline std::string encode(const Items &items) {
    if (items.size() > DB::limit) return {};
    std::string data(header);
    data += std::to_string(items.size()) + '\n';
    for (const auto &item : items) {
        auto &loc = item.location;
        if (item.name.empty() || item.name.size() > 255 || (item.name != "/" && item.name.find('/') != item.name.npos)) return {};
        for (unsigned char c : item.name) if (c < 32 || c == 127) return {};
        auto slash = loc.find('/');
        if (slash != 0) {
            bool known = false;
            for (size_t i = 0; i <= std::size(Directories::names); ++i) known |= loc.substr(0, slash) == key(i);
            if (!known || (slash != loc.npos && slash + 1 == loc.size())) return {};
        }
        if (slash != loc.npos && !clean(loc.substr(slash))) return {};
        data += item.name + '\n' + loc + '\n';
    }
    return data + std::to_string(settings_hash(data.data(), data.size())) + '\n';
}

inline bool consume(std::string_view &tail, Section &out) {
    out.reset();
    if (tail.substr(0, header.size()) != header) return true;
    auto rest = tail.substr(0, limit).substr(header.size());
    auto line = [&]() {
        auto n = rest.find('\n');
        if (n == rest.npos || n > 280) return std::string{};
        std::string value(rest.substr(0, n));
        rest.remove_prefix(n + 1);
        return value;
    };
    auto count = line();
    if (count.empty() || count.size() > 3) return false;
    size_t n = strtoul(count.c_str(), nullptr, 10);
    if (n > DB::limit) return false;
    Items items;
    while (items.size() < n) items.push_back({line(), line()});
    auto canonical = encode(items);
    if (canonical.empty() || tail.substr(0, canonical.size()) != canonical) return false;
    tail.remove_prefix(canonical.size());
    out = std::move(items);
    return true;
}

struct Mapping {
    std::string home;
    Roots roots;

    std::string portable(const std::string &path) const {
        std::string result = path;
        size_t longest = 0;
        for (size_t i = 0; i <= roots.size(); ++i) {
            const auto &root = i == roots.size() ? home : roots[i];
            if (!clean(root) || root.size() <= longest || (i < roots.size() && (root == home || root == "/"))) continue;
            if (path == root || root == "/" || path.rfind(root + '/', 0) == 0) {
                result = key(i) + (root == "/" && path != root ? path : path.substr(root.size()));
                longest = root.size();
            }
        }
        return result;
    }

    std::string resolve(const std::string &loc) const {
        if (loc.front() == '/') return loc;
        auto slash = loc.find('/');
        for (size_t i = 0; i <= roots.size(); ++i) {
            if (loc.substr(0, slash) != key(i)) continue;
            const auto &root = i == roots.size() ? home : roots[i];
            if (!clean(root) || (i < roots.size() && (root == home || root == "/"))) return {};
            return slash == loc.npos ? root : (root == "/" ? "" : root) + loc.substr(slash);
        }
        return {};
    }
};

inline std::string name() { return "bookmarks-" + std::to_string(geteuid()); }
struct Snapshot {
    DB::Bookmarks entries;
    SzpontSession::FileSnapshot file;

    bool capture() {
        file.path = IO::profile_directory() + '/' + name() + ".conf";
        if (session_probe_name(file.path.c_str(), &file.base)) return false;
        ProfileRead state;
        entries = IO::read_profile<DB::Bookmarks>(name(), {}, DB::load, &state);
        return state == (file.base.filesystem ? ProfileRead::Loaded : ProfileRead::Missing) && file.matches(file.base);
    }

    bool export_to(const Mapping &map, Section &section) const {
        if (!clean(map.home)) return false;
        Items items;
        for (const auto &entry : entries) {
            const auto &path = entry.path;
            if (!clean(path)) return false;
            items.push_back({path == "/" ? path : path.substr(path.rfind('/') + 1), map.portable(path)});
        }
        section = std::move(items);
        return file.matches(file.base);
    }
};

struct Row {
    Item source;
    DB::Entry target;
    bool conflict{}, duplicate{}, selected{};
};
struct Plan {
    Snapshot base;
    std::vector<Row> rows;
    bool replace{};

    bool preview(const Items &items, const Mapping &map) {
        if (!base.capture()) return false;
        rows.clear();
        for (const auto &item : items) {
            Row row{item, {map.resolve(item.location)}};
            auto &entry = row.target;
            file_version_t id{};
            int fd = clean(entry.path) ? open(entry.path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
            bool found = fd >= 0 && !fversion(fd, &id);
            if (fd >= 0 && close(fd)) found = false;
            if (found && DB::inspect(entry.path, id) == DB::State::Available) {
                entry.identity = id;
                auto it = std::find(base.entries.begin(), base.entries.end(), entry.path);
                row.duplicate = it != base.entries.end() && *it == entry;
                row.conflict = (it != base.entries.end() && !row.duplicate) || std::any_of(rows.begin(), rows.end(),
                    [&](const Row &r) { return r.target.path == entry.path; });
                row.selected = !row.conflict;
            }
            rows.push_back(std::move(row));
        }
        return true;
    }

    DB::Bookmarks result() const {
        auto list = replace ? DB::Bookmarks{} : base.entries;
        for (const auto &row : rows) if (row.selected) {
            auto it = std::find(list.begin(), list.end(), row.target.path);
            if (it == list.end()) list.push_back(row.target);
            else *it = row.target;
        }
        return list;
    }

    bool matches(const Mapping &map) const {
        if (!clean(map.home) || base.file.path != IO::profile_directory() + '/' + name() + ".conf" ||
            !base.file.matches(base.file.base)) return false;
        for (const auto &row : rows) if (row.selected && (map.resolve(row.source.location) != row.target.path ||
            DB::inspect(row.target.path, row.target.identity) != DB::State::Available)) return false;
        auto list = result();
        return list.size() <= DB::limit && list != base.entries && (!list.empty() || rows.empty());
    }
};
} // namespace SettingsTransfer::Bookmarks
