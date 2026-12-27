#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace SzpontUI {

class ImageOrientation {
public:
    template<typename Cancelled>
    static ImageOrientation from_jpeg(const unsigned char *data, size_t size, Cancelled cancelled) {
        if (size < 2 || data[0] != 0xff || data[1] != 0xd8) return {};
        for (size_t pos = 2; pos < size && data[pos] == 0xff;) {
            if (cancelled()) break;
            do { ++pos; } while (pos < size && data[pos] == 0xff);
            if (pos == size) break;
            const unsigned marker = data[pos++];
            // Never interpret compressed scan data as metadata.
            if (!marker || marker == 0xda || marker == 0xd9) break;
            if (marker == 1 || (marker >= 0xd0 && marker <= 0xd8)) continue;
            if (size - pos < 2) break;
            const size_t length = (data[pos] << 8) | data[pos + 1];
            if (length < 2 || length > size - pos) break;
            if (marker == 0xe1) {
                const int value = exif_value(data + pos + 2, length - 2);
                if (value) return ImageOrientation(value);
            }
            pos += length;
        }
        return {};
    }

    static ImageOrientation from_jpeg(const unsigned char *data, size_t size) {
        return from_jpeg(data, size, [] { return false; });
    }

    bool swaps_axes() const { return transpose_; }

    // Undo display-space reflections, then transpose back into the decoded raster.
    int index(int x, int y, int width, int height) const {
        if (flip_x_) x = width - 1 - x;
        if (flip_y_) y = height - 1 - y;
        return transpose_ ? x * height + y : y * width + x;
    }

private:
    ImageOrientation() = default;
    explicit ImageOrientation(int value)
        : transpose_(value >= 5),
          flip_x_(value == 2 || value == 3 || value == 6 || value == 7),
          flip_y_(value == 3 || value == 4 || value == 7 || value == 8) {}

    // Only inspect IFD0 inside this APP1 segment. Orientation is one inline SHORT.
    static int exif_value(const unsigned char *p, size_t size) {
        if (size < 14 || std::memcmp(p, "Exif\0\0", 6)) return 0;
        p += 6;
        size -= 6;
        const bool little = p[0] == 'I' && p[1] == 'I';
        if (!little && !(p[0] == 'M' && p[1] == 'M')) return 0;
        auto word = [little](const unsigned char *b) -> uint32_t {
            return little ? b[0] | (b[1] << 8) : (b[0] << 8) | b[1];
        };
        auto dword = [&](const unsigned char *b) {
            return little ? word(b) | (word(b + 2) << 16) : (word(b) << 16) | word(b + 2);
        };
        if (word(p + 2) != 42) return 0;
        const size_t offset = dword(p + 4);
        if (offset < 8 || offset > size - 2) return 0;
        const size_t count = word(p + offset);
        if (count > (size - offset - 2) / 12) return 0;
        for (size_t i = 0; i < count; ++i) {
            const auto *entry = p + offset + 2 + i * 12;
            if (word(entry) != 0x0112 || word(entry + 2) != 3 || dword(entry + 4) != 1) continue;
            const int value = word(entry + 8);
            if (value >= 1 && value <= 8) return value;
        }
        return 0;
    }

    bool transpose_{}, flip_x_{}, flip_y_{};
};

} // namespace SzpontUI
