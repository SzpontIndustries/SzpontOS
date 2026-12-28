#pragma once

#include <SzpontUI/Platform/X11Backend.hpp>
#include <SzpontSession/session_settings.h>
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <tuple>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

// Local X11 only. The WM resolves each pair against the reviewed server snapshot.
struct DisplayGroupRequest {
    static constexpr const char *property = "_SZPONT_DISPLAY_GROUP_V1";
    static constexpr uint32_t marker = 0xffffffffu;
    uint64_t fingerprint{};
    uint32_t serial{}, count{};
    struct Selection { uint32_t output, mode; } selections[16]{};
};

class DisplayProfile {
    using DisplayMode = SzpontUI::DisplayMode;
    using DisplayReply = SzpontUI::DisplayReply;
    static constexpr const char *leaf = ".szpontos-display";
    static constexpr const char *header = "SzpontDisplay 3\n";
    static constexpr const char *v2 = "SzpontDisplay 2\n";
    static constexpr size_t limit = 16;
    struct Entry { std::string id, key, topology; };
    std::vector<Entry> entries_;

    static size_t output_length(const std::string &key) {
        if (key.empty() || key.size() >= 1024 || key.find_first_of("\r\n\t\0", 0, 4) != std::string::npos) return 0;
        size_t end = key.size();
        for (int i = 0; i < 11; ++i) {
            auto space = key.rfind(' ', end - 1);
            if (!space || space == std::string::npos || space + 1 == end || end - space > 21) return 0;
            for (size_t j = space + 1; j < end; ++j) if (key[j] < '0' || key[j] > '9') return 0;
            end = space;
        }
        return end;
    }

    bool parse() {
        if (original_.empty()) return true;
        bool old = !original_.compare(0, strlen(v2), v2);
        if (!old && original_.compare(0, strlen(header), header)) {
            if (!output_length(original_)) return false;
            entries_.push_back({"legacy", original_, "-"});
            return true;
        }
        for (size_t pos = strlen(old ? v2 : header); pos < original_.size();) {
            auto end = original_.find('\n', pos), tab = original_.find('\t', pos);
            if (entries_.size() == limit || end == std::string::npos || tab >= end) return false;
            std::string topology = "-"; // Unbound v2 or single-key entry.
            if (!old) {
                topology = original_.substr(pos, tab - pos);
                if (topology != "-" && (topology.empty() || topology.size() > 20 ||
                    topology.find_first_not_of("0123456789") != std::string::npos)) return false;
                pos = tab + 1;
                tab = original_.find('\t', pos);
                if (tab >= end) return false;
            }
            Entry entry{original_.substr(pos, tab - pos), original_.substr(tab + 1, end - tab - 1), topology};
            auto &id = entry.id;
            if (id != "legacy" && (id.size() < 2 || id.size() > 21 || (id[0] != 'E' && id[0] != 'F') ||
                id.find_first_not_of("0123456789", 1) != std::string::npos)) return false;
            if ((id == "legacy" && topology != "-") || !output_length(entry.key)) return false;
            entries_.push_back(std::move(entry));
            pos = end + 1;
        }
        return !entries_.empty();
    }
    std::string home_, original_;
    int dir_{-1};
    file_version_t parent_{}, before_{};

    static bool same_object(const file_version_t &a, const file_version_t &b) {
        return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
    }

    bool attached() const {
        file_version_t now{};
        struct stat st{};
        return !szpont_lversion(home_.c_str(), &now) && same_object(parent_, now) &&
               !fstat(dir_, &st) && S_ISDIR(st.st_mode) && st.st_uid == geteuid();
    }

    static constexpr const char *pending = ".display-pending";
    static constexpr const char *confirmed = ".display-confirmed";
    using Version = file_version_t;
    struct Lock {
        int fd;
        explicit Lock(int dir) : fd(flock(dir, LOCK_EX | LOCK_NB) ? -1 : dir) {}
        ~Lock() { if (fd >= 0) flock(fd, LOCK_UN); }
    };

    // Both possible replacements are durable before the live name changes.
    // A pending record always means undo, even after a successful rename.
    struct Intent {
        unsigned long format{1}, nonce{};
        Version directory{}, base{}, candidate{}, backup{};
        unsigned long checksum{};

        unsigned long digest() const {
            unsigned long hash = 14695981039346656037UL;
            auto bytes = reinterpret_cast<const unsigned char *>(this);
            for (size_t i = 0; i < offsetof(Intent, checksum); ++i)
                hash = (hash ^ bytes[i]) * 1099511628211UL;
            return hash;
        }
        std::string name(char kind) const {
            std::string result = ".display-";
            result += kind;
            for (unsigned i = 0; i < 64; i += 4) result += "0123456789abcdef"[(nonce >> i) & 15];
            return result;
        }
    };

