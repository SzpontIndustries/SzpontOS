#include "PngExport.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace SzpontView {
PngSize PngSize::fit_inside(int longest) const {
    int side = std::max(width, height);
    if (longest <= 0 || side <= longest) return *this;
    auto scale = [&](int n) { return std::max(1, (n * longest + side / 2) / side); };
    return {scale(width), scale(height)};
}

int PngNames::choose(const std::string &folder, const std::string &source, bool keep_both,
                     const std::atomic<bool> &cancelled, std::string &path) {
    auto stem = source.substr(source.rfind('/') + 1);
    auto dot = stem.rfind('.');
    if (dot != std::string::npos && dot) stem.resize(dot);
    auto &number = next[stem];
    do {
        if (cancelled) return ECANCELED;
        unsigned suffix = keep_both ? ++number : 1;
        path = folder + (folder == "/" ? "" : "/") + stem;
        if (suffix > 1) path += " (" + std::to_string(suffix) + ")";
        path += ".png";
        if (path.size() >= 256) return ENAMETOOLONG;
        if (reserved.count(path)) continue;
        file_version_t version{};
        if (!szpont_lversion(path.c_str(), &version)) continue;
        if (errno != ENOENT) return errno;
        reserved.insert(path);
        return 0;
    } while (keep_both && number < 100000);
    return EEXIST;
}

namespace {

void big_endian(unsigned char *out, uint32_t value) {
    for (int i = 3; i >= 0; --i, value >>= 8) out[i] = value & 255;
}

struct Writer {
    int fd;
    const std::atomic<bool> &cancelled;
    std::string *buffer{};
    size_t limit{};
    off_t length{};
    uLong checksum{};

    int append(const unsigned char *bytes, size_t count) {
        if (buffer) {
            if (cancelled.load()) return ECANCELED;
            if (count > limit - buffer->size()) return EFBIG;
            if (count) buffer->append(reinterpret_cast<const char *>(bytes), count);
            return 0;
        }
        while (count) {
            if (cancelled.load()) return ECANCELED;
            ssize_t n = write(fd, bytes, count);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n ? errno : EIO;
            checksum = crc32(checksum, bytes, n);
            length += n;
            bytes += n;
            count -= n;
        }
        return 0;
    }

    int chunk(const char *type, const unsigned char *data, unsigned size) {
        unsigned char header[8], footer[4];
        big_endian(header, size);
        memcpy(header + 4, type, 4);
        uLong crc = crc32(0, header + 4, 4);
        big_endian(footer, size ? crc32(crc, data, size) : crc);
        if (int error = append(header, sizeof(header))) return error;
        if (int error = append(data, size)) return error;
        return append(footer, sizeof(footer));
    }

    int verify(file_version_t &staged) {
        struct stat st{};
        if (fversion(fd, &staged) || fsync(fd) || fstat(fd, &st)) return errno;
        if (st.st_nlink != 1 || st.st_size != length) return EAGAIN;
        unsigned char bytes[16384];
        uLong crc = 0;
        for (off_t pos = 0; pos < length;) {
            if (cancelled.load()) return ECANCELED;
            ssize_t n = pread(fd, bytes, sizeof(bytes), pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n ? errno : EIO;
            crc = crc32(crc, bytes, n);
            pos += n;
        }
        return crc == checksum ? 0 : EIO;
    }
};

// Map pixel centers with exact integer weights and extend the edge pixels.
struct Axis {
    int first, last;
    uint64_t left, right;

