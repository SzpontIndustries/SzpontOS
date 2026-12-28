#pragma once

#include "settings_regional_profiles.hpp"
#include "settings_picker_transfer.hpp"

namespace SettingsTransfer::Regions {
using RegionalProfiles::Values;
using SettingsPresets::Store;
using SzpontSession::FileSnapshot;
using Library = std::map<std::string, Values>;
using Section = std::optional<Library>;
using Codec = Picker::Profile::Codec;
inline constexpr std::string_view marker = "ContainsRegionalProfiles/1\n";
inline constexpr size_t capacity = 256, record_limit = 384;
inline constexpr size_t limit = marker.size() + 16 + capacity * (80 + record_limit);
inline constexpr auto changed = "Regional profiles changed or unavailable. Refresh the preview.";
inline constexpr auto failed = "Cannot save profiles. Check disk space and restore history.";
inline constexpr auto invalid_target = "Choose a unique profile name (1–64 bytes).";

// Keep the native checksum on every record. The outer checksum also protects
// names, record boundaries and the distinction between absent and empty.
inline bool checksum(Codec &codec) {
    uint64_t hash = settings_hash(codec.bytes.data(), codec.reading ? codec.pos : codec.bytes.size());
    auto expected = hash;
    return codec.number(expected) && expected == hash;
}

struct RegionalPolicy {
    using Record = Values;
    static constexpr auto bound = record_limit;
    static constexpr auto collection = Store::Collection::Regional;
    static constexpr auto journal = "/.region-import";
    static constexpr uint64_t magic = 0x31474552505a53ULL;
    static constexpr auto stale = changed;
    static constexpr auto full = "Too many regional profiles (maximum 256).";
    static constexpr auto encode = RegionalProfiles::encode;
    static constexpr auto parse_record = RegionalProfiles::parse_record;
    static constexpr auto decode = RegionalProfiles::decode;
    static unsigned unavailable(const Record &record, bool) { return RegionalProfiles::unavailable(record); }
};

// Both libraries use the same bounded envelope and publication protocol.
// A distinct directory, log name and magic bind each intent to its store.
template<class Policy>
struct LibraryTransfer {
using Values = typename Policy::Record;
using Library = std::map<std::string, Values>;
using Section = std::optional<Library>;
static constexpr size_t record_limit = Policy::bound;
static constexpr size_t limit = 16 + capacity * (80 + record_limit);
static constexpr auto changed = Policy::stale;

static bool append(std::string &bytes, const Library &profiles) {
    Codec codec;
    uint64_t count = profiles.size();
    if (count > capacity || !codec.number(count)) return false;
    for (auto &[key, fields] : profiles) {
        auto name = key, record = Policy::encode(fields);
        Values check;
        uint64_t size = record.size();
        if (!SettingsPresets::valid_name(name) || !codec.text(name, 64) || size > record_limit ||
            !Policy::parse_record(record, check) || check != fields || !codec.number(size)) return false;
        codec.bytes += record;
    }
    if (!checksum(codec)) return false;
    bytes += codec.bytes;
    return true;
}

static bool consume(std::string_view &tail, Section &out) {
    Codec codec{std::string(tail.substr(0, limit)), 0, true};
    uint64_t count{}, size{};
    Library profiles;
    if (!codec.number(count) || count > capacity) return false;
    for (size_t i = 0; i < count; ++i) {
        std::string name;
        Values fields;
        if (!codec.text(name, 64) || !SettingsPresets::valid_name(name) || !codec.number(size) ||
            size > record_limit || size > codec.bytes.size() - codec.pos ||
            !Policy::parse_record(codec.bytes.substr(codec.pos, size), fields) ||
            !profiles.emplace(name, std::move(fields)).second) return false;
        codec.pos += size;
    }
    if (!checksum(codec)) return false;
    tail.remove_prefix(codec.pos);
    out = std::move(profiles);
    return true;
}

// The store owns the exclusive directory lock. Prepare every file
// before committing the batch. An interrupted preparation only removes hidden
// stages; a committed intent replays by inode without allocating profile data.
struct Batch {
    struct Edit {
        std::string name;
        file_version_t old{}, staged{};
        uint64_t hash{};
        bool remove{};
    };
    std::vector<Edit> edits;
    std::string root, log;
    file_version_t parent{}, version{};
    bool ready{};

