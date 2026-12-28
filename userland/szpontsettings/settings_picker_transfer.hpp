#pragma once

#include <SzpontUI/Widgets/Controls.hpp>
#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <SzpontSession/SettingsJournal.hpp>
#include "../lib/libszpontui/src/Widgets/FilePickerLocale.hpp"
#include <wctype.h>
#include <set>
#include <algorithm>

namespace SettingsTransfer::Picker {
namespace Native {
// PickerCollections is an include fragment scoped to the dialog. Supply its
// host types here so the profile codec, limits and pending-write recovery are
// the very same ones used by the dialog.
using namespace SzpontUI;
inline std::string parent_dir(const std::string &path) {
    auto slash = path.rfind('/');
    return slash ? path.substr(0, slash) : "/";
}
inline std::string join_path(const std::string &dir, const std::string &name) {
    return dir == "/" ? dir + name : dir + "/" + name;
}
inline std::string picker_key(std::string_view name) {
    std::string key;
    for (size_t i = 0; i < name.size();) key += Utf8::encode(towlower(StringUtils::decode_utf8(name, i)));
    return key;
}
inline bool picker_revision(const file_version_t &a, const file_version_t &b) {
    return a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation && a.changes == b.changes;
}
struct PickerIdentity {
    file_version_t object{}, link{};
    mode_t type{};
    bool multiple{};
    off_t size{};
    timespec modified{}, changed{};
    static bool same(const file_version_t &a, const file_version_t &b) {
        return a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
    }
    bool operator==(const PickerIdentity &v) const {
        return type == v.type && same(object, v.object) && same(link, v.link);
    }
    bool same_revision(const PickerIdentity &v) const {
        return *this == v && picker_revision(object, v.object) && picker_revision(link, v.link) &&
            (object.filesystem || (size == v.size && modified.tv_sec == v.modified.tv_sec &&
             modified.tv_nsec == v.modified.tv_nsec && changed.tv_sec == v.changed.tv_sec && changed.tv_nsec == v.changed.tv_nsec));
    }
    // Imports never follow links, including intermediate directories.
    int read(const std::string &path, int fd, bool follow) {
        struct stat st{};
        if (lstat(path.c_str(), &st)) return errno;
        if (S_ISLNK(st.st_mode)) {
            if (!follow) return ELOOP;
            if (szpont_lversion(path.c_str(), &link) || stat(path.c_str(), &st)) return errno;
        }
        type = st.st_mode & S_IFMT;
        multiple = !S_ISDIR(type) && st.st_nlink > 1;
        size = st.st_size;
        modified = st.st_mtim;
        changed = st.st_ctim;
        int opened = -1;
        if (link.inode && fd < 0) {
            opened = open(path.c_str(), O_PATH | O_NONBLOCK | O_CLOEXEC);
            if (opened < 0) return errno;
            fd = opened;
        }
        int error = (fd < 0 ? szpont_lversion(path.c_str(), &object) : fversion(fd, &object)) ? errno : 0;
        if (opened >= 0) close(opened);
        if (error) {
            if (error != ENOTSUP && error != ENOSYS) return error;
            object = {0, st.st_ino, st.st_dev, 0};
        }
        return object.inode == st.st_ino ? 0 : EAGAIN;
    }
};
struct PickerViewProfile {
    uid_t account = geteuid();
    std::string directory = ProfileIO::profile_directory();
    mutable file_version_t pinned{};
    bool attached() const {
        if (account != geteuid() || account != getuid() || directory.empty() || directory != ProfileIO::profile_directory()) return false;
        struct stat st{};
        if (lstat(directory.c_str(), &st)) return !pinned.filesystem && errno == ENOENT;
        file_version_t now{};
        if (!S_ISDIR(st.st_mode) || st.st_uid != account || (st.st_mode & 0022) ||
            szpont_lversion(directory.c_str(), &now) || !now.filesystem || now.inode != st.st_ino) return false;
        if (!pinned.filesystem) pinned = now;
        return PickerIdentity::same(now, pinned);
    }
    std::string path() const { return directory + "/file-picker-sets-" + std::to_string(account) + ".conf"; }
};
struct PickerSaveResult { ProfileSave state; int error{}; };
inline PickerSaveResult sync_picker(const PickerViewProfile &profile, const std::string &name,
                                    const file_version_t &parent, const file_version_t &version) {
    auto path = profile.directory + "/" + name + ".conf";
    auto valid = [&] { return profile.attached() && PickerIdentity::same(parent, profile.pinned) &&
                              settings_matches(path.c_str(), &version); };
    if (!valid() || !settings_sync(path.c_str()) || !valid()) return {ProfileSave::PublishedUnsynced, EIO};
    return {ProfileSave::Saved};
}
#include "../lib/libszpontui/src/Widgets/PickerHistoryJournal.hpp"
struct DocumentVersion {
    PickerIdentity file, parent;
    bool same_parent(const DocumentVersion &v) const { return parent == v.parent && picker_revision(parent.link, v.parent.link); }
};
struct CollectedDocument { std::string path; DocumentVersion approved; };
struct CollectionIssue { const char *reason{}; std::optional<DocumentVersion> observed; };
#include "../lib/libszpontui/src/Widgets/PickerCollections.hpp"
} // namespace Native

using Profile = Native::PickerCollections;
using Move = Native::CollectionRelocation;
using Section = std::optional<Profile>;
inline constexpr std::string_view marker = "ContainsPickerSets/1\n";
inline constexpr size_t limit = Profile::max_bytes + marker.size() + 8;

// Portable subset of SZPSETS1: count, names and ordered paths only. Even a
// local history point must obtain fresh approvals. Empty is distinct from
// absent, for undoing the first import into an empty account.
inline bool transfer(Profile::Codec &codec, Profile &data) {
    uint64_t count = data.sets.size();
    if (!codec.number(count) || count > Profile::max_sets) return false;
    auto it = data.sets.begin();
    for (size_t i = 0; i < count; ++i) {
        std::string name = codec.reading ? std::string{} : it->first;
        if (!codec.text(name, 64) || SzpontUI::ProfileIO::trim(name) != name ||
            (codec.reading && !data.sets.try_emplace(name).second)) return false;
        auto &docs = data.sets.at(name);
        uint64_t n = docs.size();
        if (!codec.number(n) || !n || n > SzpontUI::FilePicker::collection_limit) return false;
        docs.resize(n);
        for (auto &doc : docs) if (!codec.text(doc.path, 255, true)) return false;
        if (!codec.reading) ++it;
    }
    data.revision = 1;
    return Profile::Codec{}.process(data);
}
inline bool append(std::string &bytes, Profile data) {
    Profile::Codec codec;
    if (!transfer(codec, data)) return false;
    uint64_t checksum = settings_hash(codec.bytes.data(), codec.bytes.size());
    codec.number(checksum);
    bytes += codec.bytes;
    return true;
}
inline bool consume(std::string_view &tail, Section &out) {
    Profile::Codec codec{std::string(tail.substr(0, Profile::max_bytes + 8)), 0, true};
    Profile data;
    if (!transfer(codec, data)) return false;
    auto checksum = settings_hash(codec.bytes.data(), codec.pos);
    uint64_t expected{};
    if (!codec.number(expected) || expected != checksum) return false;
    tail.remove_prefix(codec.pos);
    out = std::move(data);
    return true;
}

struct Snapshot {
    Native::PickerViewProfile owner;
    Profile profile;
    bool capture() {
        Native::PickerCollectionJournal lock(owner);
        profile = {};
        return lock.resolve(profile) == SzpontUI::ProfileSave::Saved && matches();
    }
    bool matches() const {
        return owner.attached() && Native::PickerJournal::matches(owner.path(), profile.version) &&
            Native::PickerJournal::matches(owner.directory + "/.file-picker-sets-" + std::to_string(owner.account) + ".pending.conf", {});
    }
};

inline bool inspect(Native::CollectedDocument &doc) {
    if (!Move::safe(doc.path) || doc.path == "/") return false;
    auto read = [](const std::string &path, Native::DocumentVersion &v, bool follow) {
        if (int e = v.parent.read(Native::parent_dir(path), -1, follow)) return e;
        if (int e = v.file.read(path, -1, follow)) return e;
        if (!S_ISDIR(v.parent.type) || !S_ISREG(v.file.type) || v.file.multiple) return EINVAL;
        if (access(path.c_str(), R_OK)) return errno;
        Native::PickerIdentity check;
        return !check.read(path, -1, false) && check.same_revision(v.file) ? 0 : EAGAIN;
    };
    return !Native::PickerCollectionImport::inspect(doc.path, doc.approved, read);
}
inline constexpr auto changed = "Document sets or files changed. Refresh the preview and review again.";
inline constexpr auto invalid = "Check set names, paths and limits (16 sets, 128 files per set).";
struct Plan {
    struct Row {
        std::string name, target;
        Profile::Documents docs;
        std::set<std::string> unavailable;
        bool include{}, replace{};
    };
    Snapshot base;
    std::vector<Row> rows;
    bool full{};

