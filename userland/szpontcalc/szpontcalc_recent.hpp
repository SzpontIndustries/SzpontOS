/* Private, per-account SzpontCalc worksheet history.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_relocation.hpp"
#include <algorithm>

namespace CalcDocument {

struct Recent {
    struct Entry {
        Target target;
        bool pinned{};
    };
    enum class Change { Read, Remember, Pin, Unpin, Remove, Disable, Enable };
    static constexpr size_t limit = 24;
    std::vector<Entry> entries;
    bool enabled = true;
    Target pending{};
    using Repair = std::function<std::string(Recent &, Target &, int)>;

    static bool remember(const Target &target, const Target &from = {}) {
        Recent latest;
        return latest.update(Change::Remember, target, from).empty();
    }

    // Serialize read-modify-publish on a stable sibling, never on the inode
    // replaced by save_sheet. No UI or worksheet parsing under this lock.
    std::string update(Change change = Change::Read, const Target &target = {}, const Target &from = {},
                       const Repair &repair = {}, SavePlan *plan = nullptr) {
        const char *home = std::getenv("HOME");
        const char *unavailable = Msg::cannot_access_private_worksheet_history();
        if (!home || *home != '/') return unavailable;
        std::string dir = std::string(home) + "/.szpontcalc";
        if (mkdir(dir.c_str(), 0700) && errno != EEXIST) return failure(errno);
        Descriptor parent(open(dir.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        Target file{dir + "/recent", {}, std::nullopt};
        struct stat st{};
        if (parent.fd < 0 || fstat(parent.fd, &st) || st.st_uid != geteuid() ||
            (st.st_mode & 07777) != 0700 || fversion(parent.fd, &file.parent)) return unavailable;
        Descriptor lock(openat(parent.fd, "recent.lock", (plan ? 0 : O_CREAT) | O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600));
        auto private_file = [&] {
            return S_ISREG(st.st_mode) && st.st_uid == geteuid() && st.st_nlink == 1 && (st.st_mode & 07777) == 0600;
        };
        if (lock.fd < 0) {
            if (!plan || errno != ENOENT) return failure(errno);
            auto error = plan->add(parent.fd, file.parent, 0);
            if (!error.empty()) return error;
        } else {
            if (fstat(lock.fd, &st) || !private_file()) return unavailable;
            while (flock(lock.fd, LOCK_EX)) if (errno != EINTR) return unavailable;
        }
        file_version_t id{};
        if (szpont_lversion(dir.c_str(), &id) || !same(id, file.parent)) return unavailable;
        entries.clear();
        enabled = true;
        if (!szpont_lversion(file.path.c_str(), &id)) {
            file.version = id;
            std::string bytes;
            if (lstat(file.path.c_str(), &st) || !private_file() || !read_sheet(file, bytes, 128 * 1024).empty())
                return unavailable;
            if (!decode(bytes)) return Msg::invalid_worksheet_history_registry_left();
        } else if (errno != ENOENT) return unavailable;

        pending = {dir + "/relocation", file.parent, std::nullopt};
        if (!szpont_lversion(pending.path.c_str(), &id)) {
            if (lstat(pending.path.c_str(), &st) || !private_file()) return Msg::unsafe_project_journal();
            pending.version = id;
        } else if (errno != ENOENT) return unavailable;
        if (repair) return repair(*this, file, parent.fd);
        if (pending.version && change != Change::Read)
            return Msg::finish_the_pending_project_repair();
        if (change == Change::Read || (!enabled && change != Change::Enable)) return {};
        if (change == Change::Disable || change == Change::Enable) {
            enabled = change == Change::Enable;
            if (!enabled) entries.clear();
        } else if (change == Change::Remember) {
            if (!plan && (!valid(target) || !current(target))) return Msg::worksheet_changed_before_history_update();
            bool pinned = false;
            if (from.version && from.path != target.path) {
                auto old = find(from.path);
                if (old != entries.end() && matches(old->target, from)) {
                    pinned = old->pinned;
                    entries.erase(old);
                }
            }
            auto existing = find(target.path);
            if (existing != entries.end()) {
                pinned |= existing->pinned;
                entries.erase(existing);
            }
            entries.insert(entries.begin(), {target, pinned});
            if (plan && !target.version) entries.front().target.version.emplace();
            if (entries.size() > limit) {
                auto last = entries.end();
                do { --last; } while (last->pinned);
                entries.erase(last);
            }
        } else {
            auto item = find(target.path);
            if (item == entries.end() || !matches(item->target, target)) return Msg::history_changed_reopen_recent();
            if (change == Change::Remove) entries.erase(item);
            else {
                if (change == Change::Pin && !item->pinned && pins() >= limit / 2)
                    return Msg::pin_limit_reached_unpin_another();
                item->pinned = change == Change::Pin;
            }
        }
        if (plan) return plan->add(parent.fd, file.parent, encode().size());
        return publish(file);
    }

    std::string publish(Target &file) const {
        bool published = false;
        Descriptor staged(-1);
        return save_sheet(file, encode(), published, &staged);
    }

private:
    size_t pins() const {
        return std::count_if(entries.begin(), entries.end(), [](const Entry &e) { return e.pinned; });
    }
    std::vector<Entry>::iterator find(const std::string &path) {
        return std::find_if(entries.begin(), entries.end(), [&](const Entry &e) { return e.target.path == path; });
    }
    static bool matches(const Target &a, const Target &b) {
        return b.version && same(a.parent, b.parent) && same(*a.version, *b.version) &&
               a.version->changes == b.version->changes;
    }
    static bool valid(const Target &t) {
        return t.version && t.version->filesystem && t.parent.filesystem && !t.path.empty() &&
               t.path.front() == '/' && t.path.size() <= 4096 && t.path.find('\0') == std::string::npos &&
               SzpontUI::Utf8::valid(t.path);
    }

    // LP64 length-prefixed locations only; no expressions or draft contents.
    std::string encode() const {
        std::string bytes = "SZCREC01";
        auto put = [&](unsigned long n) { bytes.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
        auto version = [&](file_version_t v) { put(v.filesystem); put(v.inode); put(v.generation); put(v.changes); };
        put(enabled);
        put(entries.size());
        for (const auto &entry : entries) {
            put(entry.pinned);
            version(entry.target.parent);
            version(*entry.target.version);
            put(entry.target.path.size());
            bytes += entry.target.path;
        }
        return bytes;
    }

    bool decode(const std::string &bytes) {
        if (bytes.compare(0, 8, "SZCREC01")) return false;
        size_t pos = 8;
        auto get = [&](unsigned long &n) {
            if (bytes.size() - pos < sizeof(n)) return false;
            std::memcpy(&n, bytes.data() + pos, sizeof(n));
            pos += sizeof(n);
            return true;
        };
        auto version = [&](file_version_t &v) {
            return get(v.filesystem) && get(v.inode) && get(v.generation) && get(v.changes);
        };
        size_t active, count;
        if (!get(active) || active > 1 || !get(count) || count > limit || (!active && count)) return false;
        enabled = active;
        for (size_t i = 0; i < count; ++i) {
            Target t{};
            size_t pinned, length;
            if (!get(pinned) || pinned > 1 || !version(t.parent) || !version(t.version.emplace()) ||
                !get(length) || length > 4096 || length > bytes.size() - pos) return false;
            t.path.assign(bytes, pos, length);
            pos += length;
            if (!valid(t) || find(t.path) != entries.end()) return false;
            entries.push_back({std::move(t), pinned != 0});
        }
        return pos == bytes.size() && pins() <= limit / 2;
    }
};
} // namespace CalcDocument
