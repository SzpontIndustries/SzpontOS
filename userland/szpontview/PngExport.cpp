#include "PngExport.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace SzpontView {
static constexpr unsigned idat_size = 32768;

uint64_t PngSize::png_bound() const {
    if (!valid()) return 0;
    // RGBA8 and one filter byte per row, default zlib window and memory
    // settings, no intermediate flush. Allow a final empty IDAT at a boundary.
    uint64_t stream = compressBound((4UL * width + 1) * height);
    return 8 + 25 + 12 + stream + 12 * (1 + stream / idat_size);
}

PngSize PngSize::fit_inside(int longest) const {
    int side = std::max(width, height);
    if (longest <= 0 || side <= longest) return *this;
    auto scale = [&](int n) { return std::max(1, (n * longest + side / 2) / side); };
    return {scale(width), scale(height)};
}

int PngNames::choose(const std::string &folder, const std::string &source, bool keep_both,
                     const std::atomic<bool> &cancelled, std::string &path, bool original) {
    auto stem = source.substr(source.rfind('/') + 1);
    auto dot = stem.rfind('.');
    auto extension = original ? stem.substr(dot == std::string::npos ? stem.size() : dot) : ".png";
    if (dot != std::string::npos && (original || dot)) stem.resize(dot);
    auto &number = next[stem + extension];
    do {
        if (cancelled) return ECANCELED;
        unsigned suffix = keep_both ? ++number : 1;
        path = folder + (folder == "/" ? "" : "/") + stem;
        if (suffix > 1) path += " (" + std::to_string(suffix) + ")";
        path += extension;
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

};

struct SamplingAxis {
    int64_t start, end;
    int count;

    int64_t center(int i) const { return start + (2LL * i + 1) * (end - start) / (2 * count); }
};

// Keep exact integer weights for integral crops (including SVR1 images).
struct Axis {
    int first, last;
    uint64_t left, right;

    Axis(int position, SamplingAxis axis) {
        constexpr auto unit = SourceWindow::unit;
        const int low = axis.start / unit, high = (axis.end - 1) / unit;
        int64_t scale = 2LL * axis.count;
        int64_t n;
        if ((axis.start | axis.end) & (unit - 1)) {
            scale = 1 << 20; // keep alpha-weighted products within 64 bits
            n = (axis.center(position) - low * unit - unit / 2) / (unit / scale);
        } else {
            n = (2LL * position + 1) * (high - low + 1) - axis.count;
        }
        n = std::clamp<int64_t>(n, 0, scale * (high - low));
        first = low + n / scale;
        last = std::min(first + 1, high);
        right = n % scale;
        left = scale - right;
    }
};

void interpolate(unsigned char *out, const ImagePixels &image, const Axis &x, const Axis &y,
                 Orientation transform = {}) {
    // Accumulate premultiplied colors before dividing out alpha. Even at
    // maximum dimensions the weighted channel sums fit in 56 bits.
    uint64_t alpha = 0, rgb[3]{};
    auto add = [&](int sx, int sy, uint64_t weight) {
        if (!weight) return;
        const auto *p = image.pixel(sx, sy, transform);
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

PngSize PngSheet::dimensions(size_t count) const {
    constexpr int limit = PngSize::max_side;
    if (!count || columns < 1 || columns > limit || cell < 1 || cell > limit || gap < 0 || gap > limit ||
        count > size_t(columns) * limit) return {};
    int rows = 1 + (count - 1) / columns;
    return {columns * (cell + gap) + gap, rows * (cell + gap) + gap};
}

int PngSheet::create(ImagePixels &canvas, size_t count, const std::atomic<bool> &cancelled) const {
    auto size = dimensions(count);
    if (!size.valid()) return EFBIG;
    if (cancelled) return ECANCELED;
    size_t bytes = size_t(size.width) * size.height * 4;
    std::unique_ptr<unsigned char[]> pixels(new (std::nothrow) unsigned char[bytes]);
    if (!pixels) return ENOMEM;
    memset(pixels.get(), background == White ? 255 : 0, bytes);
    if (background == Black)
        for (size_t i = 3; i < bytes; i += 4) pixels[i] = 255;
    canvas = {size.width, size.height, std::move(pixels)};
    return 0;
}

int PngSheet::place(ImagePixels &canvas, size_t index, const ImagePixels &image, Orientation transform,
                    PngRegion region, const std::atomic<bool> &cancelled) const {
    if (!canvas.rgba || !image.rgba || !region.fits(image.oriented_size(transform)) ||
        index == SIZE_MAX || !dimensions(index + 1).valid()) return EINVAL;
    const auto [w, h] = region.size.fit_inside(cell);
    int left = gap + int(index % columns) * (cell + gap) + (cell - w) / 2;
    int top = gap + int(index / columns) * (cell + gap) + (cell - h) / 2;
    if (!PngRegion{left, top, {w, h}}.fits(canvas.oriented_size())) return EINVAL;
    constexpr auto unit = SourceWindow::unit;
    SamplingAxis xs{region.x * unit, (region.x + region.size.width) * unit, w};
    SamplingAxis ys{region.y * unit, (region.y + region.size.height) * unit, h};
    for (int y = 0; y < h; ++y) {
        if (cancelled) return ECANCELED;
        Axis vertical(y, ys);
        auto *out = canvas.rgba.get() + 4 * ((top + y) * canvas.width + left);
        for (int x = 0; x < w; ++x, out += 4) {
            interpolate(out, image, Axis(x, xs), vertical, transform);
            if (background == Transparent) continue;
            int a = out[3], base = background == White ? 255 : 0;
            for (int c = 0; c < 3; ++c) out[c] = (out[c] * a + base * (255 - a) + 127) / 255;
            out[3] = 255;
        }
    }
    return 0;
}

SourceWindow SourceWindow::subset(PngRegion r, PngSize grid) const {
    if (!r.fits(grid)) return {};
    auto x = [&](int i) { return left + ((right - left) * i + grid.width / 2) / grid.width; };
    auto y = [&](int i) { return top + ((bottom - top) * i + grid.height / 2) / grid.height; };
    return {x(r.x), y(r.y), x(r.x + r.size.width), y(r.y + r.size.height)};
}

int resample(const ImagePixels &source, PngSize size, bool nearest, ImagePixels &result,
             const std::atomic<uint64_t> &revision, uint64_t ticket, SourceWindow window) {
    if (!source.rgba || !window.fits(source.oriented_size()) || !size.valid()) return EINVAL;
    if (revision.load() != ticket) return ECANCELED;
    // valid() bounds the entire destination to 64 MiB. No intermediate bitmap.
    const int w = size.width, h = size.height;
    const SamplingAxis xs{window.left, window.right, w}, ys{window.top, window.bottom, h};
    const bool exact = !(window.left % SourceWindow::unit || window.top % SourceWindow::unit) &&
        window.right - window.left == w * SourceWindow::unit && window.bottom - window.top == h * SourceWindow::unit;
    std::unique_ptr<unsigned char[]> pixels(new (std::nothrow) unsigned char[size_t(w) * h * 4]);
    if (!pixels) return ENOMEM;
    for (int y = 0; y < h; ++y) {
        if (revision.load() != ticket) return ECANCELED;
        auto *row = pixels.get() + size_t(y) * w * 4;
        if (nearest || exact) {
            int sy = ys.center(y) / SourceWindow::unit;
            for (int x = 0; x < w; ++x) {
                int sx = xs.center(x) / SourceWindow::unit;
                memcpy(row + 4 * x, source.pixel(sx, sy), 4);
            }
        } else {
            const Axis vertical(y, ys);
            for (int x = 0; x < w; ++x)
                interpolate(row + 4 * x, source, Axis(x, xs), vertical);
        }
    }
    result = {w, h, std::move(pixels)};
    return 0;
}

PngSize PngComparison::dimensions(PngSize a, PngSize b) const {
    if (!a.valid() || !b.valid() || split < 0 || split > unit) return {};
    // Both operands are bounded by max_side before addition.
    return {mode == Beside ? a.width + b.width : std::max(a.width, b.width), std::max(a.height, b.height)};
}

void PngComparison::pixel(unsigned char *out, int x, int y, PngSize canvas, const ImagePixels &a,
                          Orientation transform, PngRegion region, const ImagePixels &b) const {
    const auto [w, h] = region.size;
    int ax = x - (mode == Beside ? 0 : (canvas.width - w) / 2), ay = y - (canvas.height - h) / 2;
    int bx = x - (mode == Beside ? w : (canvas.width - b.width) / 2), by = y - (canvas.height - b.height) / 2;
    static constexpr unsigned char empty[4]{};
    auto left = ax >= 0 && ax < w && ay >= 0 && ay < h ? a.pixel(region.x + ax, region.y + ay, transform) : empty;
    auto right = bx >= 0 && bx < b.width && by >= 0 && by < b.height ? b.pixel(bx, by) : empty;
    if (mode == Difference) {
        // Compare visible colour, ignoring hidden RGB. Include alpha changes
        // even for two black pixels, where premultiplied RGB alone is zero.
        int alpha = std::abs(left[3] - right[3]);
        for (int c = 0; c < 3; ++c) {
            int delta = std::abs(left[c] * left[3] - right[c] * right[3]);
            out[c] = std::max(alpha, (delta + 127) / 255);
        }
        out[3] = 255;
        return;
    }
    auto p = x < (mode == Beside ? w : divider(canvas.width)) ? left : right;
    if (background == PngSheet::Transparent) return (void)memcpy(out, p, 4);
    int matte = background == PngSheet::White ? 255 : 0;
    for (int c = 0; c < 3; ++c) out[c] = (p[c] * p[3] + matte * (255 - p[3]) + 127) / 255;
    out[3] = 255;
}

namespace {
int write_png(Writer &writer, const ImagePixels &image, Orientation transform, PngRegion region,
              const PngComparison *layout = nullptr, const ImagePixels *reference = nullptr) {
    if (!image.rgba || !region.fits(image.oriented_size(transform))) return EINVAL;
    if (writer.cancelled.load()) return ECANCELED;
    if (layout && (!reference || !reference->rgba)) return EINVAL;
    auto size = layout ? layout->dimensions(region.size, reference->oriented_size()) : region.size;
    if (!size.valid()) return EFBIG;
    const auto [w, h] = size;
    // One scanline and one IDAT block in addition to zlib's fixed workspace.
    std::unique_ptr<unsigned char[]> row(new (std::nothrow) unsigned char[1 + w * 4]);
    if (!row) return ENOMEM;
    unsigned char output[idat_size];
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
        for (int x = 0; x < w; ++x) {
            auto dest = row.get() + 1 + 4 * x;
            if (layout) layout->pixel(dest, x, y, size, image, transform, region, *reference);
            else memcpy(dest, image.pixel(region.x + x, region.y + y, transform), 4);
        }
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

int PngProof::verify(int fd, const std::atomic<bool> &cancelled) const {
    PngProof actual{length};
    if (int error = actual.measure(fd, cancelled)) return error;
    return actual.checksum == checksum ? 0 : EIO;
}

int PngProof::verify_png(int fd, const std::atomic<bool> &cancelled, PngSize expected) const {
    if (!expected.valid() || length <= 0 || uint64_t(length) > expected.png_bound()) return EIO;
    unsigned char header[24] = {137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'};
    big_endian(header + 16, expected.width);
    big_endian(header + 20, expected.height);
    unsigned char actual[sizeof header];
    for (size_t at = 0; at < sizeof actual;) {
        if (cancelled) return ECANCELED;
        auto n = pread(fd, actual + at, sizeof actual - at, at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EIO;
        at += n;
    }
    if (memcmp(actual, header, sizeof header)) return EIO;
    return verify(fd, cancelled);
}

int PngProof::measure(int fd, const std::atomic<bool> &cancelled) {
    struct stat st{};
    if (fd < 0) return EBADF;
    if (fstat(fd, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size != length || length <= 0) return EAGAIN;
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
    checksum = crc;
    return 0;
}

int PngProof::copy(int input, int output, const std::atomic<bool> &cancelled, file_version_t &staged,
                   bool record_checksum) {
    uLong crc = 0;
    unsigned char buffer[16384];
    for (off_t pos = 0; pos < length;) {
        if (cancelled) return ECANCELED;
        auto n = pread(input, buffer, std::min<int64_t>(sizeof buffer, length - pos), pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EIO;
        if (record_checksum) crc = crc32(crc, buffer, n);
        for (ssize_t at = 0; at < n;) {
            auto written = write(output, buffer + at, n - at);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) return written ? errno : EIO;
            at += written;
        }
        pos += n;
    }
    if (fversion(output, &staged) || fsync(output)) return errno;
    if (record_checksum) checksum = crc;
    return verify(output, cancelled);
}

int PreparedPng::stage(int fd, const std::atomic<bool> &cancelled, file_version_t &staged) const {
    for (size_t at = 0; at < bytes.size();) {
        if (cancelled) return ECANCELED;
        auto n = write(fd, bytes.data() + at, std::min<size_t>(idat_size, bytes.size() - at));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EIO;
        at += n;
    }
    if (fversion(fd, &staged) || fsync(fd)) return errno;
    return proof.verify_png(fd, cancelled, dimensions);
}

int measure_png(std::shared_ptr<const PreparedPng> &result, size_t limit, const ImagePixels &image,
                Orientation transform, PngRegion region, const std::atomic<bool> &cancelled,
                const PngComparison *layout, const ImagePixels *reference) try {
    auto png = std::make_shared<PreparedPng>();
    if (int error = encode_png(png->bytes, limit, image, transform, region, cancelled, layout, reference))
        return error;
    png->dimensions = layout ? layout->dimensions(region.size, reference->oriented_size()) : region.size;
    uLong crc = 0;
    for (size_t at = 0; at < png->size(); at += idat_size) {
        if (cancelled) return ECANCELED;
        crc = crc32(crc, reinterpret_cast<const unsigned char *>(png->bytes.data() + at),
                    std::min<size_t>(idat_size, png->size() - at));
    }
    png->proof = {int64_t(png->size()), uint32_t(crc)};
    result = std::move(png);
    return 0;
} catch (const std::bad_alloc &) {
    return ENOMEM;
}

int encode_png(int fd, const ImagePixels &image, Orientation transform, PngRegion region, const std::atomic<bool> &cancelled,
               file_version_t &staged, PngProof *proof, const PngComparison *layout, const ImagePixels *reference) {
    Writer writer{fd, cancelled};
    if (int error = write_png(writer, image, transform, region, layout, reference)) return error;
    if (fversion(fd, &staged) || fsync(fd)) return errno;
    PngProof encoded{writer.length, uint32_t(writer.checksum)};
    auto size = layout ? layout->dimensions(region.size, reference->oriented_size()) : region.size;
    if (int error = encoded.verify_png(fd, cancelled, size)) return error;
    if (proof) *proof = encoded;
    return 0;
}

int encode_png(std::string &bytes, size_t limit, const ImagePixels &image, Orientation transform,
               PngRegion region, const std::atomic<bool> &cancelled,
               const PngComparison *layout, const ImagePixels *reference) try {
    std::string result;
    if (layout && !reference) return EINVAL;
    auto size = layout ? layout->dimensions(region.size, reference->oriented_size()) : region.size;
    if (!size.valid()) return EFBIG;
    limit = std::min<uint64_t>(limit, size.png_bound());
    if (limit > result.max_size()) return EFBIG;
    result.reserve(std::min<size_t>(limit, 2 * idat_size));
    Writer writer{-1, cancelled, &result, limit};
    if (int error = write_png(writer, image, transform, region, layout, reference)) return error;
    bytes.swap(result);
    return 0;
} catch (const std::bad_alloc &) {
    return ENOMEM;
}

} // namespace SzpontView
