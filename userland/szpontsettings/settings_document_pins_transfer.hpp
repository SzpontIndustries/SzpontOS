#pragma once

#include "settings_regional_transfer.hpp"
#include "../szpontdesktop/include/PinnedDocuments.hpp"

namespace SettingsTransfer::DocumentPins {
using Pins = SzpontDesktop::PinnedDocuments;
inline constexpr std::string_view marker = "ContainsDocumentPins/1\n";
inline constexpr std::string_view positioned = "ContainsDocumentPins/2\n";
inline constexpr size_t limit = positioned.size() + 16 + Pins::limit * (2 * 255 + 9 * 8 + 12);
inline constexpr auto changed = "Launcher pins or targets changed. Refresh the preview.";

// Only metadata for comparison crosses accounts. Even an exact metadata
// match requires explicit approval and a new local launcher inspection.
struct Record {
    std::string label, path;
    bool relative{}, folder{}, sampled{};
    uint64_t size{}, seconds{}, nanos{};
    uint64_t line{}, column{};
    std::string encoding{};
    bool has_positions{};

    bool position(Regions::Codec &io) {
        has_positions = true;
        std::string name = encoding.empty() ? "auto" : encoding;
        if (!io.number(line) || !io.number(column) || !io.text(name, 12)) return false;
        encoding = name == "auto" ? "" : name;
        return Pins::valid_position(folder, line, column, encoding);
    }

    bool codec(Regions::Codec &io) {
        uint64_t flags = relative | (folder << 1) | (sampled << 2);
        if (!io.number(flags) || flags > 7 || !io.text(label, 255) || !Pins::valid_label(label) ||
            !io.text(path, 255) || !Pins::valid_base(path) || !io.number(size) || !io.number(seconds) ||
            !io.number(nanos) || nanos >= 1000000000) return false;
        relative = flags & 1;
        folder = flags & 2;
        sampled = flags & 4;
        return (relative || path != "/") && (sampled || !(size || seconds || nanos));
    }

    std::string resolve(const std::string &home) const {
        return !relative ? path : path == "/" ? home : home + path;
    }
};
using Records = std::vector<Record>;
using Section = std::optional<Records>;

inline bool transfer(Regions::Codec &io, Records &records, bool positions) {
    uint64_t count = records.size();
    if (!io.number(count) || count > Pins::limit) return false;
    records.resize(count);
    std::set<std::pair<bool, std::string>> seen;
    for (auto &item : records)
        if (!item.codec(io) || (positions && !item.position(io)) || !seen.emplace(item.relative, item.path).second) return false;
    return Regions::checksum(io);
}

inline bool with_positions(const Records &records) {
    return std::any_of(records.begin(), records.end(), [](auto &r) { return r.has_positions || r.line || r.column || !r.encoding.empty(); });
}

inline bool append(std::string &bytes, Records records) {
    Regions::Codec io;
    if (!transfer(io, records, with_positions(records))) return false;
    bytes += io.bytes;
    return true;
}

inline bool consume(std::string_view &tail, Section &out, bool positions = false) {
    Regions::Codec io{std::string(tail.substr(0, limit)), 0, true};
    Records records;
    if (!transfer(io, records, positions)) return false;
    tail.remove_prefix(io.pos);
    out = std::move(records);
    return true;
}

struct Snapshot {
    Pins pins;
    std::string home, root, path;
    file_version_t directory{}, version{};

    bool matches() const {
        file_version_t now{};
        return getenv("HOME") && home == getenv("HOME") && root == SzpontUI::ProfileIO::profile_directory() &&
            !szpont_lversion(root.c_str(), &now) && session_same_object(&directory, &now) &&
            settings_matches(path.c_str(), &version);
    }

    bool capture() {
        if (!getenv("HOME") || getuid() != geteuid()) return false;
        home = getenv("HOME");
        root = SzpontUI::ProfileIO::profile_directory();
        path = root + "/launcher-pins-" + std::to_string(geteuid()) + ".conf";
        return Pins::valid_base(home) && !szpont_lversion(root.c_str(), &directory) &&
            !session_probe_name(path.c_str(), &version) && pins.transact({}, {}) == Pins::Save::Saved && matches();
    }

