#pragma once

#include "ViewerLocale.hpp"

#include "PngExport.hpp"
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <sys/statvfs.h>

namespace SzpontView {

// Charge only new allocations: a stage becomes its final file by rename.
// Existing PNGs (including a replacement target) remain allocated throughout
// staging; never credit their size against the available space.
class ExportCapacity {
    struct Volume {
        struct statvfs fs{};
        uint64_t unit{}, blocks{}, nodes{};
        bool known{};
        explicit Volume(std::string path, bool find_parent = false) {
            while (!path.empty()) {
                if (!statvfs(path.c_str(), &fs)) { known = true; break; }
                if (!find_parent || errno != ENOENT || path == "/") break;
                auto slash = path.rfind('/');
                if (slash == std::string::npos) break;
                path.resize(slash ? slash : 1);
            }
            unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
        }
        uint64_t rounded(uint64_t bytes) const {
            return unit ? bytes / unit + (bytes % unit != 0) : 0;
        }
        void add(uint64_t bytes) {
            blocks += rounded(bytes);
            ++nodes;
        }
        bool low(uint64_t need) const {
            return known && unit && fs.f_blocks && need > fs.f_bavail;
        }
        bool insufficient(uint64_t need, unsigned files) const {
            return known && ((fs.f_flag & ST_RDONLY) || (fs.f_files && files > fs.f_favail) || low(need));
        }
        std::string shortage(uint64_t need, unsigned files) const {
            if (!known) return tr("unknown");
            if (fs.f_flag & ST_RDONLY) return tr("read-only");
            if (fs.f_files && files > fs.f_favail) return tr("low inodes");
            if (low(need)) return tr("short ") + std::to_string(need - fs.f_bavail) + tr(" blk");
            return unit && fs.f_blocks ? "OK" : tr("unknown");
        }
        std::string describe(bool compact = false) const {
            if (!known) return tr("capacity unknown");
            bool storage = unit && fs.f_blocks;
            std::string result;
            if (fs.f_flag & ST_RDONLY) result = tr("Read-only · ");
            else if (fs.f_files && nodes > fs.f_favail) result = tr("Low inodes · ");
            else if (storage && blocks > fs.f_bavail) result = tr("May not fit · ");
            result += storage ? std::to_string(blocks) + "/" + std::to_string(fs.f_bavail) : "?";
            result += (compact ? tr(" blk · ") : tr(" blocks · ")) + std::to_string(nodes) + "/" +
                (fs.f_files ? std::to_string(fs.f_favail) : "?") + tr(" inodes");
            return result;
        }
    } output, profile;
    unsigned files{}, unknown{};
    bool shared;
public:
    struct Single {
        std::string preview;
        bool blocked{};
    };
    Single single(uint64_t bytes, uint64_t previous, size_t record) const {
        // The private payload and the intent live in the account directory.
        // The intent coexists with its atomic successor only for replacements.
        auto image = output.rounded(bytes);
        auto copy = profile.rounded(previous);
        auto log = profile.rounded(record) * (previous ? 2 : 1);
        auto history = copy + log + (shared ? image : 0);
        // Allow for the intent lock and, for undo, the payload lock.
        unsigned copy_nodes = previous ? 2 : 0;
        unsigned nodes = copy_nodes + (previous ? 3 : 2) + unsigned(shared);
        auto png = output.shortage(image, 1);
        auto account = profile.shortage(history, nodes);
        auto undo = profile.shortage(copy + (shared ? image : 0), copy_nodes + unsigned(shared));
        return {"PNG: " + png + " · " + std::to_string(bytes) + " B" + (shared ? tr(" · shared") : "") +
                "\n" + (previous ? tr("Undo: ") + undo + " · " + std::to_string(previous) + " B · " : "") +
                tr("Account log: ") + account + " ≤" + std::to_string(record * (previous ? 2 : 1)) + " B",
                output.insufficient(image, 1) || profile.insufficient(history, nodes)};
    }
    explicit ExportCapacity(const std::string &folder)
        : output(folder), profile(SzpontUI::ProfileIO::profile_directory(), true),
          shared(output.known && profile.known && output.fs.f_fsid &&
                 output.fs.f_fsid == profile.fs.f_fsid && output.unit == profile.unit) {}
    void png(PngSize size) {
        ++files;
        if (!size.valid()) ++unknown;
        output.add(size.png_bound());
    }
    void journal(size_t bytes, size_t existing, bool sheet = false) {
        auto &disk = shared ? output : profile;
        // Atomic checkpoint alongside the previous record. For a new plan
        // both the initial record and its successor must fit simultaneously.
        disk.add(bytes);
        if (!existing) {
            disk.add(bytes);
            disk.add(0); // allow for creation of the profile lock
            if (!sheet && disk.unit) ++disk.blocks; // lease diagnostic
        } else if (!sheet && bytes > existing) {
            // Later checkpoints coexist with a growing list of stage names.
            disk.blocks += disk.rounded(bytes) - disk.rounded(existing);
        }
    }
    void original(uint64_t bytes) {
        ++files;
        output.add(bytes);
    }
    void backup(uint64_t bytes) {
        auto &disk = shared ? output : profile;
        disk.add(bytes);
        disk.add(0); // private payload lock
    }
    bool insufficient() const {
        return output.insufficient(output.blocks, output.nodes) ||
               (!shared && profile.nodes && profile.insufficient(profile.blocks, profile.nodes));
    }
    std::string summary(bool originals = false) const {
        return std::to_string(files) + (originals ? tr(" copies · est./free: ") : tr(" new PNG · est./free: ")) + output.describe() +
               (unknown ? tr(" · partial") : "");
    }
    std::string log(bool originals = false) const {
        if (shared && originals) return tr("Journal included · replacements need space for both files");
        return shared ? tr("Journal included · PNG upper bound, actual size may be smaller") :
                        tr("Journal est./free: ") + profile.describe();
    }
    std::string destination() const { return output.describe(true); }
    std::string sheet_preview() const {
        return destination() + "\n" + (shared ? tr("1 PNG + log · upper estimate / free") :
            tr("Log: ") + profile.describe(true));
    }
};
} // namespace SzpontView
