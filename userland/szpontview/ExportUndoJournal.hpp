#pragma once

#include "SingleExportJournal.hpp"
#include "PngExport.hpp"
#include <sys/statvfs.h>

namespace SzpontView {

// The small intent and immutable payload share the intent's slot lock. Never
// take a payload path from disk. Only the intent is rewritten at barriers.
struct ExportUndoJournal {
    enum Phase : uint8_t { None, Preparing, Prepared, Complete, Restoring, Restored } phase{};
    PngProof previous;
    file_version_t payload{};
    static constexpr int64_t limit = 80 << 20;

    static std::string path(unsigned slot) {
        return SzpontUI::ProfileIO::profile_directory() + "/" + SingleExportJournal::name(slot) + "-data.conf";
    }
    static bool same(file_version_t a, file_version_t b) {
        return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode &&
               a.generation == b.generation && a.changes == b.changes;
    }
    bool transfer(BatchExportJournal::Codec &io) {
        return io.scalar(phase) && phase >= Preparing && phase <= Restored &&
               io.scalar(previous.length) && previous.length > 0 && previous.length <= limit &&
               io.scalar(previous.checksum) && io.token(payload) &&
               (phase == Preparing ? !payload.filesystem : payload.filesystem != 0);
    }
    int capacity() const {
        struct statvfs fs{};
        auto root = SzpontUI::ProfileIO::profile_directory();
        if (root.empty()) return EACCES;
        if (statvfs(root.c_str(), &fs)) return errno == ENOENT ? 0 : errno;
        auto unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
        if (fs.f_flag & ST_RDONLY) return EROFS;
        // Payload, intent and its atomic successor. Actual allocation and
        // fsync remain mandatory even on volumes without accounting.
        if ((fs.f_files && fs.f_favail < 3) || (unit && fs.f_blocks &&
            fs.f_bavail < (previous.length + unit - 1) / unit + 2 * ((2048 + unit - 1) / unit))) return ENOSPC;
        return 0;
    }
    bool current(unsigned slot) const {
        return current_path(path(slot));
    }
    bool can_relink(const SingleExportJournal &record) const {
        return phase == Complete && record.slot >= SingleExportJournal::first_undo &&
               record.slot < SingleExportJournal::slots && record.current() && current(record.slot);
    }
    bool current_path(const std::string &name) const {
        file_version_t named{};
        return !szpont_lversion(name.c_str(), &named) && same(named, payload);
    }
    bool available(const BatchExportJournal &group, size_t row, int fd, const std::atomic<bool> &cancelled) const {
        file_version_t actual{};
        return phase == Prepared && fd >= 0 && !fversion(fd, &actual) && same(actual, payload) &&
               verified(fd, cancelled) && current_path(group.backup_path(row)) && group.current();
    }
    bool verified(int fd, const std::atomic<bool> &cancelled) const {
        struct stat st{};
        file_version_t actual{};
        return fd >= 0 && !fstat(fd, &st) && st.st_uid == getuid() && !(st.st_mode & 0077) &&
               !previous.verify(fd, cancelled) && !fversion(fd, &actual) && same(actual, payload);
    }
    int prepare(unsigned slot, int input, file_version_t expected, const std::atomic<bool> &cancelled) {
        return prepare_named(SingleExportJournal::name(slot) + "-data", input, expected, cancelled);
    }
    int prepare_named(const std::string &name, int input, file_version_t expected, const std::atomic<bool> &cancelled) {
        using namespace SzpontUI;
        SingleExportJournal::Profile data(name);
        if (data.open_locked(true) != ProfileRead::Loaded) return SingleExportJournal::storage_error(errno, EACCES);
        if (data.snapshot([](int, const std::string &) { return true; }) != ProfileRead::Missing) return EEXIST;
        int error = 0;
        std::string message;
        auto result = data.publish([&](FILE *out) {
            unsigned char buffer[16384];
            for (off_t at = 0; at < previous.length;) {
                if (cancelled) { error = ECANCELED; return false; }
                auto n = pread(input, buffer, sizeof buffer, at);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0 || n > previous.length - at || fwrite(buffer, 1, n, out) != size_t(n)) {
                    error = errno ? errno : EIO;
                    return false;
                }
                at += n;
            }
            file_version_t now{};
            if (fversion(input, &now) || !same(now, expected)) { error = EAGAIN; return false; }
            error = SingleExportJournal::flush(out);
            return !error;
        }, {}, message, [&](int fd, const std::string &) {
            return !fversion(fd, &payload) && verified(fd, cancelled);
        });
        if (result != ProfileSave::Saved) return error ? error : SingleExportJournal::storage_error(errno, EIO);
        file_version_t named{};
        if (szpont_lversion((ProfileIO::profile_directory() + "/" + name + ".conf").c_str(), &named) ||
            !same(named, payload)) return EAGAIN;
        phase = Prepared;
        return 0;
    }
    int discard(const SingleExportJournal &record) const {
        if (!record.current()) return EAGAIN;
        auto root = SzpontUI::ProfileIO::profile_directory();
        auto data = path(record.slot);
        auto epoch = szpont_tree_epoch();
        file_version_t named{}, parent{};
        if (!szpont_lversion(data.c_str(), &named)) {
            if (!same(named, payload) || szpont_lversion(root.c_str(), &parent) ||
                szpont_publish_sibling(data.c_str(), nullptr, &payload, nullptr, &parent, epoch)) return EAGAIN;
        } else if (errno != ENOENT) return EIO;
        if (!SzpontUI::sync_parent_directory(data)) return EIO;
        return record.retire();
    }
};
} // namespace SzpontView
