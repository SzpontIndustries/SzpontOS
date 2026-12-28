#pragma once

#include "ViewerLocale.hpp"

#include "ViewerPreferences.hpp"
#include <optional>

namespace SzpontView {

// The defaults lock serializes the whole transaction, including recovery. No
// pathname from the journal is ever used as a publication or deletion target.
class ViewerPreferencesJournal {
    using File = SzpontUI::ProfileIO::ProfileFile;
    using Read = SzpontUI::ProfileRead;
    using Save = SzpontUI::ProfileSave;
    using Profile = ViewerProfile;
    using Action = DefaultsAction;
    const std::string root = SzpontUI::ProfileIO::profile_directory();
    const std::string name = Profile::name(), stage = name + "-prepared", journal = name + "-intent";
    const std::string path = root + "/" + journal + ".conf";
    file_version_t parent{}, base{}, prepared{}, record{};
    Profile::Record bytes{};

    // Fixed fields (no struct padding), bound to both the account and directory.
    std::string encode() const {
        std::string data("SVD1");
        auto put = [&](auto v) { data.append(reinterpret_cast<const char *>(&v), sizeof v); };
        put(uint32_t(getuid()));
        for (auto v : {parent, base, prepared}) {
            put(v.filesystem); put(v.inode); put(v.generation); put(v.changes);
        }
        put(bytes);
        put(uint32_t(crc32(0, reinterpret_cast<const unsigned char *>(data.data()), data.size())));
        return data;
    }

    bool decode(int fd, ViewerPreferences &desired) {
        off_t size;
        std::string data(encode().size(), '\0');
        if (!Profile::private_file(fd, record, size) || size != off_t(data.size()) ||
            !Profile::read_bytes(fd, reinterpret_cast<unsigned char *>(data.data()), data.size())) return false;
        size_t pos = 8;
        auto get = [&](auto &v) { memcpy(&v, data.data() + pos, sizeof v); pos += sizeof v; };
        for (auto *v : {&parent, &base, &prepared}) {
            get(v->filesystem); get(v->inode); get(v->generation); get(v->changes);
        }
        get(bytes);
        return parent.filesystem && prepared.filesystem && !Profile::same(base, prepared) &&
               (base.filesystem || Profile::exact(base, {})) && data == encode() && Profile::decode(bytes, desired);
    }

    bool attached() const {
        file_version_t dir{};
        return !szpont_lversion(root.c_str(), &dir) && Profile::same(dir, parent);
    }

    bool sync() const {
        int fd = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return false;
        file_version_t dir{};
        bool ok = !fversion(fd, &dir) && Profile::same(dir, parent) && !fsync(fd);
        return !close(fd) && ok && attached();
    }

    bool observe(File &target) {
        Profile current;
        auto state = SzpontUI::ProfileIO::snapshot(target, current, Profile::load);
        if ((state != Read::Loaded && state != Read::Missing) || !attached()) return false;
        current.directory = parent;
        actual = current;
        return true;
    }

    // Only refresh the tree epoch and directory change counter. Never rebase
    // an operation on another writer's target, intent or prepared inode.
    bool change(const std::string &source, const char *destination, const file_version_t &token) const {
        for (int i = 0; i < 4; ++i) {
            auto epoch = szpont_tree_epoch();
            file_version_t dir{}, intent{};
            if (szpont_lversion(root.c_str(), &dir) || !Profile::same(dir, parent) ||
                szpont_lversion(path.c_str(), &intent) || !Profile::exact(intent, record)) return false;
            if (!szpont_publish_sibling(source.c_str(), destination, &token,
                                        destination && base.filesystem ? &base : nullptr, &dir, epoch)) return true;
            if (errno != EAGAIN) break;
        }
        return false;
    }

    bool matches(const Profile &p) const {
        return Profile::exact(p.version, prepared) && !p.damaged && Profile::encode(p.values) == bytes;
    }

    std::string resolve(File &target, bool discard) {
        const auto source = root + "/" + stage + ".conf";
        if (!discard && Profile::exact(actual->version, base)) {
            File staged(stage);
            Profile check;
            if (staged.open_locked(false) != Read::Loaded ||
                SzpontUI::ProfileIO::snapshot(staged, check, Profile::load) != Read::Loaded || !matches(check))
                return tr("Prepared defaults missing or changed");
            if (!sync()) return tr("Defaults intent not synced");
            // A late error may mean installed. Always classify by observation.
            change(source, (root + "/" + name + ".conf").c_str(), prepared);
            if (!observe(target)) return tr("Defaults publication unconfirmed");
            if (Profile::exact(actual->version, base)) return tr("Defaults publication pending");
        }
        if (!discard && !matches(*actual)) return tr("Defaults changed elsewhere; pending save blocked");
        auto winner = actual->version;
        if (!sync()) return tr("Defaults storage sync failed");
        if (!observe(target) || !Profile::exact(actual->version, winner)) return tr("Defaults changed during sync");
        // Discard never rolls back a published file or deletes a replacement.
        if (discard && !matches(*actual)) change(source, nullptr, prepared);
        if (!change(path, nullptr, record)) return tr("Cannot retire defaults intent");
        pending->cleanup = true;
        if (!sync()) return tr("Defaults journal cleanup not synced");
        pending.reset();
        return {};
    }

