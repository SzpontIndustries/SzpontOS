#pragma once

#include <SzpontUI/Core/Utf8.hpp>
#include <atomic>
#include <memory>
#include <string_view>
#include <zlib.h>

namespace Szponter::FileOperations {

// Validate the complete compressed raster without allocating a second image.
// For direct colour and grayscale every sample value is legal, so validating
// the filter and exact scanline lengths suffices; no palette lookup is needed.
inline bool readable_clipboard_png(std::string_view bytes, const std::atomic<bool> &stop) {
    if (bytes.substr(0, 8) != "\x89PNG\r\n\x1a\n") return false;
    bytes.remove_prefix(8);
    auto word = [](const char *p) {
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) value = (value << 8) | uint8_t(p[i]);
        return value;
    };
    z_stream stream{};
    if (inflateInit(&stream) != Z_OK) return false;
    std::unique_ptr<z_stream, decltype(&inflateEnd)> cleanup(&stream, inflateEnd);
    size_t stride = 0, expected = 0;
    unsigned color = 0;
    bool data = false, ended = false, palette = false, transparency = false;
    unsigned char block[16384];
    while (bytes.size() >= 12 && !stop) {
        size_t n = word(bytes.data());
        if (n > bytes.size() - 12) return false;
        auto type = bytes.substr(4, 4);
        for (char c : type)
            if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z')) return false;
        auto *p = reinterpret_cast<const Bytef *>(bytes.data() + 8);
        if (type[2] >= 'a' || crc32(0, p - 4, n + 4) != word(bytes.data() + 8 + n)) return false;
        if (!stride) {
            if (type != "IHDR" || n != 13) return false;
            size_t w = word(bytes.data() + 8), h = word(bytes.data() + 12);
            color = p[9];
            unsigned channels = color == 6 ? 4 : color == 2 ? 3 : color == 4 ? 2 : color == 0 ? 1 : 0;
            if (!w || !h || w > 16384 || h > 16384 || w * h > (16u << 20) || !channels ||
                p[8] != 8 || p[10] || p[11] || p[12]) return false;
            stride = 1 + w * channels;
            expected = stride * h;
        } else if (type == "IDAT") {
            data = true;
            stream.next_in = const_cast<Bytef *>(p);
            stream.avail_in = n;
            while (stream.avail_in) {
                if (ended || stop) return false;
                size_t offset = stream.total_out;
                stream.next_out = block;
                stream.avail_out = sizeof(block);
                int rc = inflate(&stream, Z_NO_FLUSH);
                ended = rc == Z_STREAM_END;
                if ((!ended && rc != Z_OK) || stream.total_out > expected) return false;
                for (size_t i = (stride - offset % stride) % stride; i < stream.total_out - offset; i += stride)
                    if (block[i] > 4) return false;
            }
        } else if (type == "IEND") {
            return !n && bytes.size() == 12 && ended && stream.total_out == expected;
        } else if (type == "PLTE") {
            if (palette || data || transparency || !(color & 2) || !n || n % 3 || n > 768) return false;
            palette = true;
        } else if (type == "tRNS") {
            if (transparency || data || (color != 0 && color != 2) || n != (color ? 6u : 2u)) return false;
            transparency = true;
        } else if (type[0] < 'a' || (data && !ended)) return false;
        bytes.remove_prefix(n + 12);
    }
    return false;
}

} // namespace Szponter::FileOperations
