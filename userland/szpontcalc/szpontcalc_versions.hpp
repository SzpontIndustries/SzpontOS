/* Saved worksheet lineage, independent of recovery and row undo.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_recovery.hpp"
#include <ctime>

namespace CalcDocument {

class Versions {
public:
    struct Entry {
        file_version_t before{}, after{};
        size_t saved{};
        std::string bytes;
    };

    // Each replacement is an edge, newest first. A rename keeps its identity,
    // a hard-link split branches, and a failed publication has no reachable
    // successor. Never look up a predecessor by pathname or row similarity.
    std::string list(const Target &source, std::vector<Entry> &out) {
        auto error = load();
        if (!error.empty()) return error;
        if (!current(source)) return failure(EAGAIN);
        auto head = *source.version;
        for (auto &entry : entries_) {
            if (!same(entry.after, head)) continue;
            head = entry.before;
            out.push_back(std::move(entry));
        }
        return {};
    }

    std::string plan_add(SavePlan &plan, const Target &source, std::string bytes) {
        auto error = load();
        if (!error.empty()) return error;
        if (!current(source)) return failure(EAGAIN);
        entries_.insert(entries_.begin(), {*source.version, {}, static_cast<size_t>(std::time(nullptr)),
                                           std::move(bytes)});
        return prepare(plan);
    }

    // The deleted head's original bytes are unavailable. Fork its last
    // verified predecessor without claiming reconstructed rows were on disk.
    std::string plan_inherit(SavePlan &plan, const file_version_t &head) {
        auto error = load();
        if (!error.empty()) return error;
        for (const auto &entry : entries_) {
            if (!same(entry.after, head)) continue;
            auto branch = entry;
            entries_.insert(entries_.begin(), std::move(branch));
            return prepare(plan);
        }
        return {};
    }

    std::string store(const file_version_t &next) {
        if (!prepared_) return {};
        entries_.front().after = next;
        bool published;
        auto error = save_sheet(file_, encode(), published, &lease_);
        return error.empty() ? error : Msg::version_history() + error;
    }

private:
    bool prepared_{};
    std::string prepare(SavePlan &plan) {
        prepared_ = true;
        // The new inode's identity occupies four fixed-width fields. The
        // retained bytes and bounded older lineage share one staging file.
        return plan.add(file_, encode().size());
    }

    std::string encode() const {
        std::string data = "SZCV0001";
        auto put = [&](size_t n) { data.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
        auto identity = [&](const file_version_t &id) {
            put(id.filesystem); put(id.inode); put(id.generation); put(id.changes);
        };
        put(geteuid());
        size_t count = 0;
        for (const auto &entry : entries_) {
            if (++count > limit || data.size() + 11 * sizeof(size_t) + entry.bytes.size() > budget) break;
            identity(entry.before);
            identity(entry.after);
            put(entry.saved);
            put(entry.bytes.size());
            data += entry.bytes;
        }
        put(HistoryCodec::checksum(data));
        return data;
    }

    static constexpr size_t budget = 8 * max_bytes, limit = 48;
    Target file_{};
    Descriptor lease_{-1};
    std::vector<Entry> entries_;

    std::string load() {
        const auto home = std::getenv("HOME");
        if (!home || *home != '/') return Msg::no_account_home_use_save();
        auto dir = std::string(home) + "/.szpontcalc";
        if (mkdir(dir.c_str(), 0700) && errno != EEXIST) return failure(errno);
        Descriptor parent(open(dir.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        struct stat st{};
        if (parent.fd < 0 || fstat(parent.fd, &st) || fversion(parent.fd, &file_.parent)) return failure(errno);
        if (st.st_uid != geteuid() || (st.st_mode & 07777) != 0700) return failure(EPERM);
        file_.path = dir + "/versions";
        // First creation uses publish-if-absent. Subsequent writes transfer
        // the exclusive lease to the staged archive before replacing it.
        lease_ = Descriptor(openat(parent.fd, "versions", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (lease_.fd < 0) return errno == ENOENT ? std::string{} : failure(errno);
        file_version_t id{};
        if (fstat(lease_.fd, &st) || fversion(lease_.fd, &id)) return failure(errno);
        if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
            (st.st_mode & 07777) != 0600) return failure(EPERM);
        if (flock(lease_.fd, LOCK_EX | LOCK_NB)) return Msg::archive_busy_retry();
        file_.version = id;
        std::string data;
        auto error = read_sheet(file_, data, budget);
        if (!error.empty()) return error;
        if (!decode(data)) return Msg::damaged_archive_original_kept_use();
        return {};
    }

    bool decode(const std::string &data) {
        if (data.size() < 24 || data.compare(0, 8, "SZCV0001")) return false;
        size_t pos = 8, end = data.size() - sizeof(size_t);
        auto get = [&] {
            size_t n;
            std::memcpy(&n, data.data() + pos, sizeof(n));
            pos += sizeof(n);
            return n;
        };
        if (get() != geteuid()) return false;
        auto identity = [&](file_version_t &id) {
            id.filesystem = get(); id.inode = get(); id.generation = get(); id.changes = get();
            return id.filesystem != 0;
        };
        while (pos < end) {
            if (entries_.size() == limit || end - pos < 10 * sizeof(size_t)) return false;
            Entry entry;
            if (!identity(entry.before) || !identity(entry.after) || same(entry.before, entry.after)) return false;
            entry.saved = get();
            auto length = get();
            if (!length || length > max_bytes || length > end - pos) return false;
            entry.bytes.assign(data, pos, length);
            pos += length;
            entries_.push_back(std::move(entry));
        }
        return !entries_.empty() && get() == HistoryCodec::checksum(std::string_view(data).substr(0, end));
    }
};
} // namespace CalcDocument
