#pragma once

#include <atomic>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <map>
#include <set>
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
    constexpr Orientation inverse() const { return transpose ? Orientation{true, flip_y, flip_x} : *this; }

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
    PngSize fit_inside(int longest) const;
    uint64_t png_bound() const;
    bool valid() const {
        return width > 0 && height > 0 && width <= max_side && height <= max_side &&
               int64_t(width) * height <= (16 << 20);
    }
};

// One namespace per preview. Only absent names can become publication targets.
struct PngNames {
    std::set<std::string> reserved;
    std::map<std::string, unsigned> next;
    int choose(const std::string &folder, const std::string &source, bool keep_both,
               const std::atomic<bool> &cancelled, std::string &path, bool original = false);
};

// Half-open rectangle in the oriented image, before viewport zoom and pan.
struct PngRegion {
    int x{}, y{};
    PngSize size;
    PngRegion oriented(PngSize grid, Orientation t) const {
        const auto bounds = grid.oriented(t);
        PngRegion r{t.transpose ? y : x, t.transpose ? x : y, size.oriented(t)};
        if (t.flip_x) r.x = bounds.width - r.x - r.size.width;
        if (t.flip_y) r.y = bounds.height - r.y - r.size.height;
        return r;
    }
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

struct PngSheet {
    int columns{}, cell{}, gap{};
    enum Background { Transparent, White, Black } background{};
    PngSize dimensions(size_t count) const;
    int create(ImagePixels &canvas, size_t count, const std::atomic<bool> &cancelled) const;
    int place(ImagePixels &canvas, size_t index, const ImagePixels &image, Orientation transform,
              PngRegion region, const std::atomic<bool> &cancelled) const;
};

// Native-size, centred layers. A fixed-point split preserves individual
// source columns even at max_side, independently of viewport zoom and pan.
struct PngComparison {
    enum Mode { Beside, Wipe, Difference } mode{};
    PngSheet::Background background{};
    static constexpr int unit = 1 << 16;
    int split{unit / 2};
    PngSize dimensions(PngSize a, PngSize b) const;
    int divider(int width) const { return int((int64_t(width) * split + unit / 2) / unit); }
    void pixel(unsigned char *out, int x, int y, PngSize canvas, const ImagePixels &a,
               Orientation transform, PngRegion region, const ImagePixels &b) const;
};

// Half-open edges in EXIF-normalized source pixels (32 fractional bits).
// Even a full-width edge times twice the maximum output width fits int64_t.
struct SourceWindow {
    static constexpr int64_t unit = 1LL << 32;
    int64_t left{}, top{}, right{}, bottom{};
    static SourceWindow full(PngSize size) { return {0, 0, size.width * unit, size.height * unit}; }
    bool fits(PngSize size) const {
        return size.valid() && left >= 0 && top >= 0 && left < right && top < bottom &&
               right <= size.width * unit && bottom <= size.height * unit;
    }
    bool operator==(const SourceWindow &other) const {
        return left == other.left && top == other.top && right == other.right && bottom == other.bottom;
    }
    SourceWindow subset(PngRegion region, PngSize grid) const;
};

// Resample normalized straight RGBA, before the lossless manual transform.
int resample(const ImagePixels &source, PngSize size, bool nearest, ImagePixels &result,
             const std::atomic<uint64_t> &revision, uint64_t ticket, SourceWindow window);

struct PngProof {
    int64_t length{};
    uint32_t checksum{};
    int measure(int fd, const std::atomic<bool> &cancelled);
    int verify(int fd, const std::atomic<bool> &cancelled) const;
    int verify_png(int fd, const std::atomic<bool> &cancelled, PngSize expected) const;
    int copy(int input, int output, const std::atomic<bool> &cancelled, file_version_t &staged,
             bool record_checksum = false);
};

// Measurement freezes the actual encoder output. No destination or live
// viewport state is needed to stage it again on a different volume.
struct PreparedPng {
    std::string bytes;
    PngSize dimensions;
    PngProof proof;
    size_t size() const { return bytes.size(); }
    int stage(int fd, const std::atomic<bool> &cancelled, file_version_t &staged) const;
};
int measure_png(std::shared_ptr<const PreparedPng> &result, size_t limit, const ImagePixels &image,
                Orientation transform, PngRegion region, const std::atomic<bool> &cancelled,
                const PngComparison *layout = nullptr, const ImagePixels *reference = nullptr);

// Returns zero or an errno value. The caller owns the private staging fd.
int encode_png(int fd, const ImagePixels &image, Orientation transform, PngRegion region, const std::atomic<bool> &cancelled,
               file_version_t &staged, PngProof *proof = nullptr,
               const PngComparison *layout = nullptr, const ImagePixels *reference = nullptr);
int encode_png(std::string &bytes, size_t limit, const ImagePixels &image, Orientation transform,
               PngRegion region, const std::atomic<bool> &cancelled,
               const PngComparison *layout = nullptr, const ImagePixels *reference = nullptr);

} // namespace SzpontView
