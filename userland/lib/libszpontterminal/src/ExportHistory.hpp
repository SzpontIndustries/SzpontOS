#pragma once

#include "ExportJournal.hpp"
#include "TerminalDocumentOpen.hpp"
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
            const char *types[] = {"Export", "Selection", "History", "Matches", "Command"};
            struct tm local{};
            char date[32] = "Unknown time";
            if (localtime_r(&saved, &local)) strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &local);
            return std::string(types[unsigned(kind)]) + " · " + date;
        }
    };

private:
    static constexpr size_t limit = 10;
    static constexpr unsigned long magic = 0x535A544849530001UL;
    struct Data {
        unsigned long header{magic}, disabled{}, count{};
        Entry entries[limit]{};
        unsigned long checksum{};

    } data_;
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
    const Entry &operator[](size_t index) const { return data_.entries[index]; }

    int load(ExportJournal &journal) {
        int rc = journal.read_private("history", data_, revision_);
        if (rc == ENOENT && !revision_.filesystem) {
            observed_absent_ = true;
            data_ = {};
            return 0;
        }
        if (rc) return rc;
        if (observed_absent_) return EAGAIN;
        if (data_.header != magic || size() > limit || data_.disabled > 1 || (!enabled() && size())) return EINVAL;
        for (size_t i = 0; i < size(); ++i) {
            const auto &e = data_.entries[i];
            if (e.kind > Kind::Command || !e.document.filesystem || !e.parent.filesystem ||
                e.path[255] || !valid_path(e.path)) return EINVAL;
        }
        return 0;
    }

    int save(ExportJournal &journal) {
        if (int rc = journal.write_private("history", data_, revision_)) return rc;
        observed_absent_ = false;
        return 0;
    }

    void remove(size_t index) {
        for (size_t i = index + 1; i < size(); ++i) data_.entries[i - 1] = data_.entries[i];
        data_.entries[--data_.count] = {};
    }

    void reset(bool remember) {
        data_ = {};
        data_.disabled = !remember;
    }

    int remember(ExportJournal &journal, const ExportJournal::Record &record) {
        if (record.outcome != ExportJournal::Outcome::Published) return EINVAL;
        if (int rc = load(journal)) return rc;
        if (!enabled()) return 0;
        if (!valid_path(record.path)) return EINVAL;
        for (size_t i = 0; i < size(); ++i) {
            const auto &e = data_.entries[i];
            if (ExportJournal::version_equal(e.document, record.staged)) return 0;
            if (!std::strcmp(e.path, record.path)) { remove(i); break; }
        }
        if (size() == limit) remove(limit - 1);
        for (size_t i = size(); i; --i) data_.entries[i] = data_.entries[i - 1];
        ++data_.count;
        auto &e = data_.entries[0];
        e = {record.kind(), time(nullptr), record.staged, record.parent};
        std::strcpy(e.path, record.path);
        return save(journal);
    }

    // A picker may approve a new name and directory, never a new file revision.
    int verify(size_t index, const std::string &path, const file_version_t &parent) const {
        if (!valid_path(path)) return EINVAL;
        auto slash = path.rfind('/');
        auto folder = path.substr(0, slash ? slash : 1);
        auto epoch = szpont_tree_epoch();
        file_version_t current{}, directory{};
        struct stat st{};
        if (szpont_lversion(folder.c_str(), &directory) || szpont_lversion(path.c_str(), &current) ||
            lstat(path.c_str(), &st) || access(path.c_str(), R_OK)) return errno;
        if (!S_ISREG(st.st_mode) || !ExportJournal::version_equal(data_.entries[index].document, current) ||
            !ExportJournal::version_equal(parent, directory) || epoch != szpont_tree_epoch()) return EAGAIN;
        return 0;
    }

    int relocate(ExportJournal &journal, size_t index, const std::string &path, const file_version_t &parent) {
        if (int rc = verify(index, path, parent)) return rc;
        auto &e = data_.entries[index];
        std::memset(e.path, 0, sizeof(e.path));
        std::strcpy(e.path, path.c_str());
        e.parent = parent;
        return save(journal);
    }
};

} // namespace SzpontTerminal