    Axis(int position, int source, int target) {
        const int64_t scale = 2LL * target;
        const auto n = std::clamp((2LL * position + 1) * source - target, 0LL, 2LL * target * (source - 1));
        first = n / scale;
        last = std::min(first + 1, source - 1);
        right = n % scale;
        left = scale - right;
    }
};

void interpolate(unsigned char *out, const ImagePixels &image, const Axis &x, const Axis &y) {
    // Accumulate premultiplied colors before dividing out alpha. Even at
    // maximum dimensions the weighted channel sums fit in 46 bits.
    uint64_t alpha = 0, rgb[3]{};
    auto add = [&](int sx, int sy, uint64_t weight) {
        if (!weight) return;
        const auto *p = image.pixel(sx, sy);
        weight *= p[3];
        alpha += weight;
        for (int c = 0; c < 3; ++c) rgb[c] += weight * p[c];
    };
    add(x.first, y.first, x.left * y.left);
    add(x.last, y.first, x.right * y.left);
    add(x.first, y.last, x.left * y.right);
    add(x.last, y.last, x.right * y.right);
    const auto total = (x.left + x.right) * (y.left + y.right);
    out[3] = (alpha + total / 2) / total;
    for (int c = 0; c < 3; ++c) out[c] = alpha ? (rgb[c] + alpha / 2) / alpha : 0;
}

} // namespace

int resample(const ImagePixels &source, PngSize size, bool nearest, ImagePixels &result,
             const std::atomic<uint64_t> &revision, uint64_t ticket) {
    if (!source.rgba || !source.oriented_size().valid() || !size.valid()) return EINVAL;
    if (revision.load() != ticket) return ECANCELED;
    // valid() bounds the entire destination to 64 MiB. No intermediate bitmap.
    const int w = size.width, h = size.height;
    std::unique_ptr<unsigned char[]> pixels(new (std::nothrow) unsigned char[size_t(w) * h * 4]);
    if (!pixels) return ENOMEM;
    for (int y = 0; y < h; ++y) {
        if (revision.load() != ticket) return ECANCELED;
        auto *row = pixels.get() + size_t(y) * w * 4;
        if (nearest) {
            int sy = (2LL * y + 1) * source.height / (2 * h);
            for (int x = 0; x < w; ++x) {
                int sx = (2LL * x + 1) * source.width / (2 * w);
                memcpy(row + 4 * x, source.pixel(sx, sy), 4);
            }
        } else {
            const Axis vertical(y, source.height, h);
            for (int x = 0; x < w; ++x)
                interpolate(row + 4 * x, source, Axis(x, source.width, w), vertical);
        }
    }
    result = {w, h, std::move(pixels)};
    return 0;
}

namespace {
int write_png(Writer &writer, const ImagePixels &image, Orientation transform, PngRegion region) {
    if (!image.rgba || !region.fits(image.oriented_size(transform))) return EINVAL;
    if (writer.cancelled.load()) return ECANCELED;
    const auto [w, h] = region.size;
    // One scanline and one IDAT block in addition to zlib's fixed workspace.
    std::unique_ptr<unsigned char[]> row(new (std::nothrow) unsigned char[1 + w * 4]);
    if (!row) return ENOMEM;
    unsigned char output[32768];
    z_stream stream{};
    if (deflateInit(&stream, Z_BEST_SPEED) != Z_OK) return ENOMEM;
    std::unique_ptr<z_stream, decltype(&deflateEnd)> cleanup(&stream, deflateEnd);
    constexpr unsigned char signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (int error = writer.append(signature, sizeof(signature))) return error;
    unsigned char header[13]{};
    big_endian(header, w);
    big_endian(header + 4, h);
    header[8] = 8;
    header[9] = 6; // RGBA
    if (int error = writer.chunk("IHDR", header, sizeof(header))) return error;
    stream.next_out = output;
    stream.avail_out = sizeof(output);
    for (int y = 0; y < h; ++y) {
        if (writer.cancelled.load()) return ECANCELED;
        row[0] = 0; // no PNG filter
        for (int x = 0; x < w; ++x)
            memcpy(row.get() + 1 + 4 * x, image.pixel(region.x + x, region.y + y, transform), 4);
        stream.next_in = row.get();
        stream.avail_in = 1 + 4 * w;
        const bool last = y == h - 1;
        do {
            int rc = deflate(&stream, last ? Z_FINISH : Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END) return rc == Z_MEM_ERROR ? ENOMEM : EIO;
            if (!stream.avail_out || rc == Z_STREAM_END) {
                if (int error = writer.chunk("IDAT", output, sizeof(output) - stream.avail_out)) return error;
                stream.next_out = output;
                stream.avail_out = sizeof(output);
            }
            if (rc == Z_STREAM_END) break;
        } while (stream.avail_in || last);
    }
    return writer.chunk("IEND", nullptr, 0);
}

} // namespace

int encode_png(int fd, const ImagePixels &image, Orientation transform, PngRegion region, const std::atomic<bool> &cancelled,
               file_version_t &staged) {
    Writer writer{fd, cancelled};
    if (int error = write_png(writer, image, transform, region)) return error;
    return writer.verify(staged);
}

int encode_png(std::string &bytes, size_t limit, const ImagePixels &image, Orientation transform,
               PngRegion region, const std::atomic<bool> &cancelled) try {
    std::string result;
    if (limit > result.max_size()) return EFBIG;
    result.reserve(limit);
    Writer writer{-1, cancelled, &result, limit};
    if (int error = write_png(writer, image, transform, region)) return error;
    bytes.swap(result);
    return 0;
} catch (const std::bad_alloc &) {
    return ENOMEM;
}

} // namespace SzpontView
