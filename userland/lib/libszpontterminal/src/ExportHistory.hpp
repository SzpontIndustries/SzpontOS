#pragma once

#include "ExportJournal.hpp"
#include "TerminalDocumentOpen.hpp"
#include <algorithm>
#include <vector>
#include <time.h>

namespace SzpontTerminal {

// Serialized under the recovery lock. No terminal contents or search queries.
class ExportHistory {
public:
    using Kind = ExportJournal::Kind;
    struct Entry {
        Kind kind{};
        time_t saved{};
        file_version_t document{}, parent{};
        char path[256]{};

        std::string label() const {
            const char *types[] = {"Export", "Selection", "History", "Matches", "Command", "xdg-open positions"};
            struct tm local{};
            char date[32] = "Unknown time";
            if (localtime_r(&saved, &local)) strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &local);
            return std::string(types[unsigned(kind)]) + " · " + date;
        }
    };

private:
    static constexpr size_t limit = 10;
    static constexpr unsigned long magic = 0x535A544849530001UL;
    struct LegacyData {
        unsigned long header{magic}, disabled{}, count{};
        Entry entries[limit]{};
        unsigned long checksum{};
    };
    struct Data {
        unsigned long header{magic + 1}, disabled{}, count{};
        Entry entries[limit]{};
        char operations[limit][13]{};
        unsigned long checksum{};
    } data_;
    struct Pending {
        std::string id;
        file_version_t manifest;
        Entry entry;
    };
    std::vector<Pending> pending_;
    file_version_t revision_{};
    bool observed_absent_{};

    static bool valid_path(const std::string &path) {
        return !path.empty() && path.size() < 256 && path.front() == '/' && path.back() != '/' &&
               path.find("//") == path.npos && (path + "/").find("/../") == path.npos &&
               (path + "/").find("/./") == path.npos && DocumentOpen::printable(path);
    }

public:
    size_t size() const { return data_.count; }
    bool enabled() const { return !data_.disabled; }
    size_t total() const { return size() + pending_.size(); }
    size_t waiting() const { return pending_.size(); }
    const Entry &operator[](size_t index) const {
        return index < size() ? data_.entries[index] : pending_[index - size()].entry;
    }

    int collect(ExportJournal &journal) {
        pending_.clear();
        int error = journal.scan([&](const std::string &id, const ExportJournal::Record &r, const file_version_t &token) {
            if (r.outcome != ExportJournal::Outcome::HistoryPending || !valid_path(r.path)) return;
            Entry e{r.kind(), time_t(r.owner), r.staged, r.parent};
            std::strcpy(e.path, r.path);
            pending_.push_back({id, token, e});
        });
        std::sort(pending_.begin(), pending_.end(), [](const Pending &a, const Pending &b) {
            return a.entry.saved != b.entry.saved ? a.entry.saved < b.entry.saved : a.id < b.id;
        });
        return error;
    }

    int load(ExportJournal &journal) {
        Data next{};
        int rc = journal.read_private("history", next, revision_);
        if (rc == EINVAL) {
            LegacyData old{};
            rc = journal.read_private("history", old, revision_);
            if (!rc) {
                if (old.header != magic) return EINVAL;
                next.count = old.count;
                next.disabled = old.disabled;
                std::copy_n(old.entries, limit, next.entries);
            }
        }
        if (rc == ENOENT && !revision_.filesystem) {
            observed_absent_ = true;
            data_ = {};
            return 0;
        }
        if (rc) return rc;
        if (observed_absent_) return EAGAIN;
        if (next.header != magic + 1 || next.count > limit || next.disabled > 1 || (next.disabled && next.count)) return EINVAL;
        for (size_t i = 0; i < next.count; ++i) {
            const auto &e = next.entries[i];
            if (next.operations[i][12] || (next.operations[i][0] && !ExportJournal::valid_id(next.operations[i]))) return EINVAL;
            if (e.kind > Kind::Positions || !e.document.filesystem || !e.parent.filesystem ||
                e.path[255] || !valid_path(e.path)) return EINVAL;
        }
        data_ = next;
        return 0;
    }

    int save(ExportJournal &journal) {
        if (int rc = journal.write_private("history", data_, revision_)) return rc;
        observed_absent_ = false;
        return 0;
    }

    void remove(size_t index) {
        for (size_t i = index + 1; i < size(); ++i) {
            data_.entries[i - 1] = data_.entries[i];
            std::strcpy(data_.operations[i - 1], data_.operations[i]);
        }
        data_.entries[--data_.count] = {};
        std::memset(data_.operations[size()], 0, 13);
    }

    void reset(bool remember) {
        data_ = {};
        data_.disabled = !remember;
    }

