#pragma once

#include "PinnedDocumentExportRecovery.hpp"
#include "SearchCollectionExport.hpp"

namespace SzpontDesktop {

enum class PinProjectAction { Preview, Recover, Refresh, Publish, Discard };

struct PinnedDocumentExport : PinnedDocumentExportRecovery {
    using Writer = SearchCollectionExport;
    using Result = Writer::Result;
    using State = PinnedDocumentRelocation::State;
    using Action = PinProjectAction;
    Result result{Result::Failed};
    bool profile_changed{}, journal_error{}, discarded{}, confirm_discard{};
    bool sync_only() const { return published || staged.filesystem; }

    size_t count() const {
        return std::count_if(rows.begin(), rows.end(), [](const auto &r) { return r.selected; });
    }
    bool ready() const {
        return !profile_changed && result != Result::BaseChanged && count() && std::none_of(rows.begin(), rows.end(), [](const auto &r) {
            return r.selected && (!r.target || r.state != State::Available);
        });
    }
    std::string common_parent() const {
        std::string root;
        for (size_t i = 0; i < rows.size(); ++i) if (rows[i].selected) {
            const auto &path = profile.entries[i].file.path;
            if (root.empty()) root = path.substr(0, std::max<size_t>(1, path.rfind('/')));
            while (path == root || !PinnedDocumentRelocation::under(path, root))
                root.resize(std::max<size_t>(1, root.rfind('/')));
        }
        return root;
    }
    bool unchanged() {
        auto live = profile;
        profile_changed = !matches(pins_path(), profile_version) || live.transact({}, {}) != PinnedDocuments::Save::Saved ||
                          live.entries != profile.entries || !matches(pins_path(), profile_version);
        return !profile_changed;
    }
    bool attached_base() const {
        if (base.empty()) return true;
        char resolved[PATH_MAX];
        file_version_t now{};
        struct stat st{};
        return realpath(base.c_str(), resolved) && base == resolved && !lstat(resolved, &st) && S_ISDIR(st.st_mode) &&
               !szpont_lversion(resolved, &now) && DocumentLaunch::same_object(now, base_version);
    }
    void refresh() {
        auto live = profile;
        file_version_t version{};
        if (szpont_lversion(pins_path().c_str(), &version) || live.transact({}, {}) != PinnedDocuments::Save::Saved ||
            live.entries.empty() || !matches(pins_path(), version)) return;
        std::vector<PinnedDocumentRelocation::Row> updated(live.entries.size());
        for (size_t i = 0; i < live.entries.size(); ++i)
            for (size_t j = 0; j < rows.size(); ++j)
                if (rows[j].selected && live.entries[i].matches(profile.entries[j])) updated[i].selected = true;
        rows = std::move(updated);
        profile = std::move(live);
        profile_version = version;
    }
    void preview(bool restoring) {
        if (!restoring && !profile_version.filesystem) szpont_lversion(pins_path().c_str(), &profile_version);
        rows.resize(profile.entries.size());
        for (size_t i = 0; i < rows.size(); ++i) {
            auto &pin = profile.entries[i];
            auto &row = rows[i];
            const auto &path = pin.file.path;
            row.target = PinnedDocuments::inspect(path);
            row.state = !row.target ? State::Missing : !pin.matches(*row.target) ? State::Replaced :
                !base.empty() && (path == base || !PinnedDocumentRelocation::under(path, base)) ? State::Outside : State::Available;
            if (row.state == State::Available && !pin.folder) {
                if (restoring && row.selected && pin.file.version.changes != row.target->file.version.changes)
                    row.state = State::Replaced;
                else pin.file.version.changes = row.target->file.version.changes;
            }
            // Szponter encodes both types as plain paths. The base itself
            // cannot be represented by a nonempty descendant record.
            row.path = base.empty() || row.state != State::Available ? path :
                path.substr(base == "/" ? 1 : base.size() + 1);
        }
        result = !unchanged() ? Result::Stale : !attached_base() ? Result::BaseChanged :
                 !target.path.empty() && target.conflict() ? Result::Conflict : Result::Ready;
        if (!restoring) {
            bytes.clear();
            if (ready()) for (const auto &row : rows) if (row.selected) bytes.append(row.path).push_back('\0');
        }
    }

    void execute(Action action, const Target &destination) {
        confirm_discard = journal_error = false;
        if (action == Action::Recover) {
            auto state = load();
            if (state != Read::Loaded) {
                discarded = true;
                journal_error = state != Read::Missing;
                return;
            }
            if (staged.filesystem) {
                if (published || matches(target.path, staged)) published = true;
                else if (matches(temporary(), staged)) {
                    Journal file(name());
                    if (lock(file)) rollback(file);
                    else journal_error = true;
                }
            }
            preview(true);
            if (sync_only()) result = Result::Unsynced;
            else if (failed && result == Result::Ready) result = Result::Failed;
            return;
        }
        Journal file(name());
        if (!lock(file)) { journal_error = true; return; }
        if (action == Action::Discard) {
            if (!published && staged.filesystem && matches(temporary(), staged) &&
                szpont_publish_file(temporary().c_str(), nullptr, 0, &staged, nullptr)) {
                journal_error = true;
                return;
            }
            discarded = erase(file);
            journal_error = !discarded;
            return;
        }
        if (action == Action::Publish) {
            if (!published && staged.filesystem && !matches(target.path, staged) && matches(temporary(), staged)) {
                rollback(file);
                preview(true);
                return;
            }
            failed = false;
            result = save(file);
            if (!sync_only() && !failed) {
                failed = true;
                journal_error = !store(file);
            }
            if (result == Result::Saved && !erase(file)) {
                journal_error = true;
                result = Result::Unsynced;
            }
            return;
        }
        if (sync_only()) return;
        failed = false;
        if (action == Action::Refresh) refresh();
        if (!destination.path.empty()) {
            if (reserved(destination) || destination.path == "/" || !PinnedDocuments::valid_base(destination.path)) {
                result = Result::Conflict;
                return;
            }
            target = destination;
        }
        preview(false);
        journal_error = !store(file);
    }

private:
    // Keep proof that rename did not happen until the editable checkpoint
    // is durable. A missing stage alone cannot authorize a second publish.
    void rollback(Journal &file) {
        auto old = staged;
        staged = {};
        failed = true;
        if (!store(file)) {
            staged = old;
            journal_error = true;
            return;
        }
        if (szpont_publish_file(temporary().c_str(), nullptr, 0, &old, nullptr) && errno != ENOENT)
            journal_error = true;
    }

