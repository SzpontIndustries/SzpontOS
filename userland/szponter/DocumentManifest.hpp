#pragma once

#include "Locale.hpp"
#include "FileOperations.hpp"
#include "DocumentExportPlan.hpp"
#include "DocumentLaunch.hpp"
#include "ManifestRecovery.hpp"

#include "../szpontdesktop/src/OpenCollectionRoot.hpp"
#include <SzpontUI/Widgets/Controls.hpp>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace Szponter::DocumentManifest {

namespace Launch = SzpontDesktop::DocumentLaunch;

// Limit complete records, including repeated positions.
constexpr size_t max_paths = 4096;
using File = SzpontUI::FilePicker::OpenFile;

struct Record {
    File file;
    size_t line{}, column{}, ordinal{};
    bool directory{};
    std::string encoding{};
    file_version_t expected{}; // Version recorded in SZPOS1, distinct from the live snapshot.
};

inline bool metadata(std::string_view field, Record &record) {
    auto colon = field.find(':');
    if (colon == field.npos || field.size() != colon + 65 || !Launch::position_encoding(field.substr(0, colon))) return false;
    record.encoding = field.substr(0, colon);
    field.remove_prefix(colon + 1);
    auto &v = record.expected;
    for (auto word : {&v.filesystem, &v.inode, &v.generation, &v.changes}) {
        auto end = field.data() + 16;
        auto parsed = std::from_chars(field.data(), end, *word, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return false;
        field.remove_prefix(16);
    }
    return v.filesystem != 0;
}

// The journal owns one item per canonical document. Keep the hit stream
// separate: even identical and non-adjacent matches are significant.
inline bool index_positions(std::vector<Record> &records, FileOperations::ManifestTransfer &transfer) {
    std::map<std::string, size_t> indices;
    std::vector<Record> documents;
    transfer.hits.clear();
    for (const auto &record : records) {
        const auto &file = record.file;
        auto [it, added] = indices.emplace(file.path, documents.size());
        if (added) documents.push_back(record);
        else {
            const auto &first = documents[it->second].file;
            if (!matches(first.version, file.version) || !matches(first.parent, file.parent, false)) return false;
        }
        transfer.hits.push_back({it->second, record.line, record.column, record.encoding});
    }
    records.swap(documents);
    return true;
}

inline bool positioned(const std::string &path) {
    return SzpontDesktop::DocumentLaunch::manifest(path) == SzpontDesktop::DocumentLaunch::Manifest::Positions;
}

inline bool current(const File &file) {
    file_version_t now{};
    return !szpont_lversion(folder(file.path).c_str(), &now) && matches(now, file.parent, false) &&
           !szpont_lversion(file.path.c_str(), &now) && matches(now, file.version);
}

inline int load(const File &source, std::vector<Record> &result_files, Message &issue) {
    std::vector<Record> files;
    if (!current(source)) return EAGAIN;
    int fd = open(source.path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) return errno;
    struct stat st{};
    file_version_t id{};
    int error = fstat(fd, &st) || fversion(fd, &id) ? errno : 0;
    if (!error && (!S_ISREG(st.st_mode) || !matches(id, source.version) || st.st_size <= 0)) error = EINVAL;
    if (!error && size_t(st.st_size) > max_bytes) error = EFBIG;
    std::string bytes(error ? 0 : size_t(st.st_size), '\0');
    for (size_t pos = 0; pos < bytes.size();) {
        auto n = read(fd, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { error = n ? errno : EIO; break; }
        pos += n;
    }
    if (!error && (fversion(fd, &id) || !matches(id, source.version) || !current(source))) error = EAGAIN;
    if (close(fd) && !error) error = errno;
    if (error) return error;

    const bool positions = positioned(source.path);
    size_t pos = 0;
    const bool versioned = positions && bytes.front() == '\0';
    if (versioned) {
        if (bytes.size() <= Launch::position_header.size() ||
            std::string_view(bytes).substr(0, Launch::position_header.size()) != Launch::position_header) {
            issue = tr("Invalid or empty SZPOS1 report.", "Błędny lub pusty raport SZPOS1.");
            return EINVAL;
        }
        pos = Launch::position_header.size();
    }
    auto field = [&](std::string_view &value) {
        auto end = bytes.find('\0', pos);
        if (end == bytes.npos) return false;
        value = std::string_view(bytes).substr(pos, end - pos);
        pos = end + 1;
        return true;
    };
    auto number = [](std::string_view text, size_t &value) {
        auto end = text.data() + text.size();
        auto result = std::from_chars(text.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end && value && value <= LONG_MAX;
    };
    while (pos < bytes.size()) {
        if (files.size() == max_paths) return EFBIG;
        Record record{};
        record.ordinal = files.size() + 1;
        auto invalid = [&](const Message &reason) {
            issue = tr("Record ", "Wpis ") + std::to_string(record.ordinal) + ": " + reason;
            return EINVAL;
        };
        std::string_view path, line, column;
        if (!field(path)) return invalid(tr("Missing final NUL.", "Brak końcowego NUL."));
        if (path.empty() || path.size() >= PATH_MAX) return invalid(tr("Invalid path.", "Błędna ścieżka."));
        record.file.path = path;
        if (path.front() == '/' && !valid(record.file.path))
            return invalid(tr("Expected a canonical absolute path.", "Wymagana kanoniczna ścieżka bezwzględna."));
        if (!files.empty() && (files.front().file.path.front() == '/') != (path.front() == '/'))
            return invalid(tr("Cannot mix absolute and base-relative paths.", "Nie można mieszać ścieżek bezwzględnych i względnych."));
        if (positions) {
            if (!field(line) || !field(column)) return invalid(tr("Incomplete position record.", "Niepełny wpis pozycji."));
            if (!number(line, record.line)) return invalid(tr("Invalid or out-of-range line.", "Błędny wiersz lub poza zakresem."));
            if (!number(column, record.column)) return invalid(tr("Invalid or out-of-range column.", "Błędna kolumna lub poza zakresem."));
            std::string_view info;
            if (versioned && (!field(info) || !metadata(info, record)))
                return invalid(tr("Invalid encoding or file version.", "Błędne kodowanie lub wersja pliku."));
        }
        files.push_back(std::move(record));
    }
    result_files.swap(files);
    return 0;
}

struct ExportPlan {
    std::vector<Record> files;
    std::string bytes;
    std::optional<File> source;
    SzpontDesktop::OpenCollectionRoot base;
    bool positions{}, relative{};

    size_t prefix() const { return relative ? base.path().size() + (base.path() != "/") : 0; }

    // Directory records name objects, not snapshots of their children. In
    // particular, staging the manifest inside one changes its change counter.
    bool verify(const Record &record, const SzpontDesktop::OpenCollectionRoot &root) const {
        const auto &file = record.file;
        if (positions && !relative && root.path() != "/") {
            char resolved[PATH_MAX];
            struct stat st{};
            return realpath(file.path.c_str(), resolved) && file.path == resolved &&
                   !lstat(resolved, &st) && S_ISREG(st.st_mode) && current(file);
        }
        std::string absolute;
        file_version_t parent{}, version{};
        if (!root.contains(file.path) ||
            !root.snapshot(file.path.substr(root.path().size() + (root.path() != "/")), absolute, parent, version) ||
            absolute != file.path || !matches(parent, file.parent, false) ||
            !matches(version, file.version, !record.directory)) return false;
        struct stat st{};
        return !lstat(absolute.c_str(), &st) && (record.directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode));
    }

    int encode();
};

inline int ExportPlan::encode() {
    bytes.clear();
    if (files.size() > max_paths) return EFBIG;
    if (files.empty()) return EINVAL;
    std::string encoded;
    const bool versioned = positions && !files.front().encoding.empty();
    if (versioned) encoded.append(Launch::position_header);
    if (relative && base.path().empty()) return EINVAL;
    const auto offset = prefix();
    for (const auto &record : files) {
        const auto &file = record.file;
        if (!valid(file.path)) return EINVAL;
        if (relative && (!base.contains(file.path) ||
            !base.valid_record(std::string_view(file.path).substr(offset)))) return EINVAL;
        encoded.append(file.path, offset).push_back('\0');
        if (positions) {
            if (record.directory || !record.line || !record.column || record.line > LONG_MAX || record.column > LONG_MAX) return EINVAL;
            encoded.append(std::to_string(record.line)).push_back('\0');
            encoded.append(std::to_string(record.column)).push_back('\0');
            if (versioned != !record.encoding.empty()) return EINVAL;
            if (versioned) {
                const auto &v = file.version;
                if (!Launch::position_encoding(record.encoding) || !v.filesystem ||
                    (record.expected.filesystem && !matches(record.expected, v))) return EINVAL;
                encoded.append(record.encoding).push_back(':');
                for (auto word : {v.filesystem, v.inode, v.generation, v.changes}) Launch::append_word(encoded, word);
                encoded.push_back('\0');
            }
        }
        if (encoded.size() > max_bytes) return EFBIG;
    }
    bytes.swap(encoded);
    return 0;
}

// Publication and durability are separate outcomes: never retry a successful
// rename just because the directory barrier failed.
inline int save(const Target &target, const ExportPlan &plan, bool &published, bool &pending, std::atomic_flag &commit_gate,
                std::string &changed, const std::function<bool()> &still_current = {}) {
    published = pending = false;
    const auto &[files, bytes, source, base, positions, relative] = plan;
    if (bytes.empty() || bytes.size() > max_bytes || !valid(target.path) || positioned(target.path) != positions) return EINVAL;
    auto aliases = [&](const File &file) {
        return file.path == target.path || (target.version && matches(file.version, *target.version, false));
    };
    if (source && aliases(*source)) return EINVAL;
    for (const auto &record : files) if (aliases(record.file)) return EINVAL;
    ManifestJournal journal;
    if (int rc = journal.open_record(true)) {
        pending = rc == EBUSY || rc == EINVAL;
        return rc;
    }
    auto dir = folder(target.path);
    int parent = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (parent < 0) return errno;
    file_version_t id{}, staged{};
    int error = 0;
    if (fversion(parent, &id) || !matches(id, target.parent, false)) error = EAGAIN;
    if (!error) error = check_export_destination(parent, dir, target.path, bool(target.version), bytes.size());
    if (!error && target.conflict()) error = EAGAIN;
    auto temp = target.path.substr(0, target.path.rfind('/') + 1) + ".sz-list-XXXXXX";
    int fd = error ? -1 : mkstemp(temp.data());
    if (fd < 0 && !error) error = errno;
    if (fd >= 0) {
        if (fversion(fd, &staged)) error = errno;
        else if (staged.changes) { staged = {}; error = EAGAIN; }
        for (size_t pos = 0; !error && pos < bytes.size();) {
            auto n = write(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { error = n ? errno : EIO; break; }
            pos += n;
            ++staged.changes;
        }
        if (!error && fsync(fd)) error = errno;
        struct stat st{};
        file_version_t written{};
        if (!error && (fstat(fd, &st) || fversion(fd, &written))) error = errno;
        if (!error && (st.st_nlink != 1 || size_t(st.st_size) != bytes.size() || !matches(written, staged))) error = EAGAIN;
        if (close(fd) && !error) error = errno;
    }
    if (!error && fsync(parent)) error = errno;
    if (!error) {
        error = journal.prepare(target, temp, staged, bytes, relative ? base.path() : "", base.version());
        pending = !error || (journal.entry.ticket.filesystem && journal.attached());
    }
    auto change = [&](bool publish) {
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            if (!epoch || fversion(parent, &id) || !matches(id, target.parent, false)) return EAGAIN;
            if (publish) {
                // Staging may itself have changed the base directory version.
                // Reopen it under the epoch, retaining the approved identity.
                SzpontDesktop::OpenCollectionRoot checked;
                if (!checked.prepare(base.path().c_str(), relative) ||
                    !matches(checked.version(), base.version(), false)) {
                    changed = base.path();
                    return EAGAIN;
                }
                // Repeat source checks inside each guarded namespace snapshot.
                const File *last = nullptr;
                for (const auto &record : files) {
                    const auto &file = record.file;
                    if (last && last->path == file.path && matches(last->version, file.version) &&
                        matches(last->parent, file.parent, false)) continue;
                    if (!plan.verify(record, checked) || access(file.path.c_str(), record.directory ? R_OK | X_OK : R_OK)) {
                        changed = file.path;
                        return EAGAIN;
                    }
                    last = &file;
                }
                if (source && !current(*source)) { changed = source->path; return EAGAIN; }
                if (int rc = check_export_destination(parent, dir, target.path, bool(target.version), 0)) return rc;
                if (target.conflict() || journal.placement() != Placement::Prepared) return EAGAIN;
                if (still_current && !still_current()) return ECANCELED;
                // Escape and the first publication attempt compete for this gate.
                if (!attempt && commit_gate.test_and_set()) return ECANCELED;
            }
            if (!szpont_publish_sibling(temp.c_str(), publish ? target.path.c_str() : nullptr, &staged,
                    publish && target.version ? &*target.version : nullptr, &id, epoch)) return 0;
            if (errno != EAGAIN) return errno;
            if (epoch == szpont_tree_epoch()) break;
        }
        return EAGAIN;
    };
    if (!error) error = change(true);
    if (pending) {
        // A late error may describe a rename that already took effect. Only
        // a verified original pair permits cleanup of the staging name.
        auto state = journal.placement();
        published = !error || state == Placement::Published;
        if (state == Placement::Published) {
            error = journal.finish(RecoveryAction::Sync);
            pending = error != 0 && journal.attached();
        } else if (error && state == Placement::Prepared) {
            pending = journal.finish(RecoveryAction::Clean) != 0;
        } else error = EAGAIN;
    } else if (staged.filesystem) {
        change(false);
    }
    if (close(parent) && !error) error = errno;
    return error;
}

} // namespace Szponter::DocumentManifest
