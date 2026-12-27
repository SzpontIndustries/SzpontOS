#pragma once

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
        explicit Volume(const std::string &path) {
            known = !path.empty() && !statvfs(path.c_str(), &fs);
            unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
        }
        uint64_t rounded(uint64_t bytes) const {
            return unit ? bytes / unit + (bytes % unit != 0) : 0;
        }
        void add(uint64_t bytes) {
            blocks += rounded(bytes);
            ++nodes;
        }
        std::string describe(bool compact = false) const {
            if (!known) return "capacity unknown";
            bool storage = unit && fs.f_blocks;
            std::string result;
            if (fs.f_flag & ST_RDONLY) result = "Read-only · ";
            else if (fs.f_files && nodes > fs.f_favail) result = "Low inodes · ";
            else if (storage && blocks > fs.f_bavail) result = "May not fit · ";
            result += storage ? std::to_string(blocks) + "/" + std::to_string(fs.f_bavail) : "?";
            result += (compact ? " blk · " : " blocks · ") + std::to_string(nodes) + "/" +
                (fs.f_files ? std::to_string(fs.f_favail) : "?") + " inodes";
            return result;
        }
    } output, profile;
    unsigned files{}, unknown{};
    bool shared;
public:
    explicit ExportCapacity(const std::string &folder)
        : output(folder), profile(SzpontUI::ProfileIO::profile_directory()),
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
    std::string summary(bool originals = false) const {
        return std::to_string(files) + (originals ? " copies · est./free: " : " new PNG · est./free: ") + output.describe() +
               (unknown ? " · partial" : "");
    }
    std::string log(bool originals = false) const {
        if (shared && originals) return "Journal included · replacements need space for both files";
        return shared ? "Journal included · PNG upper bound, actual size may be smaller" :
                        "Journal est./free: " + profile.describe();
    }
    std::string sheet_preview() const {
        return output.describe(true) + "\n" + (shared ? "1 PNG + log · upper estimate / free" :
            "Log: " + profile.describe(true));
    }
};
} // namespace SzpontView