    int remember(ExportJournal &journal, const std::string &id, const ExportJournal::Record &record) {
        if (record.outcome != ExportJournal::Outcome::HistoryPending || !ExportJournal::valid_id(id)) return EINVAL;
        if (int rc = load(journal)) return rc;
        if (!enabled()) return 0;
        if (!valid_path(record.path)) return EINVAL;
        // Check the independent document again after checkpoint I/O. Neither
        // the original inode under another name nor a later replacement counts.
        if (record.split()) {
            if (int rc = verify_document(record.staged, record.path, record.parent, false)) return rc;
        }
        for (size_t i = 0; i < size(); ++i) {
            const auto &e = data_.entries[i];
            if (id == data_.operations[i]) {
                if (!ExportJournal::version_equal(e.document, record.staged)) return EAGAIN;
                if (!std::strcmp(e.path, record.path)) return journal.sync();
            }
        }
        for (size_t i = size(); i--;) {
            const auto &e = data_.entries[i];
            if (ExportJournal::version_equal(e.document, record.staged) || !std::strcmp(e.path, record.path)) remove(i);
        }
        if (size() == limit) remove(limit - 1);
        for (size_t i = size(); i; --i) {
            data_.entries[i] = data_.entries[i - 1];
            std::strcpy(data_.operations[i], data_.operations[i - 1]);
        }
        std::strcpy(data_.operations[0], id.c_str());
        ++data_.count;
        auto &e = data_.entries[0];
        e = {record.kind(), time_t(record.owner), record.staged, record.parent};
        std::strcpy(e.path, record.path);
        return save(journal);
    }

    // A picker may approve a new name and directory, never a new file revision.
    int verify(size_t index, const std::string &path, const file_version_t &parent) const {
        return verify_document((*this)[index].document, path, parent, true);
    }

private:
    static int verify_document(const file_version_t &document, const std::string &path,
                               const file_version_t &parent, bool require_read) {
        if (!valid_path(path)) return EINVAL;
        auto slash = path.rfind('/');
        auto folder = path.substr(0, slash ? slash : 1);
        auto epoch = szpont_tree_epoch();
        file_version_t current{}, directory{};
        struct stat st{};
        if (szpont_lversion(folder.c_str(), &directory) || szpont_lversion(path.c_str(), &current) ||
            lstat(path.c_str(), &st) || (require_read && access(path.c_str(), R_OK))) return errno;
        if (!S_ISREG(st.st_mode) || !ExportJournal::version_equal(document, current) ||
            !ExportJournal::version_equal(parent, directory) || epoch != szpont_tree_epoch()) return EAGAIN;
        return 0;
    }

public:
    // Other exports may have advanced the directory counter. Require the
    // same directory object and pin its current revision for the next action.
    int check(size_t index, Entry &verified) const {
        verified = (*this)[index];
        std::string path = verified.path;
        auto folder = path.substr(0, std::max<size_t>(1, path.rfind('/')));
        file_version_t now{};
        if (szpont_lversion(folder.c_str(), &now)) return errno;
        verified.parent.changes = now.changes;
        return verify(index, path, verified.parent);
    }

    int retry(ExportJournal &journal, size_t pending) {
        const auto &p = pending_[pending];
        auto token = p.manifest;
        ExportJournal::Record r{};
        if (int rc = journal.load(p.id, r, token)) return rc;
        Entry verified{};
        if (int rc = check(size() + pending, verified)) return rc;
        r.parent = verified.parent;
        if (int rc = remember(journal, p.id, r)) return rc;
        return journal.erase(p.id, token);
    }

    int discard(ExportJournal &journal, size_t index) {
        const auto &p = pending_[index - size()];
        return journal.erase(p.id, p.manifest);
    }

    int relocate(ExportJournal &journal, size_t index, const std::string &path, const file_version_t &parent) {
        if (int rc = verify(index, path, parent)) return rc;
        if (index >= size()) {
            auto &p = pending_[index - size()];
            ExportJournal::Record r{};
            if (int rc = journal.load(p.id, r, p.manifest)) return rc;
            r.parent = parent;
            std::memset(r.path, 0, sizeof(r.path));
            std::strcpy(r.path, path.c_str());
            if (int rc = journal.store(p.id, r, p.manifest)) return rc;
            p.entry.parent = parent;
            std::strcpy(p.entry.path, r.path);
            return 0;
        }
        auto &e = data_.entries[index];
        std::memset(e.path, 0, sizeof(e.path));
        std::strcpy(e.path, path.c_str());
        e.parent = parent;
        return save(journal);
    }
};

} // namespace SzpontTerminal