    static bool equal(const Version &a, const Version &b) {
        return (!a.filesystem && !b.filesystem) || (same_object(a, b) && a.changes == b.changes);
    }
    std::string path(const std::string &name) const { return home_ + "/" + name; }
    bool lookup(const std::string &name, Version &version) const {
        if (!szpont_lversion(path(name).c_str(), &version)) return version.filesystem != 0;
        if (errno != ENOENT) return false;
        version = {};
        return true;
    }
    struct Check { std::string name; Version expected; };
    using Checks = std::initializer_list<Check>;
    enum class State { Applied, Unchanged, Conflict, Unknown };

    // Refresh only the directory version on epoch churn. Never rebase a
    // preview or an undo onto a version observed after the operation began.
    template<class Observe>
    bool observe(Observe read) const {
        for (int i = 0; i < 6; ++i) {
            auto epoch = szpont_tree_epoch();
            Version parent{};
            if (epoch && attached() && !fversion(dir_, &parent) && same_object(parent_, parent) &&
                read(parent, epoch) && epoch == szpont_tree_epoch()) return true;
        }
        return false;
    }
    bool check(Checks checks, bool &match) const {
        for (auto &item : checks) {
            Version current{};
            if (!lookup(item.name, current)) return false;
            if (!equal(current, item.expected)) match = false;
        }
        return true;
    }
    bool matches(Checks checks) const {
        bool match;
        return observe([&](Version, unsigned long) { match = true; return check(checks, match); }) && match;
    }

    State publish(const Check &from, const Check &to = {}, Checks guards = {}) const {
        bool attempted = false;
        for (int i = 0; i < 5; ++i) {
            Version source{}, target{}, parent{};
            unsigned long epoch{};
            bool guarded;
            if (!observe([&](Version p, unsigned long e) {
                parent = p;
                epoch = e;
                guarded = true;
                return lookup(from.name, source) && (to.name.empty() || lookup(to.name, target)) &&
                       check(guards, guarded);
            })) return State::Unknown;
            if (!guarded) return State::Conflict;
            if (!source.filesystem && (to.name.empty() || equal(target, from.expected))) return State::Applied;
            if (!equal(source, from.expected) || !equal(target, to.expected)) return State::Conflict;
            if (attempted || i == 4) return State::Unchanged;
            int rc = szpont_publish_sibling(path(from.name).c_str(), to.name.empty() ? nullptr : path(to.name).c_str(),
                &from.expected, to.expected.filesystem ? &to.expected : nullptr, &parent, epoch);
            // Always reconcile BOTH names, including on EIO and on success.
            attempted = !rc || errno != EAGAIN || epoch == szpont_tree_epoch();
        }
        return State::Unknown;
    }

    static bool sync_fd(int fd) {
        int rc;
        do { rc = fsync(fd); } while (rc && errno == EINTR);
        return !rc;
    }
    bool durable(Checks checks) const {
        for (int i = 0; i < 3 && matches(checks); ++i)
            if (sync_fd(dir_)) return matches(checks);
        return false;
    }

    bool stage(const std::string &name, const std::string &data, Version &version) const {
        int fd = openat(dir_, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        size_t pos = 0;
        while (pos < data.size()) {
            auto n = write(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            pos += n;
        }
        bool ok = pos == data.size() && (sync_fd(fd) || sync_fd(fd));
        if (fversion(fd, &version) || !version.filesystem) ok = false;
        return !close(fd) && ok;
    }

    bool read_file(const std::string &name, const Version &expected, std::string &data) const {
        struct stat st{};
        if (lstat(path(name).c_str(), &st) || !S_ISREG(st.st_mode)) return false;
        int fd = openat(dir_, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) return false;
        Version version{};
        bool ok = !fversion(fd, &version) && equal(version, expected) && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
                  st.st_uid == geteuid() && st.st_nlink == 1 && !(st.st_mode & 0022) &&
                  st.st_size >= 0 && st.st_size < off_t(limit * 1070 + 32);
        if (ok) data.resize(st.st_size);
        size_t pos = 0;
        while (ok && pos < data.size()) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = false; break; }
            pos += n;
        }
        return !close(fd) && ok && matches({{name, expected}});
    }

    void discard(const Intent &intent) const {
        if (intent.candidate.filesystem) publish({intent.name('n'), intent.candidate});
        if (intent.backup.filesystem) publish({intent.name('b'), intent.backup});
    }

