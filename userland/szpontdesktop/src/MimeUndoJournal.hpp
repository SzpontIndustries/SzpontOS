#pragma once
#include "AssociationJournal.hpp"
#include "XdgApp.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

// Empty IDs mean inheritance, including when the inherited opener happens to
// be the same application. Never turn an unrepresentable list into inheritance.
class MimeUndoJournal {
public:
    enum State : unsigned long { Active, Undone, Adding, Removing, Uncertain, Reapplying };
    struct Row {
        std::string before, after;
        bool malformed{};
        State state{Adding};
        // 'after' is the verified local value immediately before undo, never
        // the effective handler. Zero means no live redo branch for this row.
        unsigned long undo_id{}, desktop_hash{};
    };
    struct Operation {
        unsigned long id;
        std::string action;
        std::map<std::string, Row> rows;
    };
    std::vector<Operation> operations;

private:
    const char *tool;
    static constexpr size_t limit = 4 * 1024 * 1024, depth = 128;
    const std::string profile = XdgRegistry::defaults_path();
    const std::string directory = profile.substr(0, profile.rfind('/'));
    const std::string name = profile.substr(profile.rfind('/') + 1);
    const std::string path = directory + "/.xdg-mime-history-" + std::to_string(AssociationJournal::checksum(name));
    file_version_t revision{}, original{}, staged{}, parent{};
    unsigned long sequence{};
    struct Handle {
        int fd;
        ~Handle() { if (fd >= 0) close(fd); }
    };

    static bool same(const file_version_t &a, const file_version_t &b) {
        return !memcmp(&a, &b, sizeof(a));
    }

    int check_directory(int fd) {
        struct stat st{};
        file_version_t held{};
        if (fstat(fd, &st) || fversion(fd, &held)) return errno;
        if (st.st_uid != geteuid() || (st.st_mode & 0022)) return EACCES;
        if (parent.filesystem && (parent.filesystem != held.filesystem || parent.inode != held.inode ||
                                  parent.generation != held.generation)) return EAGAIN;
        parent = held;
        return 0;
    }

