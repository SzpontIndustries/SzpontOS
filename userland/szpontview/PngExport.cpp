#include "PngExport.hpp"
#include <cerrno>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace SzpontView {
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

int write_png(Writer &writer, const ImagePixels &image, int rotation) {
    const bool swap = rotation == 90 || rotation == 270;
    const int w = swap ? image.height : image.width, h = swap ? image.width : image.height;
    if (!image.rgba || w <= 0 || h <= 0 || w > 16384 || h > 16384 || int64_t(w) * h > (16 << 20))
        return EINVAL;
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
        for (int x = 0; x < w; ++x) memcpy(row.get() + 1 + 4 * x, image.pixel(x, y, rotation), 4);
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

int encode_png(int fd, const ImagePixels &image, int rotation, const std::atomic<bool> &cancelled,
               file_version_t &staged) {
    Writer writer{fd, cancelled};
    if (int error = write_png(writer, image, rotation)) return error;
    return writer.verify(staged);
}

int encode_png(std::string &bytes, size_t limit, const ImagePixels &image, int rotation,
               const std::atomic<bool> &cancelled) try {
    std::string result;
    if (limit > result.max_size()) return EFBIG;
    result.reserve(limit);
    Writer writer{-1, cancelled, &result, limit};
    if (int error = write_png(writer, image, rotation)) return error;
    bytes.swap(result);
    return 0;
} catch (const std::bad_alloc &) {
    return ENOMEM;
}

} // namespace SzpontView
