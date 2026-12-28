#pragma once

#include <SzpontUI/Gfx/ImageOrientation.hpp>

// Decode only from the verified descriptor's bytes. The path-based artwork
// loader would reopen a potentially different file after the sample read.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_SIMD
#define STBI_NO_THREAD_LOCALS
#define STBI_NO_FAILURE_STRINGS
#define STBI_MAX_DIMENSIONS 4096
#define STBI_MALLOC(n) ((size_t)(n) <= 32u * 1024 * 1024 ? malloc(n) : nullptr)
#define STBI_REALLOC(p,n) ((size_t)(n) <= 32u * 1024 * 1024 ? realloc(p,n) : nullptr)
#define STBI_FREE(p) free(p)
#include <stb_image.h>

namespace SzpontUI {

template<class Cancelled>
static std::shared_ptr<BitmapSurface> picker_thumbnail(int fd, off_t length, const char *sample,
                                                       size_t used, Size box, Cancelled cancelled) {
    if (length <= 0 || length > 4 * 1024 * 1024 || used > size_t(length) || box.is_empty()) return {};
    std::vector<unsigned char> data(length);
    memcpy(data.data(), sample, used);
    while (used < data.size()) {
        if (cancelled()) return {};
        ssize_t count = read(fd, data.data() + used, std::min<size_t>(65536, data.size() - used));
        if (count > 0) used += count;
        else if (!count || errno != EINTR) return {};
    }
    int w, h, channels;
    if (cancelled() || !stbi_info_from_memory(data.data(), length, &w, &h, &channels) ||
        w <= 0 || h <= 0 || int64_t(w) * h > 4194304) return {};
    auto orientation = ImageOrientation::from_jpeg(data.data(), data.size(), cancelled);
    if (cancelled()) return {};
    std::unique_ptr<unsigned char, decltype(&stbi_image_free)> pixels(
        stbi_load_from_memory(data.data(), length, &w, &h, &channels, 4), stbi_image_free);
    if (!pixels || cancelled()) return {};
    if (orientation.swaps_axes()) std::swap(w, h);
    double scale = std::min({1.0, double(std::min(box.width, 768)) / w, double(std::min(box.height, 512)) / h});
    auto result = std::make_shared<BitmapSurface>(std::max(1, int(w * scale)), std::max(1, int(h * scale)));
    for (int y = 0; y < result->height(); ++y) {
        if (cancelled()) return {};
        for (int x = 0; x < result->width(); ++x) {
            auto p = pixels.get() + 4 * orientation.index(x * w / result->width(), y * h / result->height(), w, h);
            result->set_pixel(x, y, Color(p[0] * p[3] / 255, p[1] * p[3] / 255, p[2] * p[3] / 255, p[3]));
        }
    }
    return result;
}

}
