#pragma once

#include <SzpontUI/Widgets/Controls.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include "DocumentLaunch.hpp"
#include <atomic>
#include <climits>
#include <cstdlib>
#include <fcntl.h>
#include <map>
#include <optional>
#include <pthread.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace SzpontDesktop {

// Owned by the launcher until join. The worker only sees the approved snapshot.
struct SearchCollectionExport {
    // SzpontEdit's tab limit and the Szponter/xdg-open stream limit.
    static constexpr size_t max_files = 512, max_bytes = 512 * 1024;
    enum class Result { Ready, Saved, Unsynced, Stale, BaseChanged, Alias, TooLarge, Conflict, Failed };
    enum class State { Included, Outside, NameOnly, Changed, Alias };
    struct Entry { State state; std::string record; };
    const uint64_t generation;
    const std::vector<DocumentLaunch::File> files;
    bool positions{};
    std::string base;
    file_version_t base_version{};
    std::vector<Entry> entries;
    struct Clipboard {
        struct Group { size_t first, hits; };
        std::vector<Group> groups;
        std::vector<bool> rejected;
        size_t stale{};
        unsigned long transaction{}, epoch{};
        bool confirmed{};
        SzpontUI::X11Backend::FileFormats formats;
    };
    std::optional<Clipboard> clipboard;
    size_t outside{}, name_only{};
    bool omit_excluded{};
    SzpontUI::FilePicker::SaveTarget target;
    pthread_t thread{};
    std::atomic<bool> done{};
    Result result{Result::Failed};
    // A prepared pin list also contains directories and has its own profile
    // and identity checks. Run them inside every namespace epoch attempt.
    std::function<bool()> validate_pins;

    SearchCollectionExport(uint64_t revision, std::vector<DocumentLaunch::File> snapshot)
        : generation(revision), files(std::move(snapshot)) {}

    static void *run(void *arg) {
        auto &job = *static_cast<SearchCollectionExport *>(arg);
        try {
            job.result = job.clipboard ? job.prepare_copy() :
                         job.target.path.empty() ? job.inspect() : job.save();
        }
        catch (const std::bad_alloc &) { job.result = Result::Failed; }
        job.done = true;
        return nullptr;
    }

private:
    static bool absolute(const std::string &path) {
        return !path.empty() && path.front() == '/' && path.size() < PATH_MAX &&
               path.find('\0') == std::string::npos;
    }

    bool attached() const {
        if (base.empty()) return !base_version.filesystem;
        char resolved[PATH_MAX];
        struct stat st{};
        file_version_t now{};
        // The temporary sibling may itself change the base's entry count.
        return absolute(base) && realpath(base.c_str(), resolved) && base == resolved &&
               !lstat(resolved, &st) && S_ISDIR(st.st_mode) && !szpont_lversion(resolved, &now) &&
               DocumentLaunch::same_object(now, base_version);
    }

    Result prepare_copy() {
        auto &copy = *clipboard;
        copy.formats.clear();
        if (files.empty()) return Result::Failed;
        copy.rejected.resize(files.size());
        // An excluded path must never silently rejoin the approved selection.
        auto validate = [&] {
            for (size_t i = 0; i < files.size(); ++i) {
                if (copy.rejected[i]) continue;
                if (!absolute(files[i].path) || !current(files[i])) {
                    copy.rejected[i] = true;
                    ++copy.stale;
                }
            }
        };
        if (copy.confirmed) {
            SzpontUI::X11Backend::FileOffer offer;
            offer.transaction = copy.transaction;
            for (auto group : copy.groups) {
                const auto &file = files[group.first];
                offer.files.push_back({file.path, file.version});
            }
            auto formats = SzpontUI::X11Backend::encode_files(offer);
            auto previous = copy.stale;
            copy.epoch = szpont_tree_epoch();
            validate(); // Recheck after encoding, including non-representative hits.
            if (previous == copy.stale) {
                if (formats.empty()) return Result::Failed;
                copy.formats = std::move(formats);
                return Result::Ready;
            }
            copy.confirmed = false;
        } else validate();

        copy.groups.clear();
        std::map<std::tuple<unsigned long, unsigned long, unsigned long>, size_t> index;
        for (size_t i = 0; i < files.size(); ++i) {
            if (copy.rejected[i]) continue;
            const auto &v = files[i].version;
            auto [it, first] = index.emplace(std::make_tuple(v.filesystem, v.inode, v.generation), copy.groups.size());
            if (first) copy.groups.push_back({i, 0});
            ++copy.groups[it->second].hits;
        }
        return copy.stale ? Result::Stale : Result::Ready;
    }

