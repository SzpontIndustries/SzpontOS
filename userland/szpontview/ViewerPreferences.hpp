#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <array>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace SzpontView {

struct ViewerPreferences {
    static constexpr std::array<int, 8> delays{1, 2, 3, 5, 10, 15, 30, 60};
    bool fit{true};
    float zoom{1};
    int seconds{5};
    bool loop{}, forward{true};

    std::string describe() const {
        return (fit ? std::string("Fit") : std::to_string(int(zoom * 100 + .5f)) + "%") +
               " · " + std::to_string(seconds) + "s · " + (forward ? "Forward" : "Reverse") +
               (loop ? " · Loop on" : " · Loop off");
    }
};

struct ViewerProfile {
    ViewerPreferences values;
    file_version_t version{};
    bool damaged{};

    static std::string name() { return "szpontview-defaults-" + std::to_string(getuid()); }

    bool operator==(const ViewerProfile &other) const {
        return version.filesystem == other.version.filesystem && version.inode == other.version.inode &&
               version.generation == other.version.generation && version.changes == other.version.changes &&
               damaged == other.damaged;
    }

    // Fixed layout, independent of struct padding. Keep the exact zoom used by
    // the renderer, including small scales reached by zooming in from Fit.
    using Record = std::array<unsigned char, 16>;
    static Record encode(const ViewerPreferences &p) {
        Record bytes{'S', 'V', 'P', '1', p.fit, p.loop, p.forward, static_cast<unsigned char>(p.seconds)};
        static_assert(sizeof(float) == 4);
        memcpy(bytes.data() + 8, &p.zoom, 4);
        uint32_t crc = crc32(0, bytes.data(), 12);
        memcpy(bytes.data() + 12, &crc, 4);
        return bytes;
    }

    static bool load(int fd, ViewerProfile &out) {
        struct stat st{};
        if (fstat(fd, &st) || st.st_uid != getuid() || st.st_nlink != 1 || (st.st_mode & 0077) ||
            fversion(fd, &out.version) || !out.version.filesystem) return false;
        // Retain a malformed file's identity for an explicit, version-checked reset.
        out.damaged = true;
        Record bytes{};
        if (st.st_size != off_t(bytes.size())) return true;
        for (size_t pos = 0; pos < bytes.size();) {
            ssize_t n = read(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        ViewerPreferences p{bool(bytes[4]), 1, bytes[7], bool(bytes[5]), bool(bytes[6])};
        memcpy(&p.zoom, bytes.data() + 8, 4);
        if (!(p.zoom >= 1.0f / 16384 && p.zoom <= 10) || (p.fit && p.zoom != 1) ||
            std::find(p.delays.begin(), p.delays.end(), p.seconds) == p.delays.end() || encode(p) != bytes)
            return true;
        out.values = p;
        out.damaged = false;
        return true;
    }

    SzpontUI::ProfileSave save(ViewerPreferences desired, bool reset, ViewerProfile &published,
                               std::string &error) const {
        using namespace SzpontUI;
        const auto bytes = encode(reset ? ViewerPreferences{} : desired);
        ProfileIO::ProfileFile file(name());
        ViewerProfile current;
        auto state = file.open_locked(true);
        if (state == ProfileRead::Loaded) state = ProfileIO::snapshot(file, current, load);
        if (state == ProfileRead::Unreadable) {
            error = "Cannot read private viewer defaults";
            return ProfileSave::Failed;
        }
        if (state == ProfileRead::Conflict || !(current == *this) || (current.damaged && !reset)) {
            error = "Viewer defaults changed or damaged";
            return ProfileSave::Conflict;
        }
        return file.publish([&](FILE *f) { return fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size(); },
            {}, error, [&](int fd, const std::string &) {
                return load(fd, published) && !published.damaged && encode(published.values) == bytes;
            });
    }
};

} // namespace SzpontView
