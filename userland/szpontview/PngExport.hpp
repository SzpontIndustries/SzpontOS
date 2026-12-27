#pragma once

#include <atomic>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <string>

namespace SzpontView {

// Swap the normalized axes first, then reflect in display coordinates.
struct Orientation {
    bool transpose{}, flip_x{}, flip_y{};

    constexpr bool operator==(Orientation other) const {
        return transpose == other.transpose && flip_x == other.flip_x && flip_y == other.flip_y;
    }
    bool operator!=(Orientation other) const { return !(*this == other); }
    constexpr Orientation clockwise() const { return {!transpose, !flip_y, flip_x}; }
    constexpr Orientation counterclockwise() const { return {!transpose, flip_y, !flip_x}; }

    constexpr int index(int x, int y, int width, int height) const {
        if (flip_x) x = (transpose ? height : width) - 1 - x;
        if (flip_y) y = (transpose ? width : height) - 1 - y;
        return transpose ? x * width + y : y * width + x;
    }
};

struct PngSize {
    int width{}, height{};
    bool operator==(const PngSize &other) const { return width == other.width && height == other.height; }
    constexpr PngSize oriented(Orientation transform) const {
        return transform.transpose ? PngSize{height, width} : *this;
    }
    static constexpr int max_side = 16384;
    bool valid() const {
        return width > 0 && height > 0 && width <= max_side && height <= max_side &&
               int64_t(width) * height <= (16 << 20);
    }
};

// Half-open rectangle in the oriented image, before viewport zoom and pan.
struct PngRegion {
    int x{}, y{};
    PngSize size;
    bool operator==(const PngRegion &other) const {
        return x == other.x && y == other.y && size == other.size;
    }
    bool fits(PngSize image) const {
        return image.valid() && size.valid() && x >= 0 && y >= 0 &&
               x <= image.width - size.width && y <= image.height - size.height;
    }
};

// Keep straight RGBA; premultiplication for Pixman would lose transparent RGB.
struct ImagePixels {
    int width{}, height{};
    std::unique_ptr<unsigned char[]> rgba;

    PngSize oriented_size(Orientation transform = {}) const {
        return PngSize{width, height}.oriented(transform);
    }

    const unsigned char *pixel(int x, int y, Orientation transform = {}) const {
        return rgba.get() + 4 * transform.index(x, y, width, height);
    }
};

// Resample normalized straight RGBA, before the lossless manual transform.
int resample(const ImagePixels &source, PngSize size, bool nearest, ImagePixels &result,
             const std::atomic<uint64_t> &revision, uint64_t ticket);

// Returns zero or an errno value. The caller owns the private staging fd.
int encode_png(int fd, const ImagePixels &image, Orientation transform, PngRegion region, const std::atomic<bool> &cancelled,
               file_version_t &staged);
int encode_png(std::string &bytes, size_t limit, const ImagePixels &image, Orientation transform,
               PngRegion region, const std::atomic<bool> &cancelled);

} // namespace SzpontView