    Result inspect() {
        entries.clear();
        outside = name_only = 0;
        omit_excluded = false;
        if (!attached()) return Result::BaseChanged;
        if (files.empty() || files.size() > max_files) return Result::Failed;
        auto prefix = base.empty() || base == "/" ? base : base + '/';
        Result status = Result::Ready;
        size_t bytes = 0;
        for (const auto &file : files) {
            if (!absolute(file.path) || !current(file)) {
                entries.push_back({State::Changed, {}});
                status = Result::Stale;
                continue;
            }
            // realpath equality rejects dot components and symlink spellings.
            if (file.path.compare(0, prefix.size(), prefix)) {
                entries.push_back({State::Outside, {}});
                ++outside;
                continue;
            }
            if (positions && !file.line && !file.column) {
                entries.push_back({State::NameOnly, {}});
                ++name_only;
                continue;
            }
            Entry entry{State::Included, file.path.substr(prefix.size())};
            if (positions) {
                if (!file.line || !file.column || file.line > LONG_MAX || file.column > LONG_MAX)
                    return Result::Failed;
                // Keep the launcher's character coordinates, not UTF-8 byte offsets.
                // save() adds the final NUL in either format.
                entry.record += '\0' + std::to_string(file.line) + '\0' + std::to_string(file.column);
            }
            bytes += entry.record.size() + 1;
            for (size_t i = 0; i < entries.size(); ++i) {
                if (entries[i].state != State::Included && entries[i].state != State::Alias) continue;
                if (file.path == files[i].path || DocumentLaunch::same_object(file.version, files[i].version)) {
                    entry.state = entries[i].state = State::Alias;
                    if (status == Result::Ready) status = Result::Alias;
                }
            }
            entries.push_back(std::move(entry));
        }
        return status == Result::Ready && bytes > max_bytes ? Result::TooLarge : status;
    }

    static bool current(const DocumentLaunch::File &file) {
        char resolved[PATH_MAX];
        struct stat st{};
        file_version_t now{};
        if (!realpath(file.path.c_str(), resolved) || file.path != resolved ||
            lstat(resolved, &st) || !S_ISREG(st.st_mode) || access(resolved, R_OK) ||
            szpont_lversion(resolved, &now) || !DocumentLaunch::same_object(now, file.version) ||
            now.changes != file.version.changes) return false;
        // Creating our own sibling can change the directory's entry count.
        auto slash = file.path.rfind('/');
        resolved[slash ? slash : 1] = 0;
        return !szpont_lversion(resolved, &now) && DocumentLaunch::same_object(now, file.parent);
    }

    static bool sync(int fd) {
        while (fsync(fd)) if (errno != EINTR) return false;
        return true;
    }

    static bool write_list(int fd, const std::string &bytes) {
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = write(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return sync(fd);
    }

    Result publish(int dir, const char *temp, const file_version_t &staged) const {
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            file_version_t held{};
            if (!epoch || fversion(dir, &held) || !DocumentLaunch::same_object(held, target.parent))
                return Result::Conflict;
            // Repeat the entire check on a namespace race, never just the rename.
            if (!attached()) return Result::BaseChanged;
            if (validate_pins) {
                try { if (!validate_pins()) return Result::Stale; }
                catch (const std::bad_alloc &) { return Result::Failed; }
            } else for (size_t i = 0; i < files.size(); ++i)
                if (entries[i].state == State::Included && !current(files[i])) return Result::Stale;
            if (!szpont_publish_sibling(temp, target.path.c_str(), &staged,
                    target.version ? &*target.version : nullptr, &held, epoch))
                return sync(dir) ? Result::Saved : Result::Unsynced;
            if (errno != EAGAIN) return errno == EEXIST ? Result::Conflict : Result::Failed;
            if (epoch == szpont_tree_epoch()) break;
        }
        return Result::Conflict;
    }

    Result save() const {
        if (result != Result::Ready || entries.size() != files.size() || !absolute(target.path)) return Result::Failed;
        if (!attached()) return Result::BaseChanged;
        auto slash = target.path.rfind('/');
        auto leaf = std::string_view(target.path).substr(slash + 1);
        std::string bytes;
        for (size_t i = 0; i < files.size(); ++i) {
            const auto &file = files[i];
            const auto &entry = entries[i];
            if (file.path == target.path || (target.version && DocumentLaunch::same_object(file.version, *target.version)) ||
                (DocumentLaunch::same_object(file.parent, target.parent) &&
                 std::string_view(file.path).substr(file.path.rfind('/') + 1) == leaf))
                return Result::Conflict;
            if (omit_excluded && (entry.state == State::Outside || entry.state == State::NameOnly)) continue;
            if (entry.state != State::Included || entry.record.empty() || entry.record.size() >= max_bytes - bytes.size())
                return Result::Failed;
            bytes.append(entry.record).push_back('\0');
        }
        if (bytes.empty()) return Result::Failed;
        if (target.conflict()) return Result::Conflict;
        struct stat st{};
        if (target.version && (lstat(target.path.c_str(), &st) || !S_ISREG(st.st_mode) || access(target.path.c_str(), W_OK)))
            return Result::Failed;
        auto folder = target.path.substr(0, slash ? slash : 1);
        auto temp = target.path.substr(0, slash + 1) + ".sz-search-XXXXXX";
        int dir = open(folder.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) return Result::Failed;
        file_version_t held{}, staged{};
        Result outcome = Result::Conflict;
        if (!fversion(dir, &held) && DocumentLaunch::same_object(held, target.parent)) {
            outcome = Result::Failed;
            int fd = mkstemp(temp.data());
            if (fd >= 0) {
                bool ok = !fcntl(fd, F_SETFD, FD_CLOEXEC) && write_list(fd, bytes);
                if (fversion(fd, &staged)) ok = false;
                if (close(fd)) ok = false;
                if (ok && sync(dir)) outcome = publish(dir, temp.c_str(), staged);
                if (staged.filesystem && outcome != Result::Saved && outcome != Result::Unsynced)
                    szpont_publish_file(temp.c_str(), nullptr, 0, &staged, nullptr);
            }
        }
        if (close(dir) && outcome == Result::Saved) return Result::Unsynced;
        return outcome;
    }
};

} // namespace SzpontDesktop
