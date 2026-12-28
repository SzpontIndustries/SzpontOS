#pragma once

#include "ViewerLocale.hpp"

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
        return (fit ? std::string(tr("Fit")) : std::to_string(int(zoom * 100 + .5f)) + "%") +
               " · " + std::to_string(seconds) + "s · " + (forward ? tr("Forward") : tr("Reverse")) +
               (loop ? tr(" · Loop on") : tr(" · Loop off"));
    }
};

struct ViewerProfile {
    ViewerPreferences values;
    file_version_t version{}, directory{};
    bool damaged{};

    static std::string name() { return "szpontview-defaults-" + std::to_string(getuid()); }

    static bool same(const file_version_t &a, const file_version_t &b) {
        return a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
    }

    static bool exact(const file_version_t &a, const file_version_t &b) {
        return same(a, b) && a.changes == b.changes;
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

    static bool private_file(int fd, file_version_t &version, off_t &size) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() || st.st_nlink != 1 ||
            (st.st_mode & 0077) || fversion(fd, &version) || !version.filesystem) return false;
        size = st.st_size;
        return true;
    }

    static bool read_bytes(int fd, unsigned char *data, size_t size) {
        for (size_t pos = 0; pos < size;) {
            ssize_t n = read(fd, data + pos, size - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return true;
    }

    static bool load(int fd, ViewerProfile &out) {
        off_t size;
        if (!private_file(fd, out.version, size)) return false;
        // Retain a malformed file's identity for an explicit, version-checked reset.
        out.damaged = true;
        Record bytes{};
        if (size != off_t(bytes.size())) return true;
        if (!read_bytes(fd, bytes.data(), bytes.size())) return false;
        out.damaged = !decode(bytes, out.values);
        return true;
    }

    static bool decode(const Record &bytes, ViewerPreferences &values) {
        ViewerPreferences p{bool(bytes[4]), 1, bytes[7], bool(bytes[5]), bool(bytes[6])};
        memcpy(&p.zoom, bytes.data() + 8, 4);
        if (!(p.zoom >= 1.0f / 16384 && p.zoom <= 10) || (p.fit && p.zoom != 1) ||
            std::find(p.delays.begin(), p.delays.end(), p.seconds) == p.delays.end() || encode(p) != bytes)
            return false;
        values = p;
        return true;
    }
};

enum class DefaultsAction { Start, Observe, Reload, Save, Reset, Retry, Discard };

struct DefaultsPending {
    file_version_t directory{}, record{};
    ViewerPreferences desired;
    bool cleanup{};
};

} // namespace SzpontView