    bool preview(const Profile &source, const std::string &from, const std::string &to) {
        if ((!from.empty() || !to.empty()) && (!Move::safe(from) || !Move::safe(to))) return false;
        if (!base.capture()) return false;
        for (const auto &[name, docs] : source.sets) {
            Row row{name, name, {}, {}};
            std::set<std::string> seen;
            for (const auto &original : docs) {
                std::string path = original.path;
                if (!from.empty() && Move::below(path, from)) {
                    if (!Move::safe(path)) return false;
                    path = Native::join_path(to, path.substr(from.size() + (from != "/")));
                    if (!Move::safe(path)) return false;
                }
                if (!seen.insert(path).second) return false;
                Native::CollectedDocument doc{path, {}};
                if (!inspect(doc)) {
                    // Keep a repairable path, never a partial or foreign approval.
                    doc.approved = {};
                    row.unavailable.insert(path);
                }
                row.docs.push_back(std::move(doc));
            }
            rows.push_back(std::move(row));
        }
        return base.matches();
    }

    bool current() const {
        if (!base.matches()) return false;
        for (const auto &row : rows) if (full || row.include) {
            for (const auto &doc : row.docs) {
                Native::CollectedDocument now{doc.path, {}};
                if (inspect(now) ? row.unavailable.count(doc.path) || !Native::CollectionEdit::same(doc, now)
                                 : !row.unavailable.count(doc.path)) return false;
            }
        }
        return base.matches();
    }