    // Never remove a pending record before the old name (or its absence)
    // is durable. A crash after the undo rename needs only the directory sync.
    DisplayReply finish(const Intent &intent, const Check &record, DisplayReply result) const {
        const auto next = intent.name('n'), undo = intent.name('b');
        const bool committed = record.name == confirmed;
        const Check other{committed ? pending : confirmed, {}};
        Version live{}, staged{}, backup{};
        bool guarded;
        if (!observe([&](Version, unsigned long) {
            guarded = true;
            return check({record, other}, guarded) && lookup(leaf, live) && lookup(next, staged) && lookup(undo, backup);
        })) return DisplayReply::SyncUncertain;
        if (!guarded || (staged.filesystem && !equal(staged, intent.candidate)) ||
            (backup.filesystem && !equal(backup, intent.backup))) return DisplayReply::ProfileConflict;

        if (equal(live, intent.candidate)) {
            if (staged.filesystem) return DisplayReply::SyncUncertain;
            if (!committed) {
                if (!equal(backup, intent.backup)) return DisplayReply::RollbackFailed;
                State state = backup.filesystem
                    ? publish({undo, backup}, {leaf, live}, {record, other, {next, {}}})
                    : publish({leaf, live}, {}, {record, other, {next, {}}});
                if (state == State::Conflict) return DisplayReply::ProfileConflict;
                if (state == State::Unknown) return DisplayReply::SyncUncertain;
                if (state != State::Applied) return DisplayReply::RollbackFailed;
                live = backup;
                backup = {};
            }
        } else if (same_object(live, intent.candidate)) {
            // An in-place edit is neither our candidate nor a known replacement.
            return DisplayReply::ProfileConflict;
        } else if (committed || (!equal(live, intent.base) && !equal(live, intent.backup))) {
            // Another writer owns the name. Retire only our own journal.
            result = DisplayReply::ProfileConflict;
        }
        if (!durable({record, other, {leaf, live}, {next, staged}, {undo, backup}}))
            return matches({{leaf, live}}) ? DisplayReply::SyncUncertain : DisplayReply::ProfileConflict;
        // Keep the receipt until all remaining staging files are gone. On
        // restart their absence is safe because the decision is durable.
        Checks guards{record, other, {leaf, live}};
        if (staged.filesystem && publish({next, staged}, {}, guards) != State::Applied)
            return DisplayReply::SyncUncertain;
        if (backup.filesystem && publish({undo, backup}, {}, guards) != State::Applied)
            return DisplayReply::SyncUncertain;
        auto removed = publish(record, {}, {other, {leaf, live}, {next, {}}, {undo, {}}});
        if (removed == State::Conflict) return DisplayReply::ProfileConflict;
        if (removed != State::Applied) return DisplayReply::SyncUncertain;
        // Losing only the cleanup sync can resurrect a completed record,
        // never change the decision or require a second profile publication.
        if (!durable({{pending, {}}, {confirmed, {}}, {leaf, live}}) &&
            !matches({{pending, {}}, {confirmed, {}}, {leaf, live}})) return DisplayReply::ProfileConflict;
        return result;
    }

    DisplayReply recover() const {
        Version log{}, done{};
        if (!observe([&](Version, unsigned long) { return lookup(pending, log) && lookup(confirmed, done); }))
            return DisplayReply::SyncUncertain;
        if (!log.filesystem && !done.filesystem) return DisplayReply::Kept;
        if (log.filesystem && done.filesystem) return DisplayReply::SyncUncertain;
        Check record = log.filesystem ? Check{pending, log} : Check{confirmed, done};
        std::string bytes;
        Intent intent;
        if (!read_file(record.name, record.expected, bytes) || bytes.size() != sizeof(intent))
            return DisplayReply::SaveFailed;
        memcpy(&intent, bytes.data(), sizeof(intent));
        if (intent.format != 1 || intent.checksum != intent.digest() || !same_object(intent.directory, parent_) ||
            !intent.candidate.filesystem || bool(intent.base.filesystem) != bool(intent.backup.filesystem) ||
            same_object(intent.candidate, intent.base) || same_object(intent.candidate, intent.backup))
            return DisplayReply::SaveFailed;
        return finish(intent, record, DisplayReply::Kept);
    }

public:
    DisplayProfile() = default;
    DisplayProfile(const DisplayProfile &) = delete;
    ~DisplayProfile() { if (dir_ >= 0) close(dir_); }
    auto revision(const std::string &topology) const {
        return std::make_tuple(before_.filesystem, before_.inode, before_.generation, before_.changes, topology);
    }

