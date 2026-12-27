#pragma once

#include <SzpontSession/SettingsJournal.hpp>
#include "settings_wallpaper_handoff.hpp"
#include <SzpontUI/Gfx/BitmapSurface.hpp>
#include <SzpontUI/Gfx/ImageOrientation.hpp>
#include <array>
#include <cstdlib>
#include <memory>
#include <string_view>

// Same codecs and bounds as load_artwork, but decode the reviewed snapshot
// directly: opening a backup must not create files in the destination account.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_SIMD
#define STBI_NO_THREAD_LOCALS
#define STBI_MAX_DIMENSIONS 8192
// A malformed PNG can inflate far beyond the dimensions in its IHDR.
// Allow the decoder's doubling buffer for 20 MP at 16 bits per channel.
#define STBI_MALLOC(n) ((n) <= (320u << 20) ? malloc(n) : nullptr)
#define STBI_REALLOC(p,n) ((n) <= (320u << 20) ? realloc(p,n) : nullptr)
#define STBI_FREE(p) free(p)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "../../third_party/stb/stb_image.h"
#pragma GCC diagnostic pop
#undef STBI_MALLOC
#undef STBI_REALLOC
#undef STBI_FREE

namespace SettingsTransfer::Wallpaper {
inline constexpr std::string_view header = "SzpontWallpaper/1\n";
inline constexpr size_t max_bytes = WallpaperHandoff::limit;
inline constexpr size_t limit = header.size() + 16 + max_bytes;

// Two unsigned little-endian words followed by exactly length raw bytes.
inline bool append(std::string &out, std::string_view data) {
    if (data.empty() || data.size() > max_bytes) return false;
    out += header;
    auto put = [&](uint64_t n) {
        for (int i = 0; i < 8; ++i, n >>= 8) out.push_back(char(n & 255));
    };
    put(data.size());
    put(settings_hash(data.data(), data.size()));
    out += data;
    return true;
}

inline bool consume(std::string_view &tail, std::string_view &data) {
    if (tail.size() < header.size() + 16 || tail.substr(0, header.size()) != header) return false;
    tail.remove_prefix(header.size());
    auto get = [&] {
        uint64_t n = 0;
        for (int i = 7; i >= 0; --i) n = (n << 8) | uint8_t(tail[i]);
        tail.remove_prefix(8);
        return n;
    };
    auto size = get();
    auto checksum = get();
    if (!size || size > max_bytes || size > tail.size()) return false;
    data = tail.substr(0, size);
    tail.remove_prefix(size);
    return settings_hash(data.data(), size) == checksum;
}

struct Image {
    std::string bytes;
    SzpontUI::BitmapSurface preview{352, 168};
    bool desktop_preview{};
};
using Snapshot = std::shared_ptr<const Image>;

// stb skips PNG CRCs, so also check the source before sealing it in a backup.
inline bool valid_chunks(std::string_view chunks) {
    static constexpr auto table = [] {
        std::array<uint32_t, 256> values{};
        for (unsigned i = 0; i < values.size(); ++i) {
            uint32_t c = i;
            for (int j = 0; j < 8; ++j) c = (c >> 1) ^ ((c & 1) ? 0xedb88320u : 0u);
            values[i] = c;
        }
        return values;
    }();
    auto word = [](const char *p) {
        uint32_t n = 0;
        for (int i = 0; i < 4; ++i) n = (n << 8) | uint8_t(p[i]);
        return n;
    };
    while (chunks.size() >= 12) {
        size_t n = word(chunks.data());
        if (n > chunks.size() - 12) return false;
        uint32_t crc = 0xffffffffu;
        for (unsigned char c : chunks.substr(4, n + 4)) crc = table[(crc ^ c) & 255] ^ (crc >> 8);
        if (~crc != word(chunks.data() + 8 + n)) return false;
        if (chunks.substr(4, 4) == "IEND") return !n && chunks.size() == 12;
        chunks.remove_prefix(12 + n);
    }
    return false;
}

inline bool decode(std::string_view data, Snapshot *out, SzpontUI::Size screen = {}) {
    // stb tolerates missing end markers on some partially decoded images.
    if (data.size() < 12 || data.size() > max_bytes) return false;
    if (data.substr(0, 8) == "\x89PNG\r\n\x1a\n") {
        if (!valid_chunks(data.substr(8))) return false;
    } else if (data.substr(0, 2) != "\xff\xd8" || data.substr(data.size() - 2) != "\xff\xd9") return false;
    auto *raw = reinterpret_cast<const unsigned char *>(data.data());
    int w{}, h{}, channels{};
    if (!stbi_info_from_memory(raw, data.size(), &w, &h, &channels) || w < 1 || h < 1 ||
        w > 8192 || h > 8192 || int64_t(w) * h > 20000000) return false;
    std::unique_ptr<unsigned char, decltype(&stbi_image_free)> pixels(
        stbi_load_from_memory(raw, data.size(), &w, &h, &channels, 4), stbi_image_free);
    if (!pixels) return false;
    if (!out) return true;
    auto image = std::make_shared<Image>();
    image->bytes = data;
    auto orientation = SzpontUI::ImageOrientation::from_jpeg(raw, data.size());
    if (orientation.swaps_axes()) std::swap(w, h);
    auto &thumb = image->preview;
    if (screen.width > 0 && screen.height > 0) {
        // Match WallpaperManager's centred cover crop and black alpha matte.
        double ratio = std::min(960.0 / screen.width, 540.0 / screen.height);
        thumb.resize(std::max(1, int(screen.width * ratio + .5)), std::max(1, int(screen.height * ratio + .5)));
        image->desktop_preview = true;
    }
    double scale = std::min(double(w) / thumb.width(), double(h) / thumb.height());
    for (int y = 0; y < thumb.height(); ++y) {
        int sy = int((h - thumb.height() * scale) / 2 + (y + 0.5) * scale);
        for (int x = 0; x < thumb.width(); ++x) {
            int sx = int((w - thumb.width() * scale) / 2 + (x + 0.5) * scale);
            auto p = pixels.get() + 4 * orientation.index(sx, sy, w, h);
            thumb.set_pixel(x, y, SzpontUI::Color(p[0] * p[3] / 255, p[1] * p[3] / 255, p[2] * p[3] / 255,
                                                  image->desktop_preview ? 255 : p[3]));
        }
    }
    *out = std::move(image);
    return true;
}
} // namespace SettingsTransfer::Wallpaper
