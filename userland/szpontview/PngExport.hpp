#pragma once

#include <atomic>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <string>

namespace SzpontView {

// Keep straight RGBA; premultiplication for Pixman would lose transparent RGB.
struct ImagePixels {
    int width{}, height{};
    std::unique_ptr<unsigned char[]> rgba;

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

// Returns zero or an errno value. The caller owns the private staging fd.
int encode_png(int fd, const ImagePixels &image, int rotation, const std::atomic<bool> &cancelled,
               file_version_t &staged);
int encode_png(std::string &bytes, size_t limit, const ImagePixels &image, int rotation,
               const std::atomic<bool> &cancelled);

} // namespace SzpontView