    const DisplayMode *preferred(const std::vector<DisplayMode> &modes, const DisplayMode &current,
                                 std::string *unavailable = nullptr) const {
        if (unavailable) unavailable->clear();
        // Newest confirmation wins across all outputs sharing a CRTC.
        for (auto &entry : entries_) {
            if (entry.topology != current.topology_id) continue;
            auto prefix = output_length(entry.key);
            const DisplayMode *peer = nullptr;
            for (auto &mode : modes) {
                if (mode.crtc != current.crtc || mode.monitor_id != entry.id ||
                    entry.key.compare(0, prefix, mode.name)) continue;
                if (mode.key == entry.key) return &mode;
                peer = &mode;
            }
            if (peer) {
                if (unavailable) {
                    // The first two validated fields of a timing key are width and height.
                    auto split = entry.key.find(' ', prefix + 1);
                    *unavailable = peer->name + "  " + entry.key.substr(prefix + 1, split - prefix - 1) + "×" +
                        entry.key.substr(split + 1, entry.key.find(' ', split + 1) - split - 1);
                }
                return nullptr;
            }
        }
        return nullptr;
    }
    bool unchanged() const { return matches({{leaf, before_}, {pending, {}}, {confirmed, {}}}); }
    const file_version_t &directory() const { return parent_; }
    const file_version_t &version() const { return before_; }

    DisplayReply commit_layout(const std::vector<DisplayMode> &snapshot, const std::function<bool()> &valid) {
        if (snapshot.empty() || snapshot.front().topology_id.empty()) return DisplayReply::Rejected;
        const auto &layout = snapshot.front().topology_id;
        std::vector<Entry> next;
        for (const auto &m : snapshot) {
            if (!m.current) continue;
            if (m.topology_id != layout || m.outputs.empty() || m.monitor_id.empty() || !output_length(m.key))
                return DisplayReply::Rejected;
            if (m.output == m.outputs.front()) next.push_back({m.monitor_id, m.key, layout});
        }
        if (next.empty()) return DisplayReply::Rejected;
        for (const auto &entry : entries_) if (entry.topology != layout) next.push_back(entry);
        // Never evict a different dock's preferences to make room for a repair.
        if (next.size() > limit) return DisplayReply::SaveFailed;
        entries_.swap(next);
        // Even an identical safe-login approval needs a durable receipt: a
        // previous writer may have left the visible name unsynchronized.
        auto result = save(valid, true);
        if (result != DisplayReply::Kept) entries_.swap(next);
        return result;
    }

    DisplayReply capture() {
        auto home = getenv("HOME");
        if (session_system_only() || !home || *home != '/' || strlen(home) + sizeof("/.display-n0000000000000000") > 256)
            return DisplayReply::SaveFailed;
        home_ = home;
        dir_ = open(home, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dir_ < 0 || fversion(dir_, &parent_) || !attached()) return DisplayReply::SaveFailed;
        Lock lock(dir_);
        if (lock.fd < 0) return DisplayReply::ProfileConflict;
        auto recovery = recover();
        if (recovery != DisplayReply::Kept) return recovery;
        if (!lookup(leaf, before_) || (before_.filesystem && !read_file(leaf, before_, original_)) || !parse())
            return DisplayReply::SaveFailed;
        return unchanged() ? DisplayReply::Kept : DisplayReply::ProfileConflict;
    }

    bool migrate(const std::vector<DisplayMode> &modes, const std::function<bool()> &valid) {
        // Bind old approvals once, only on the original connector with the
        // exact timings. Preserve entries for devices that are still absent.
        bool changed = false;
        for (auto &entry : entries_) {
            if (entry.topology != "-") continue;
            for (auto &m : modes) {
                if (m.key != entry.key || (entry.id != "legacy" && entry.id != m.monitor_id)) continue;
                entry.id = m.monitor_id;
                entry.topology = m.topology_id;
                changed = true;
                break;
            }
        }
        return !changed || save(valid) == DisplayReply::Kept;
    }

    DisplayReply commit(const DisplayMode &mode, const std::vector<DisplayMode> &snapshot,
                        const std::function<bool()> &valid) {
        return commit_group({mode}, snapshot, valid);
    }