    // Fixed LP64 words and length-prefixed strings: desktop IDs can contain
    // spaces, quotes and '='. Verify the whole envelope before using any row.
    std::string encode() const {
        std::string data = "SZPMIME2";
        auto put = [&](unsigned long n) { data.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
        auto text = [&](const std::string &s) { put(s.size()); data += s; };
        text(name);
        for (auto v : {original, staged}) { put(v.filesystem); put(v.inode); put(v.generation); put(v.changes); }
        put(sequence);
        put(operations.size());
        for (const auto &op : operations) {
            put(op.id); text(op.action); put(op.rows.size());
            for (const auto &[mime, row] : op.rows) {
                text(mime); text(row.before); text(row.after); put(row.malformed); put(row.state);
                put(row.undo_id); put(row.desktop_hash);
            }
        }
        put(AssociationJournal::checksum(data));
        return data;
    }

    bool decode(std::string_view bytes) {
        bool legacy = bytes.substr(0, 8) == "SZPMIME1";
        if (bytes.size() < 16 || (!legacy && bytes.substr(0, 8) != "SZPMIME2")) return false;
        unsigned long sum;
        memcpy(&sum, bytes.data() + bytes.size() - 8, 8);
        bytes.remove_suffix(8);
        if (AssociationJournal::checksum(bytes) != sum) return false;
        bytes.remove_prefix(8);
        bool valid = true, pending = false;
        auto get = [&]() -> unsigned long {
            if (bytes.size() < 8) { valid = false; return 0; }
            unsigned long word;
            memcpy(&word, bytes.data(), 8);
            bytes.remove_prefix(8);
            return word;
        };
        auto text = [&]() {
            auto n = get();
            if (n > bytes.size()) { valid = false; return std::string{}; }
            std::string s(bytes.substr(0, n));
            bytes.remove_prefix(n);
            return s;
        };
        if (text() != name) return false;
        for (auto v : {&original, &staged}) *v = {get(), get(), get(), get()};
        sequence = get();
        auto count = get();
        if (count > depth + 1) return false;
        const auto &types = XdgRegistry::document_types();
        while (count--) {
            Operation op{get(), text(), {}};
            if (!op.id || op.id > sequence || (!operations.empty() && op.id <= operations.back().id) ||
                (op.action != "default" && op.action != "reset" && op.action != "repair" && op.action != "import"))
                return false;
            auto rows = get();
            if (!rows || rows > types.size()) return false;
            while (rows--) {
                auto mime = text(), before = text(), after = text();
                auto malformed = get(), state = get();
                auto undo = legacy ? 0UL : get(), hash = legacy ? 0UL : get();
                if (!valid || malformed > 1 || state > (legacy ? Uncertain : Reapplying) ||
                    (undo && (undo <= op.id || undo > sequence || malformed ||
                              (state != Undone && state != Removing && state != Reapplying))) ||
                    (!undo && (hash || state == Reapplying || (!legacy && state == Removing))) ||
                    (hash && after.empty()) ||
                    std::find(types.begin(), types.end(), mime) == types.end() ||
                    (!malformed && (before == after || (!before.empty() && !XdgRegistry::valid_id(before)))) ||
                    (!after.empty() && !XdgRegistry::valid_id(after)) ||
                    !op.rows.emplace(mime, Row{before, after, bool(malformed), State(state), undo, hash}).second) return false;
                pending |= state == Adding || state == Removing || state == Reapplying;
            }
            operations.push_back(std::move(op));
        }
        return valid && bytes.empty() && pending == bool(staged.filesystem);
    }

    enum class Outcome { Published, Aborted, Unknown };

    void settle(Outcome result) {
        if (result == Outcome::Aborted && operations.back().rows.begin()->second.state == Adding)
            operations.pop_back();
        // A new edit forks history unless known to have aborted. Replaying an
        // older edit must leave the next step on that MIME's redo stack intact.
        if (result != Outcome::Aborted && operations.back().rows.begin()->second.state == Adding) {
            const auto &edited = operations.back().rows;
            for (auto &op : operations)
                for (auto &[mime, row] : op.rows)
                    if (row.state == Undone && edited.count(mime)) row.undo_id = row.desktop_hash = 0;
        }
        for (auto &op : operations) {
            for (auto &[mime, row] : op.rows) {
                if (row.state != Adding && row.state != Removing && row.state != Reapplying) continue;
                if (result == Outcome::Unknown) row.state = Uncertain;
                else if ((row.state == Removing && result == Outcome::Published) ||
                         (row.state == Reapplying && result == Outcome::Aborted)) row.state = Undone;
                else row.state = Active;
                if (row.state != Undone) row.undo_id = row.desktop_hash = 0;
            }
        }
        if (operations.size() > depth) operations.erase(operations.begin());
        original = staged = {};
    }

    int load() {
        if (directory.empty()) return EINVAL;
        Handle dir{open(directory.c_str(), O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC)};
        if (dir.fd < 0) return errno == ENOENT ? 0 : errno;
        // Do not resolve an intent while its publisher still holds LOCK_EX.
        if (flock(dir.fd, LOCK_SH)) return errno;
        if (int error = check_directory(dir.fd)) return error;
        Handle file{open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY)};
        if (file.fd < 0) return errno == ENOENT ? 0 : errno;
        struct stat st{};
        if (fstat(file.fd, &st) || fversion(file.fd, &revision)) return errno;
        if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077)) return EACCES;
        if (st.st_size <= 0 || st.st_size > (off_t)limit) return ENOTRECOVERABLE;
        std::string data(st.st_size, '\0');
        for (size_t pos = 0; pos < data.size();) {
            ssize_t n = read(file.fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n ? errno : EIO;
            pos += n;
        }
        file_version_t current{};
        if (szpont_lversion(path.c_str(), &current) || !same(current, revision)) return EAGAIN;
        if (!decode(data)) return ENOTRECOVERABLE;
        if (staged.filesystem) {
            current = {};
            if (szpont_lversion(profile.c_str(), &current) && errno != ENOENT) return errno;
            if (same(current, original)) settle(Outcome::Aborted);
            else if (same(current, staged)) settle(Outcome::Published);
            else {
                fprintf(stderr, "%s: interrupted update; profile changed, uncertain rows cannot be undone or redone\n", tool);
                settle(Outcome::Unknown);
            }
        }
        return 0;
    }

    int save() {
        Handle dir{open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
        if (dir.fd < 0) return errno;
        if (int error = check_directory(dir.fd)) return error;
        auto data = encode();
        while (data.size() > limit && operations.size() > 1 && operations.back().rows.begin()->second.state == Adding) {
            operations.erase(operations.begin());
            data = encode();
        }
        if (data.size() > limit) return EFBIG;
        auto temp = directory + "/.mime-undo-XXXXXX";
        int fd = mkstemp(temp.data());
        if (fd < 0) return errno;
        int error = 0;
        for (size_t pos = 0; pos < data.size();) {
            ssize_t n = write(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { error = n ? errno : ENOSPC; break; }
            pos += n;
        }
        file_version_t token{};
        if (!error && fsync(fd)) error = errno;
        if (fversion(fd, &token) && !error) error = errno;
        if (close(fd) && !error) error = errno;
        for (int i = 0; !error && i < 3; ++i) {
            auto epoch = szpont_tree_epoch();
            if (fversion(dir.fd, &parent)) { error = errno; break; }
            if (!szpont_publish_sibling(temp.c_str(), path.c_str(), &token,
                                        revision.filesystem ? &revision : nullptr, &parent, epoch)) {
                revision = token;
                return fsync(dir.fd) ? errno : 0;
            }
            if (errno != EAGAIN || i == 2) error = errno;
        }
        auto epoch = szpont_tree_epoch();
        if (token.filesystem && !fversion(dir.fd, &parent))
            szpont_publish_sibling(temp.c_str(), nullptr, &token, nullptr, &parent, epoch);
        return error;
    }

    int failure(int error) const {
        fprintf(stderr, "%s: history %s: %s\n", tool, path.c_str(), error == ENOTRECOVERABLE ?
                "damaged journal; restore a valid copy or move it aside before retrying" : strerror(error));
        return error == EAGAIN ? XdgCli::Conflict : XdgCli::AssociationError;
    }

public:
    explicit MimeUndoJournal(const char *program = "xdg-mime") : tool(program) {}

    int read_history() {
        int error = load();
        return error ? failure(error) : 0;
    }

    Operation &append(const char *action) {
        operations.push_back({++sequence, action, {}});
        return operations.back();
    }

    unsigned long next_id() const { return sequence + 1; }

    // Called under the registry directory lock. An enclosing Settings
    // transaction can defer settlement until its own commit or rollback.
    int prepare(const std::string &target, const file_version_t &token) {
        if (target != profile) return EAGAIN;
        if (!sequence) return EOVERFLOW;
        if (szpont_lversion(target.c_str(), &original) && errno != ENOENT) return errno;
        staged = token;
        return save();
    }

    int finish(bool published) {
        settle(published ? Outcome::Published : Outcome::Aborted);
        return save(); // revision CAS: never overwrite a newer CLI operation
    }

    XdgRegistry::Result update(const XdgRegistry::Choices &choices, const XdgRegistry::Versions &versions,
                               int &journal_error, const std::function<int()> &check = {}) {
        journal_error = 0;
        // Share one undo ID across the batch, including Settings callers.
        // transact checks these same snapshots under the publication lock.
        unsigned long undo = 0;
        for (auto &op : operations) {
            for (auto &[mime, row] : op.rows) {
                if (row.state != Removing) continue;
                std::string stored;
                auto version = versions.find(mime);
                if (!next_id() && !undo) {
                    XdgRegistry::Result result;
                    result.error = journal_error = EOVERFLOW;
                    return result;
                }
                if (version == versions.end() || !version->second.stored_default(stored) ||
                    stored != (row.after.empty() ? "" : row.after + ".desktop") || row.malformed ||
                    !choices.count(mime) || choices.at(mime) != row.before) {
                    XdgRegistry::Result result;
                    result.status = XdgRegistry::UpdateStatus::Conflict;
                    result.error = journal_error = EAGAIN;
                    result.mime = mime;
                    return result;
                }
                if (!undo) undo = ++sequence;
                row.undo_id = undo;
            }
        }
        bool prepared = false;
        auto stage = [&](const std::string &target, const file_version_t &token) -> int {
            if (check && check()) return EAGAIN;
            journal_error = prepare(target, token);
            prepared = !journal_error;
            return journal_error;
        };
        auto result = XdgRegistry::transact(choices, versions, stage, check);
        using Status = XdgRegistry::UpdateStatus;
        if (result.status == Status::Published || result.status == Status::PublishedUnsynced) {
            journal_error = finish(true);
            if (journal_error) {
                result.status = Status::PublishedUnsynced;
                result.error = journal_error;
            }
        } else if (prepared && (result.status == Status::Failed || result.status == Status::Conflict)) {
            // Retire a rejected intent before an unrelated profile edit can
            // make it ambiguous. Never discard an indeterminate publication.
            if (int error = finish(false); error && error != EAGAIN) failure(error);
        }
        return result;
    }

    int publish(const XdgRegistry::Choices &choices, const XdgRegistry::Versions &versions,
                const std::function<int()> &validate) {
        int rejected = 0;
        auto check = [&] {
            rejected = validate ? validate() : 0;
            return rejected ? EAGAIN : 0;
        };
        int error;
        auto result = update(choices, versions, error, check);
        if (rejected) return rejected;
        if (error) {
            int status = failure(error);
            if (result.status != XdgRegistry::UpdateStatus::PublishedUnsynced) return status;
            fprintf(stderr, "%s: defaults published; check history before retrying\n", tool);
            return XdgCli::PublishedUnsynced;
        }
        return XdgCli::report_update(tool, result);
    }
};
} // namespace SzpontDesktop