    explicit Batch(const Store &store) : parent(store.generation) {
        auto path = store.path("");
        root = path.substr(0, path.rfind('/'));
        log = root + Policy::journal;
    }
    std::string stage(size_t i) const { return log + "-" + std::to_string(i); }
    bool transfer(Codec &codec) {
        uint64_t tag = Policy::magic, uid = geteuid(), committed = ready, n = edits.size();
        auto dir = parent;
        if (!codec.number(tag) || tag != Policy::magic || !codec.number(uid) || uid != geteuid() ||
            !codec.version(dir) || !session_same_object(&dir, &parent) || !codec.number(committed) || committed > 1 ||
            !codec.number(n) || !n || n > capacity * 2) return false;
        ready = committed;
        edits.resize(n);
        std::set<std::string> seen;
        for (auto &e : edits) {
            uint64_t remove = e.remove;
            if (!codec.text(e.name, 64) || !SettingsPresets::valid_name(e.name) || !seen.insert(e.name).second ||
                !codec.version(e.old) || !codec.version(e.staged) || !codec.number(e.hash) || !codec.number(remove) ||
                remove > 1 || (remove && !e.old.filesystem) || bool(e.staged.filesystem) != (ready && !remove)) return false;
            e.remove = remove;
        }
        return checksum(codec) && (!codec.reading || codec.pos == codec.bytes.size());
    }
    static bool read(const std::string &path, FileSnapshot &file, size_t bound) {
        return file.capture(path, bound) && (!file.base.filesystem || (file.original.st_uid == geteuid() &&
               !(file.original.st_mode & 0077) && file.original.st_nlink == 1));
    }
    bool move(const std::string &from, const file_version_t &file, const char *to = nullptr,
              const file_version_t *dest = nullptr) const {
        auto epoch = szpont_tree_epoch();
        file_version_t now{};
        return !szpont_lversion(root.c_str(), &now) && session_same_object(&now, &parent) &&
            settings_matches(log.c_str(), &version) && !szpont_publish_sibling(from.c_str(), to, &file, dest, &now, epoch);
    }
    bool finish(const Store &store) const {
        if (!settings_sync(log.c_str())) return false;
        std::vector<size_t> pending;
        for (size_t i = 0; i < edits.size(); ++i) {
            const auto &e = edits[i];
            auto path = store.path(e.name);
            FileSnapshot temp;
            if (!e.remove && !read(stage(i), temp, record_limit)) return false;
            if (temp.base.filesystem && settings_hash(temp.data.data(), temp.data.size()) != e.hash) return false;
            if (!ready) {
                if (temp.base.filesystem && !move(temp.path, temp.base)) return false;
                continue;
            }
            if (!temp.base.filesystem && settings_matches(path.c_str(), &e.staged)) continue;
            Values fields;
            // Availability was checked before commit. Missing resources after
            // a reboot must not strand a partially published library.
            if (!settings_matches(path.c_str(), &e.old) || (!e.remove &&
                (!session_same_version(&temp.base, &e.staged) || !Policy::parse_record(temp.data, fields)))) return false;
            pending.push_back(i);
        }
        for (auto i : pending) {
            const auto &e = edits[i];
            auto path = store.path(e.name);
            if (e.remove ? !move(path, e.old) : !move(stage(i), e.staged, path.c_str(), e.old.filesystem ? &e.old : nullptr))
                return false;
        }
        return settings_sync(log.c_str()) && move(log, version) && settings_sync(log.c_str());
    }
    bool save(settings_before_publish_t before = nullptr, void *context = nullptr) {
        Codec codec;
        return transfer(codec) && settings_replace_in(log.c_str(), codec.bytes.data(), codec.bytes.size(), 0600,
            &version, &version, before, context, &parent);
    }
    bool recover(Store &store) {
        FileSnapshot file;
        if (!read(log, file, limit)) return false;
        if (!file.base.filesystem) return true;
        version = file.base;
        Codec codec{std::move(file.data), 0, true};
        return transfer(codec) && finish(store) && !szpont_lversion(root.c_str(), &store.generation) &&
            session_same_object(&parent, &store.generation);
    }
};

static bool open_store(Store &store, bool create) {
    return store.open(create, Policy::collection) && Batch(store).recover(store);
}

struct Snapshot {
    Library profiles;
    std::map<std::string, FileSnapshot> files;
    std::string root;
    file_version_t directory{};

    bool matches(bool staging = false) const {
        file_version_t now{};
        if (!directory.filesystem || szpont_lversion(root.c_str(), &now) || !session_same_object(&directory, &now) ||
            (!staging && !session_same_version(&directory, &now))) return false;
        for (auto &[name, file] : files) if (!file.matches(file.base)) return false;
        return settings_matches(root.c_str(), &now);
    }
    bool capture() {
        Store store;
        std::vector<std::string> names;
        if (!open_store(store, true) || !store.list(names)) return false;
        root = Batch(store).root;
        directory = store.generation;
        profiles.clear();
        files.clear();
        for (auto &name : names)
            if (!store.read(name, files[name]) || !Policy::parse_record(files[name].data, profiles[name])) return false;
        return matches();
    }
};

struct Plan {
    Snapshot base;
    struct Row {
        std::string name, target;
        bool include{}, remove{};
        unsigned missing{};
    };
    std::vector<Row> rows;
    bool from_history{};

