#pragma once

#include "ViewerLocale.hpp"

#include "BatchExportJournal.hpp"

namespace SzpontView {

// Each checkpoint replaces an exact slot version under its profile lock. Hold
// the profile lock only during worker operations, never across a UI prompt.
struct SingleExportJournal {
    using Profile = SzpontUI::ProfileIO::ProfileFile;
    // Independent quotas, with a single cursor for the PNG log.
    static constexpr unsigned first_sheet = 32, first_undo = 64, slots = 96;
    static constexpr size_t comparison_limit = 2048 + 2 * 4096;
    static constexpr uint32_t legacy_stage = 0x31534853, legacy_plan = 0x32534853; // SHS1/2
    static constexpr uint32_t sheet_stage = 0x33534853, sheet_plan = 0x34534853; // SHS3/4
    unsigned slot{slots};
    file_version_t version{};

    static int storage_error(int cause, int fallback) {
        auto type = BatchExportJournal::classify(cause);
        return type == BatchExportJournal::Failure::Quota || type == BatchExportJournal::Failure::Space ? cause : fallback;
    }
    static int flush(FILE *out) {
        // Capture the cause before ProfileFile cleans up its private stage.
        if (fflush(out) || ferror(out) || fsync(fileno(out))) return errno ? errno : EIO;
        return 0;
    }

    // Single sheets and paginated batches use identical source pins and
    // stage names. Only one journal owns a given rename intent.
    static bool sheet_input(BatchExportJournal::Codec &io, std::string &path,
                            file_version_t &parent, file_version_t &source) {
        return io.path(path, 4095) && !path.empty() && io.token(parent) && parent.filesystem &&
               io.token(source) && source.filesystem;
    }
    static bool stage_name(const std::string &path) {
        auto leaf = path.substr(path.rfind('/') + 1);
        return leaf.size() == 24 && !leaf.compare(0, 12, ".szpontview-") &&
               leaf.find_first_not_of("0123456789abcdef", 12) == std::string::npos;
    }
    // The old stage is only a negative witness after publication. Move its
    // recorded name with the result; never create or remove either file.
    static std::string relocated(const std::string &folder, const std::string &path) {
        return folder + (folder == "/" ? "" : "/") + path.substr(path.rfind('/') + 1);
    }
    enum class Match { Verified, Missing, Changed, Ambiguous, TooLong };
    static Match candidate(const std::string &path, const std::string &stage, file_version_t expected) {
        if (path.size() > 255 || stage.size() > 255) return Match::TooLong;
        struct stat st{};
        if (lstat(path.c_str(), &st)) return errno == ENOENT ? Match::Missing : Match::Changed;
        if (!S_ISREG(st.st_mode)) return Match::Changed;
        if (st.st_nlink != 1) return Match::Ambiguous;
        file_version_t named{};
        if (!szpont_lversion(stage.c_str(), &named) || errno != ENOENT) return Match::Ambiguous;
        return expected.filesystem && !szpont_lversion(path.c_str(), &named) &&
            named.filesystem == expected.filesystem && named.inode == expected.inode &&
            named.generation == expected.generation && named.changes == expected.changes ? Match::Verified : Match::Changed;
    }
    static const char *describe(Match match) {
        switch (match) {
        case Match::Verified: return tr("Verified");
        case Match::Missing: return tr("Missing");
        case Match::Ambiguous: return tr("Ambiguous name or links");
        case Match::TooLong: return tr("Path too long");
        default: return tr("Changed or unavailable");
        }
    }

    static std::string name(unsigned i) {
        return (i < first_sheet ? "szpontview-png-" : i < first_undo ? "szpontview-sheet-" : "szpontview-undo-") +
               std::to_string(getuid()) + "-" + std::to_string(i % first_sheet);
    }
    static std::string path(unsigned i) {
        return SzpontUI::ProfileIO::profile_directory() + "/" + name(i) + ".conf";
    }
    static bool present(unsigned i) {
        file_version_t v{};
        return !szpont_lversion(path(i).c_str(), &v) || errno != ENOENT;
    }
    bool read_record(int fd, file_version_t &v, std::string &bytes) const {
        struct stat st{};
        const off_t limit = slot >= first_sheet && slot < first_undo ? (24 << 20) : comparison_limit;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() ||
            st.st_nlink != 1 || (st.st_mode & 0077) || st.st_size < 8 || st.st_size > limit ||
            fversion(fd, &v) || !v.filesystem) return false;
        bytes.resize(st.st_size);
        for (size_t at = 0; at < bytes.size();) {
            auto n = read(fd, bytes.data() + at, bytes.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            at += n;
        }
        return true;
    }
    int create(std::unique_ptr<Profile> &lock, const std::string &bytes, bool &unchanged, bool sheet, bool undo = false) {
        using namespace SzpontUI;
        unchanged = true;
        unsigned first = undo ? first_undo : sheet ? first_sheet : 0;
        for (unsigned i = first; i < first + first_sheet; ++i) {
            if (present(i)) continue;
            lock = std::make_unique<Profile>(name(i));
            if (lock->open_locked(true) != ProfileRead::Loaded) return storage_error(errno, EACCES);
            if (lock->snapshot([](int, const std::string &) { return true; }) != ProfileRead::Missing) continue;
            slot = i;
            std::string error;
            int cause = 0;
            auto result = lock->publish([&](FILE *out) {
                cause = fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size() ? flush(out) : errno ? errno : EIO;
                return !cause;
            }, {}, error, [&](int fd, const std::string &) {
                std::string check;
                return read_record(fd, version, check) && check == bytes;
            });
            unchanged = result == ProfileSave::Failed;
            return result == ProfileSave::Saved ? 0 : cause ? cause : storage_error(errno, EIO);
        }
        return ENOSPC;
    }
    bool load(Profile &lock, std::string &bytes) {
        using namespace SzpontUI;
        return lock.open_locked(true) == ProfileRead::Loaded &&
            lock.snapshot([&](int fd, const std::string &) {
                return read_record(fd, version, bytes);
            }) == ProfileRead::Loaded;
    }
    bool current() const {
        file_version_t v{};
        return version.filesystem && !szpont_lversion(path(slot).c_str(), &v) &&
            v.filesystem == version.filesystem && v.inode == version.inode &&
            v.generation == version.generation && v.changes == version.changes;
    }
    int retire() const {
        auto root = SzpontUI::ProfileIO::profile_directory();
        auto record = path(slot);
        file_version_t parent{};
        auto epoch = szpont_tree_epoch();
        if (szpont_lversion(root.c_str(), &parent) ||
            szpont_publish_sibling(record.c_str(), nullptr, &version, nullptr, &parent, epoch)) return EAGAIN;
        return SzpontUI::sync_parent_directory(record) ? 0 : EIO;
    }
};
} // namespace SzpontView