    template<class Checkpoint>
    const char *apply(const SzpontSession::FileSnapshot &source, Checkpoint checkpoint) const {
        Native::PickerCollectionJournal lock(base.owner);
        Profile next;
        if (!base.matches() || lock.resolve(next) != SzpontUI::ProfileSave::Saved || next.revision != base.profile.revision ||
            !Native::picker_revision(next.version, base.profile.version) || next.revision == UINT64_MAX) return changed;
        if (full) next.sets.clear();
        std::set<std::string> names;
        for (const auto &row : rows) if (full || row.include) {
            auto &name = full ? row.name : row.target;
            if (!names.insert(name).second || (!full && !row.replace && next.sets.count(name))) return invalid;
            next.sets[name] = row.docs;
        }
        if (!full && names.empty()) return "Select document sets first.";
        ++next.revision;
        Profile::Codec codec;
        if (!codec.process(next)) return invalid;
        if (!source.matches(source.base) || !base.matches()) return changed;
        // The picker intent format describes a single edit. Publish the entire
        // batch in one sibling CAS under both picker locks, after a durable
        // checkpoint. Even a crash immediately after rename is reversible.
        struct Guard { const Plan &plan; const SzpontSession::FileSnapshot &source; Checkpoint &save; } guard{*this, source, checkpoint};
        auto before = [](void *ctx, const file_version_t *) -> int {
            auto &g = *static_cast<Guard *>(ctx);
            return g.source.matches(g.source.base) && g.plan.current() && g.save() && g.plan.current();
        };
        auto path = base.owner.path();
        file_version_t published{};
        if (!settings_replace_in(path.c_str(), codec.bytes.data(), codec.bytes.size(), 0600, &next.version,
                                 &published, before, &guard, &base.owner.pinned))
            return "Cannot save document sets. Check storage and refresh the preview.";
        if (!settings_sync(path.c_str()) || !base.owner.attached() || !Native::PickerJournal::matches(path, published))
            return "Publication uncertain. Check document sets and restore history.";
        return nullptr;
    }
};
} // namespace SettingsTransfer::Picker