    bool preview(const Library &source, bool local) {
        if (!base.capture()) return false;
        from_history = local;
        rows.clear();
        for (auto &[name, values] : source)
            rows.push_back({name, name, false, false, Policy::unavailable(values, local)});
        if (local) for (auto &[name, values] : base.profiles)
            if (!source.count(name)) rows.push_back({name, name, false, true});
        return true;
    }
    bool free_target(const Row &row, const std::string &name, const Library &source) const {
        return SettingsPresets::valid_name(name) && !base.profiles.count(name) &&
            (name == row.name || !source.count(name)) && std::none_of(rows.begin(), rows.end(),
                [&](const Row &other) { return &other != &row && other.include && other.target == name; });
    }
    std::string alternate(const std::string &name, const Library &source) const {
        for (int i = 2;; ++i) {
            auto suffix = " (" + std::to_string(i) + ")";
            size_t end = std::min(name.size(), 64 - suffix.size());
            while (end < name.size() && (name[end] & 0xc0) == 0x80) --end;
            auto next = name.substr(0, end) + suffix;
            if (!source.count(next) && !base.profiles.count(next) && std::none_of(rows.begin(), rows.end(),
                [&](const Row &row) { return row.include && row.target == next; })) return next;
        }
    }
    const char *mark(size_t index, bool include, bool replace, std::string target, const Library &source) {
        auto &row = rows.at(index);
        if (include && row.missing) return "Invalid or unavailable";
        if (!include || replace) target = row.name;
        else {
            if (row.remove) return invalid_target;
            if (target.empty()) target = base.profiles.count(row.name) ? alternate(row.name, source) : row.name;
            if (!free_target(row, target, source)) return invalid_target;
        }
        row.include = include;
        row.target = std::move(target);
        return nullptr;
    }
    template<class Checkpoint>
    const char *apply(const FileSnapshot &source, const Library &profiles, Checkpoint checkpoint) const {
        Store store;
        if (!open_store(store, false) || !store.current(base.directory) || !base.matches() || !source.matches(source.base)) return changed;
        Batch batch(store);
        std::map<std::string, std::string> writes;
        size_t total = base.files.size();
        file_version_t absent{};
        for (auto &row : rows) if (row.include) {
            if (row.missing) return changed;
            if (row.target != row.name && (row.remove || !free_target(row, row.target, profiles))) return invalid_target;
            typename Batch::Edit edit{row.target};
            auto old = base.files.find(row.target);
            if (old != base.files.end()) edit.old = old->second.base;
            if (row.remove) {
                edit.remove = true;
                --total;
            } else {
                if (old == base.files.end()) ++total;
                auto &data = writes[row.target];
                data = Policy::encode(profiles.at(row.name));
                Values check;
                if (!Policy::parse_record(data, check) || Policy::unavailable(check, from_history)) return changed;
                if (old != base.files.end() && data == old->second.data) continue;
                edit.hash = settings_hash(data.data(), data.size());
            }
            if (!settings_matches(batch.stage(batch.edits.size()).c_str(), &absent)) return failed;
            batch.edits.push_back(edit);
        }
        if (batch.edits.empty()) return "No differences in selected sections.";
        if (total > capacity) return Policy::full;
        if (!checkpoint() || !source.matches(source.base) || !base.matches() || !batch.save()) return failed;
        if (!settings_sync(batch.log.c_str())) return failed;
        for (size_t i = 0; i < batch.edits.size(); ++i) {
            auto &e = batch.edits[i];
            if (e.remove) continue;
            auto &data = writes.at(e.name);
            if (!settings_replace_in(batch.stage(i).c_str(), data.data(), data.size(), 0600, &absent, &e.staged,
                                     nullptr, nullptr, &batch.parent)) return failed;
        }
        if (!settings_sync(batch.log.c_str())) return failed;
        struct Guard {
            const Batch &batch;
            Store &store;
            const Snapshot &base;
            const FileSnapshot &source;
            bool local;
        } guard{batch, store, base, source, from_history};
        auto before = [](void *ctx, const file_version_t *) -> int {
            auto &g = *static_cast<Guard *>(ctx);
            for (size_t i = 0; i < g.batch.edits.size(); ++i) {
                auto &e = g.batch.edits[i];
                if (!settings_matches(g.store.path(e.name).c_str(), &e.old)) return 0;
                if (e.remove) continue;
                FileSnapshot file;
                Values fields;
                if (!Batch::read(g.batch.stage(i), file, record_limit) || !file.matches(e.staged) ||
                    settings_hash(file.data.data(), file.data.size()) != e.hash || !Policy::parse_record(file.data, fields) ||
                    Policy::unavailable(fields, g.local)) return 0;
            }
            // Staging advances the directory generation. Compare membership
            // under that new generation as well as all prior file versions.
            std::vector<std::string> names;
            return !szpont_lversion(g.base.root.c_str(), &g.store.generation) &&
                session_same_object(&g.base.directory, &g.store.generation) && g.store.list(names) &&
                names.size() == g.base.files.size() && g.base.matches(true) &&
                g.source.matches(g.source.base) && g.store.current(g.store.generation);
        };
        batch.ready = true;
        if (!batch.save(before, &guard)) return failed;
        return batch.finish(store) ? nullptr : failed;
    }
};
};
using Transfer = LibraryTransfer<RegionalPolicy>;
using Snapshot = Transfer::Snapshot;
using Plan = Transfer::Plan;
using Batch = Transfer::Batch;
inline constexpr auto append = Transfer::append;
inline constexpr auto consume = Transfer::consume;
inline constexpr auto open_store = Transfer::open_store;
} // namespace SettingsTransfer::Regions