    DisplayReply commit_group(const std::vector<DisplayMode> &targets, const std::vector<DisplayMode> &snapshot,
                              const std::function<bool()> &valid) {
        if (targets.empty() || targets.size() > limit) return DisplayReply::Rejected;
        // Build one ordered profile and publish it under a single journal intent.
        std::vector<Entry> next;
        for (const auto &mode : targets) {
            if (!output_length(mode.key) || mode.monitor_id.empty() || mode.topology_id.empty()) return DisplayReply::SaveFailed;
            next.push_back({mode.monitor_id, mode.key, mode.topology_id});
        }
        for (const auto &entry : entries_) {
            bool replaced = std::any_of(snapshot.begin(), snapshot.end(), [&](const DisplayMode &peer) {
                if (!peer.current || (entry.topology != "-" && entry.topology != peer.topology_id) ||
                    (entry.id != peer.monitor_id && entry.id != "legacy") ||
                    entry.key.compare(0, output_length(entry.key), peer.name)) return false;
                return std::any_of(targets.begin(), targets.end(), [&](auto &m) { return m.crtc == peer.crtc; });
            });
            if (!replaced) next.push_back(entry);
        }
        // Preserve skipped outputs even when the account has filled all slots.
        while (next.size() > limit) {
            auto oldest = std::find_if(next.rbegin(), next.rend(), [&](auto &entry) {
                return entry.topology != targets.front().topology_id && entry.topology != "-";
            });
            if (oldest == next.rend()) return DisplayReply::SaveFailed;
            next.erase(std::prev(oldest.base()));
        }
        entries_.swap(next);
        auto result = save(valid);
        if (result != DisplayReply::Kept) entries_.swap(next);
        return result;
    }

private:
    DisplayReply replace(const std::string &data, const std::function<bool()> &valid) {
        Intent intent;
        intent.directory = parent_;
        intent.base = before_;
        if (getentropy(&intent.nonce, sizeof(intent.nonce))) return DisplayReply::SaveFailed;
        const auto next = intent.name('n'), undo = intent.name('b'), temp = intent.name('j');
        Version journal{};
        if (!stage(next, data, intent.candidate) || (before_.filesystem && !stage(undo, original_, intent.backup))) {
            discard(intent);
            return DisplayReply::SaveFailed;
        }
        intent.checksum = intent.digest();
        if (!stage(temp, std::string(reinterpret_cast<const char *>(&intent), sizeof(intent)), journal)) {
            if (journal.filesystem) publish({temp, journal});
            discard(intent);
            return DisplayReply::SaveFailed;
        }
        Check record{pending, journal}, old{leaf, before_}, candidate{next, intent.candidate},
              backup{undo, intent.backup}, no_commit{confirmed, {}};
        auto state = publish({temp, journal}, {pending, {}}, {old, candidate, backup, no_commit});
        if (state != State::Applied) {
            if (matches({{temp, journal}, {pending, {}}, no_commit})) {
                publish({temp, journal});
                discard(intent);
            }
            if (state == State::Unknown) return DisplayReply::SyncUncertain;
            return state == State::Conflict ? DisplayReply::ProfileConflict : DisplayReply::SaveFailed;
        }
        if (!durable({record, old, candidate, backup, no_commit}))
            return finish(intent, record, DisplayReply::SyncUncertain);
        if (!valid()) return finish(intent, record, DisplayReply::Rejected);
        state = publish(candidate, old, {record, backup, no_commit});
        if (state != State::Applied)
            return finish(intent, record, state == State::Conflict ? DisplayReply::ProfileConflict :
                          state == State::Unknown ? DisplayReply::SyncUncertain : DisplayReply::SaveFailed);

        Check live{leaf, intent.candidate}, consumed{next, {}};
        if (!durable({record, live, consumed, backup, no_commit}))
            return finish(intent, record, DisplayReply::SyncUncertain);
        if (!valid()) return finish(intent, record, DisplayReply::Rejected);
        // The decision changes only after X11 and the installed version have
        // both been verified. Never replay the profile rename to retry fsync.
        state = publish(record, no_commit, {live, consumed, backup});
        if (state == State::Unknown) return DisplayReply::SyncUncertain;
        if (state == State::Conflict) return DisplayReply::ProfileConflict;
        if (state == State::Unchanged) return finish(intent, record, DisplayReply::SaveFailed);
        auto result = finish(intent, {confirmed, journal}, DisplayReply::Kept);
        if (result == DisplayReply::Kept) before_ = intent.candidate;
        return result;
    }

    DisplayReply save(const std::function<bool()> &valid, bool force_write = false) {
        Lock lock(dir_);
        if (lock.fd < 0 || !unchanged()) return DisplayReply::ProfileConflict;
        std::string data = header;
        for (auto &entry : entries_) data += entry.topology + "\t" + entry.id + "\t" + entry.key + "\n";
        if (!force_write && data == original_) {
            if (!valid()) return DisplayReply::Rejected;
            return unchanged() ? DisplayReply::Kept : DisplayReply::ProfileConflict;
        }
        auto result = replace(data, valid);
        if (result == DisplayReply::Kept) original_ = std::move(data);
        return result;
    }
};

} // namespace SzpontDesktop