    std::string prepare(File &target, File &guard, ViewerPreferences desired) {
        base = actual->version;
        bytes = Profile::encode(desired);
        std::string error;
        {
            File staged(stage);
            if (staged.open_locked(true) != Read::Loaded) return tr("Cannot lock prepared defaults");
            Profile old;
            auto state = SzpontUI::ProfileIO::snapshot(staged, old, Profile::load);
            if ((state != Read::Loaded && state != Read::Missing) || old.damaged || !attached())
                return tr("Unsafe defaults staging file");
            auto result = staged.publish([&](FILE *out) {
                return fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
            }, {}, error, [&](int fd, const std::string &) {
                Profile check;
                if (!Profile::load(fd, check)) return false;
                prepared = check.version;
                return matches(check);
            });
            if (result != Save::Saved) return tr("Could not durably prepare defaults");
        }
        if (!observe(target) || !Profile::exact(actual->version, base)) return tr("Defaults changed while preparing");
        const auto data = encode();
        auto result = guard.publish([&](FILE *out) {
            return fwrite(data.data(), 1, data.size(), out) == data.size();
        }, {}, error, [&](int fd, const std::string &) {
            off_t size;
            std::string check(data.size(), '\0');
            return Profile::private_file(fd, record, size) && size == off_t(data.size()) &&
                   Profile::read_bytes(fd, reinterpret_cast<unsigned char *>(check.data()), check.size()) && check == data;
        });
        if (result == Save::Failed || result == Save::Conflict) return tr("Could not record defaults intent");
        pending = DefaultsPending{parent, record, desired};
        if (result != Save::Saved) return tr("Defaults intent durability unconfirmed");
        return resolve(target, false);
    }

public:
    std::optional<Profile> actual;
    std::optional<DefaultsPending> pending;
    std::string error;

    // UI-side probe: never wait for a publisher or replay its intent. The
    // settings coordinator covers multi-file imports; the intent and exact
    // target versions bracket a single viewer publication.
    void poll(const Profile &known, bool force) {
        SzpontUI::ProfileIO::CommittedRead account;
        error = tr("Account settings busy or awaiting repair");
        if (!account.begin()) return;
        auto clear = [&] {
            file_version_t intent{};
            return szpont_lversion(path.c_str(), &intent) && errno == ENOENT;
        };
        error = tr("Pending viewer defaults · Reload to review");
        if (!clear()) return;
        const auto target = root + "/" + name + ".conf";
        Profile next;
        next.directory = account.versions()[0];
        error = tr("Cannot verify viewer defaults · Reload to review");
        if (szpont_lversion(target.c_str(), &next.version)) {
            if (errno != ENOENT) return;
            next.version = {};
        } else if (!next.version.filesystem) return;
        if (!force && Profile::same(next.directory, known.directory) && Profile::exact(next.version, known.version)) {
            error.clear();
            return;
        }
        if (next.version.filesystem) {
            int fd = open(target.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
            if (fd < 0) return;
            auto expected = next.version;
            bool ok = Profile::load(fd, next);
            file_version_t now{};
            if (close(fd) || !ok || !Profile::exact(expected, next.version) ||
                szpont_lversion(target.c_str(), &now) || !Profile::exact(now, expected)) return;
        }
        if (!clear() || !account.stable()) return;
        actual = next;
        error.clear();
    }

    std::string run(Action action, const Profile &expected, ViewerPreferences desired,
                    const std::optional<DefaultsPending> &previous, bool force = false) {
        if (action == Action::Observe) {
            poll(expected, force);
            return error;
        }
        bool read = action == Action::Reload || action == Action::Start;
        bool saving = action == Action::Save || action == Action::Reset;
        pending = previous;
        SzpontUI::ProfileIO::CommittedRead account;
        if (!account.begin()) return tr("Account settings busy or awaiting repair");
        File target(name), guard(journal);
        auto state = target.open_locked(!read);
        if (state == Read::Missing && !previous) { actual.emplace(); return {}; }
        if (state != Read::Loaded || szpont_lversion(root.c_str(), &parent) || !parent.filesystem ||
            (previous && action != Action::Reload && !Profile::same(previous->directory, parent)) ||
            (saving && expected.directory.filesystem && !Profile::same(expected.directory, parent)))
            return tr("Viewer profile directory changed or unavailable");
        const auto directory = parent;
        if (guard.open_locked(!read) != Read::Loaded || !observe(target)) return tr("Cannot read private viewer defaults");
        ViewerPreferences wanted;
        state = guard.snapshot([&](int fd, const std::string &) { return decode(fd, wanted); });
        if (state == Read::Loaded) {
            if (!Profile::same(directory, parent) || !attached()) return tr("Defaults intent belongs to another directory");
            if (previous && previous->cleanup && !read) return tr("New defaults intent found; reload to review");
            if (previous && !Profile::exact(previous->record, record) && action != Action::Reload)
                return tr("Defaults intent changed; reload before continuing");
            if (saving) return tr("Another defaults save is pending; reload to review");
            pending = DefaultsPending{parent, record, wanted};
            if (read) return tr("Unresolved defaults publication");
            if (action == Action::Discard && !previous) return tr("Reload before discarding defaults");
            return resolve(target, action == Action::Discard);
        }
        if (state != Read::Missing) return tr("Invalid or unreadable defaults intent");
        if (previous) {
            if (Profile::same(previous->directory, parent) && !sync()) return tr("Defaults journal sync failed");
            pending.reset();
            return {};
        }
        if (!saving) return {};
        if (!Profile::exact(expected.version, actual->version) || (actual->damaged && action != Action::Reset))
            return tr("Viewer defaults changed or damaged");
        return prepare(target, guard, action == Action::Reset ? ViewerPreferences{} : desired);
    }
};

} // namespace SzpontView
