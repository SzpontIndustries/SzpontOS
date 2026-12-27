#pragma once

#include <atomic>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <string>

namespace SzpontView {

struct PngSize {
    int width{}, height{};
    bool operator==(const PngSize &other) const { return width == other.width && height == other.height; }
    PngSize oriented(int rotation) const {
        return rotation == 90 || rotation == 270 ? PngSize{height, width} : *this;
    }
    static constexpr int max_side = 16384;
    bool valid() const {
        return width > 0 && height > 0 && width <= max_side && height <= max_side &&
               int64_t(width) * height <= (16 << 20);
    }
};

// Keep straight RGBA; premultiplication for Pixman would lose transparent RGB.
struct ImagePixels {
    int width{}, height{};
    std::unique_ptr<unsigned char[]> rgba;

    PngSize oriented_size(int rotation) const {
        return PngSize{width, height}.oriented(rotation);
    }

    const unsigned char *pixel(int x, int y, int rotation) const {
        int sx = x, sy = y;
        switch (rotation) {
        case 90:  sx = y; sy = height - 1 - x; break;
        case 180: sx = width - 1 - x; sy = height - 1 - y; break;
        case 270: sx = width - 1 - y; sy = x; break;
        }
        return rgba.get() + 4 * (sy * width + sx);
    }
};

// Resample normalized straight RGBA, before the lossless manual rotation.
int resample(const ImagePixels &source, PngSize size, bool nearest, ImagePixels &result,
             const std::atomic<uint64_t> &revision, uint64_t ticket);

// Returns zero or an errno value. The caller owns the private staging fd.
int encode_png(int fd, const ImagePixels &image, int rotation, PngSize size, const std::atomic<bool> &cancelled,
               file_version_t &staged);
int encode_png(std::string &bytes, size_t limit, const ImagePixels &image, int rotation,
               const std::atomic<bool> &cancelled);

} // namespace SzpontView