    Result validate() {
        if (!ready() || !unchanged()) return Result::Stale;
        if (!attached_base()) return Result::BaseChanged;
        if (reserved(target) || target.conflict()) return Result::Conflict;
        std::string expected;
        for (size_t i = 0; i < rows.size(); ++i) if (rows[i].selected) {
            auto &row = rows[i];
            const auto &pin = *row.target;
            auto now = PinnedDocuments::inspect(pin.file.path);
            if (!now || !pin.matches(*now) || (!pin.folder && pin.file.version.changes != now->file.version.changes)) {
                row.state = now ? State::Replaced : State::Missing;
                return Result::Stale;
            }
            if (pin.file.path == target.path || (target.version && DocumentLaunch::same_object(pin.file.version, *target.version)))
                return Result::Conflict;
            for (size_t j = 0; j < i; ++j) if (rows[j].selected &&
                DocumentLaunch::same_object(rows[j].target->file.version, pin.file.version)) return Result::Alias;
            expected.append(row.path).push_back('\0');
        }
        return expected == bytes && !bytes.empty() ? Result::Ready : Result::Stale;
    }

    Result save(Journal &file) {
        if (target.path.empty()) return Result::Conflict;
        auto slash = target.path.rfind('/');
        auto folder = target.path.substr(0, slash ? slash : 1);
        struct Directory {
            int fd;
            ~Directory() { if (fd >= 0) close(fd); }
        } dir{open(folder.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
        file_version_t parent{};
        auto attached = [&] {
            file_version_t named{};
            return dir.fd >= 0 && !fversion(dir.fd, &parent) && DocumentLaunch::same_object(parent, target.parent) &&
                   !szpont_lversion(folder.c_str(), &named) && DocumentLaunch::same_object(named, parent);
        };
        if (!sync_only()) {
            if (!attached()) return Result::Conflict;
            auto status = validate();
            if (status != Result::Ready) return status;
            struct stat st{};
            if (target.version && (lstat(target.path.c_str(), &st) || !S_ISREG(st.st_mode) || access(target.path.c_str(), W_OK)))
                return Result::Conflict;
            status = publish(file, dir.fd, parent);
            if (!published) return status;
        }
        // A missing staging name after a crash is not proof that rename failed.
        // Never create another file from an ambiguous or committed checkpoint.
        if (!attached() || !matches(target.path, staged) || fsync(dir.fd) || !attached() || !matches(target.path, staged))
            return Result::Unsynced;
        int fd = dir.fd;
        dir.fd = -1;
        return close(fd) ? Result::Unsynced : Result::Saved;
    }

    Result publish(Journal &file, int dir, file_version_t parent) {
        if (getentropy(&nonce, sizeof(nonce))) return Result::Failed;
        auto temp = temporary();
        if (temp == target.path || temp.size() >= PATH_MAX) return Result::Failed;
        int fd = openat(dir, temp.c_str() + temp.rfind('/') + 1, O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600);
        if (fd < 0) return Result::Failed;
        size_t pos = 0;
        while (pos < bytes.size()) {
            auto n = write(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            pos += n;
        }
        bool ok = pos == bytes.size() && !fsync(fd);
        if (fversion(fd, &staged)) ok = false;
        if (close(fd)) ok = false;
        Result status = Result::Failed;
        if (ok && !fsync(dir)) {
            journal_error = !store(file);
            if (journal_error) {
                rollback(file);
                return status;
            }
            for (int attempt = 0; attempt < 4; ++attempt) {
                auto epoch = szpont_tree_epoch();
                status = validate();
                if (status != Result::Ready) break;
                status = Result::Conflict;
                if (!epoch || fversion(dir, &parent) || !DocumentLaunch::same_object(parent, target.parent)) break;
                int rc = szpont_publish_sibling(temp.c_str(), target.path.c_str(), &staged,
                        target.version ? &*target.version : nullptr, &parent, epoch);
                int reason = errno;
                if (!rc || matches(target.path, staged)) {
                    published = true;
                    // The durable staged record also covers failure to mark the rename.
                    store(file);
                    durable = true;
                    return Result::Unsynced;
                }
                if (!matches(temp, staged)) return Result::Unsynced;
                if (reason != EAGAIN) { if (reason != EEXIST) status = Result::Failed; break; }
            }
            rollback(file);
            return status;
        }
        if (staged.filesystem) szpont_publish_file(temp.c_str(), nullptr, 0, &staged, nullptr);
        staged = {};
        return status;
    }
};

} // namespace SzpontDesktop