    Records portable(const std::vector<bool> *marks = nullptr, bool positions = true) const {
        Records result;
        for (size_t i = 0; i < pins.entries.size(); ++i) {
            if (marks && !(*marks)[i]) continue;
            const auto &e = pins.entries[i];
            auto &name = e.file.path;
            bool relative = name == home || name.find(home + '/') == 0;
            Record r{e.label, !relative ? name : name == home ? "/" : name.substr(home.size()), relative, e.folder};
            if (positions) {
                r.has_positions = true;
                r.line = e.file.line;
                r.column = e.file.column;
                r.encoding = e.file.encoding;
            }
            struct stat st{};
            auto current = Pins::inspect(name);
            if (current && current->matches(e) && (!r.line || current->file.version.changes == e.file.version.changes) &&
                !lstat(name.c_str(), &st) && settings_matches(name.c_str(), &current->file.version)) {
                r.sampled = true;
                r.size = st.st_size;
                r.seconds = st.st_mtim.tv_sec;
                r.nanos = st.st_mtim.tv_nsec;
            }
            result.push_back(std::move(r));
        }
        return result;
    }
};

struct Plan {
    struct Row {
        std::string path, local;
        const char *status{};
        std::optional<Pins::Entry> target{};
        bool include{}, use_position{}, position_conflict{}, keep_label{}, verify{};
        std::optional<Pins::Entry> previous{};
    };
    Snapshot base;
    std::vector<Row> rows;

    bool preview(const Records &records) {
        if (!base.capture()) return false;
        rows.clear();
        std::map<std::string, size_t> counts;
        for (auto &r : records) ++counts[r.resolve(base.home)];
        for (auto &r : records) {
            Row row{r.resolve(base.home), {}, "Missing or inaccessible"};
            auto &entries = base.pins.entries;
            auto old = std::find_if(entries.begin(), entries.end(), [&](auto &e) { return e.file.path == row.path; });
            if (old != entries.end()) {
                row.local = "#" + std::to_string(old - entries.begin() + 1) + " " + old->label;
                row.previous = *old;
            }
            auto target = Pins::inspect(row.path);
            struct stat st{};
            if (counts[row.path] > 1) row.status = "Conflicting destination";
            else if (target && target->folder != r.folder) row.status = "Different object type";
            else if (target && !lstat(row.path.c_str(), &st) && settings_matches(row.path.c_str(), &target->file.version)) {
                target->label = r.label;
                target->file.line = r.line;
                target->file.column = r.column;
                target->file.encoding = r.encoding;
                target->file.versioned_position = r.line != 0;
                row.position_conflict = r.has_positions && old != entries.end() && !old->same_position(*target);
                bool replaced = old != entries.end() && !old->matches(*target);
                row.verify = replaced || !r.sampled || r.size != uint64_t(st.st_size) ||
                    r.seconds != uint64_t(st.st_mtim.tv_sec) || r.nanos != uint64_t(st.st_mtim.tv_nsec);
                row.use_position = r.has_positions && !row.position_conflict && !row.verify;
                if (replaced) row.status = "Local pin target replaced";
                else if (row.verify) row.status = "Changed or unverified target";
                else if (row.position_conflict) row.status = "Position conflict";
                else if (old == entries.end()) row.status = "New pin";
                else row.status = old->label == r.label ? "Already pinned" : "Label conflict";
                row.target = std::move(target);
            }
            rows.push_back(std::move(row));
        }
        return base.matches();
    }

    Pins::List result(bool replace) const {
        Pins::List list;
        std::set<std::string> accepted;
        for (auto &row : rows) if (row.include && row.target) {
            list.push_back(*row.target);
            if (row.keep_label && row.previous) list.back().label = row.previous->label;
            if (!row.use_position) {
                auto &file = list.back().file;
                if (row.previous && row.previous->matches(*row.target)) file = row.previous->file;
                else {
                    file.line = file.column = 0;
                    file.encoding.clear();
                    file.versioned_position = false;
                }
            }
            accepted.insert(row.path);
        }
        if (!replace) for (auto &e : base.pins.entries)
            if (!accepted.count(e.file.path)) list.push_back(e);
        return list;
    }

    bool current(const SzpontSession::FileSnapshot &source) const {
        for (auto &row : rows) if (row.include) {
            auto now = Pins::inspect(row.path);
            if (!now || !row.target || !now->matches(*row.target) ||
                !session_same_version(&now->file.version, &row.target->file.version)) return false;
        }
        return base.matches() && source.matches(source.base);
    }

    // Exactly one atomic profile publication. Until rename, interruption
    // leaves the original intact; the undo point is durable before rename.
    template<class Checkpoint>
    Pins::Save publish(const SzpontSession::FileSnapshot &source, Pins::List list, Checkpoint checkpoint) {
        if (!current(source)) return Pins::Save::Conflict;
        return base.pins.transact(std::move(list), {}, [&](const std::string &path, int) {
            return path == base.path && current(source) && checkpoint() && current(source);
        });
    }
};
} // namespace SettingsTransfer::DocumentPins
