#include "Wallpaper.hpp"
#include <SzpontUI/App/Application.hpp>
#include <SzpontUI/Gfx/ImageOrientation.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <X11/Xutil.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
// Keep the decoder independent of SzpontUI's icon decoder. PNG inflation can
// allocate considerably more than the dimensions in the header suggest.
struct alignas(16) Block { size_t size; };
thread_local size_t allocated = 0;
thread_local const std::atomic<uint64_t> *active_generation = nullptr;
thread_local uint64_t active_ticket = 0;
constexpr size_t decoder_limit = 192u << 20;

void *resize_block(void *data, size_t size) {
    // Let stb unwind normally at its next allocation on logout or supersession.
    if (active_generation && *active_generation != active_ticket) return nullptr;
    auto *block = data ? static_cast<Block *>(data) - 1 : nullptr;
    const auto retained = allocated - (block ? block->size : 0);
    if (size > decoder_limit - retained) return nullptr;
    block = static_cast<Block *>(realloc(block, sizeof(Block) + size));
    if (!block) return nullptr;
    allocated = retained + size;
    block->size = size;
    return block + 1;
}

void free_block(void *data) {
    if (!data) return;
    auto *block = static_cast<Block *>(data) - 1;
    allocated -= block->size;
    free(block);
}
}

#define STBI_MALLOC(n) resize_block(nullptr, (n))
#define STBI_REALLOC(p,n) resize_block((p), (n))
#define STBI_FREE(p) free_block(p)
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_SIMD
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_MAX_DIMENSIONS 8192
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_image.h"
#pragma GCC diagnostic pop

namespace SzpontDesktop {
using namespace SzpontUI;

namespace {
bool valid_size(Size size) {
    return size.width > 0 && size.height > 0 && size.width <= 8192 && size.height <= 8192 &&
           int64_t(size.width) * size.height <= 20000000;
}

void notify(int fd) {
    while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
}

void drain(int fd) {
    eventfd_t count;
    while (eventfd_read(fd, &count) < 0 && errno == EINTR) {}
}

struct Revision {
    struct stat info{};
    file_version_t version{};

    bool same_object(const Revision &other) const {
        return info.st_dev == other.info.st_dev && info.st_ino == other.info.st_ino &&
               version.filesystem == other.version.filesystem && version.inode == other.version.inode &&
               version.generation == other.version.generation;
    }

    bool matches(const Revision &other) const {
        return same_object(other) && version.changes == other.version.changes &&
               info.st_size == other.info.st_size && info.st_mode == other.info.st_mode &&
               info.st_mtime == other.info.st_mtime && info.st_mtim.tv_nsec == other.info.st_mtim.tv_nsec &&
               info.st_ctime == other.info.st_ctime && info.st_ctim.tv_nsec == other.info.st_ctim.tv_nsec;
    }
};

struct File {
    int fd;
    Revision revision;
    explicit File(const std::string &path, int flags = 0) {
        do { fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | flags); }
        while (fd < 0 && errno == EINTR);
        if (fd >= 0 && !fstat(fd, &revision.info)) {
            if (fversion(fd, &revision.version)) revision.version = {};
        }
    }
    ~File() { if (fd >= 0) close(fd); }
    File(const File &) = delete;
};

// The worker owns the watch. Recheck the directory identity even when a mount
// disappears without IN_UNMOUNT or the path resolves through a new symlink.
struct Monitor {
    std::string directory, name;
    Revision parent;
    int fd{-1};

    ~Monitor() { reset(); }
    void reset() {
        if (fd >= 0) close(fd);
        fd = -1;
    }

    void select(const std::string &path) {
        reset();
        auto slash = path.rfind('/');
        directory = slash == std::string::npos ? "." : path.substr(0, slash ? slash : 1);
        name = path.substr(slash == std::string::npos ? 0 : slash + 1);
    }

    bool arm() {
        File folder(directory, O_DIRECTORY);
        bool changed = !parent.same_object(folder.revision);
        if (changed) reset();
        parent = folder.revision;
        if (fd < 0 && S_ISDIR(parent.info.st_mode)) {
            fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
            constexpr auto mask = IN_ONLYDIR | IN_CREATE | IN_DELETE | IN_MOVE | IN_ATTRIB |
                                  IN_MODIFY | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF;
            if (fd >= 0 && inotify_add_watch(fd, directory.c_str(), mask) < 0) reset();
        }
        return changed;
    }

    bool events() {
        bool changed = false;
        char buffer[4096];
        for (int batch = 0; fd >= 0 && batch < 8; ++batch) {
            ssize_t n = read(fd, buffer, sizeof(buffer));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) break;
            if (n <= 0) { reset(); return true; }
            size_t left = n;
            while (left >= sizeof(inotify_event)) {
                inotify_event event;
                memcpy(&event, buffer + n - left, sizeof(event));
                left -= sizeof(event);
                if (event.len > left || (event.mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_UNMOUNT |
                                                       IN_MOVE_SELF | IN_DELETE_SELF))) {
                    reset();
                    return true;
                }
                const char *entry = buffer + n - left;
                if (!event.len || (event.len > name.size() && !memcmp(entry, name.c_str(), name.size() + 1)))
                    changed = true;
                left -= event.len;
            }
            if (left) { reset(); return true; }
        }
        return changed;
    }
};

struct Frame {
    uint64_t generation;
    Size size;
    std::vector<uint32_t> pixels;
};
} // namespace

struct WallpaperManager::Worker {
    struct Request {
        uint64_t generation{};
        Size size;
        std::string path, fallback;
        Revision installed{};
    };
    pthread_t thread{};
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    int wake{eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    int done{eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    bool started{};
    std::atomic<bool> stopping{false};
    std::atomic<uint64_t> generation{0};
    std::unique_ptr<Request> pending;
    std::unique_ptr<Frame> ready;

    Worker() {
        pthread_attr_t attr;
        if (wake < 0 || done < 0 || pthread_attr_init(&attr)) return;
        if (!pthread_attr_setstacksize(&attr, 512 * 1024)) {
            started = !pthread_create(&thread, &attr, [](void *ptr) -> void * {
                static_cast<Worker *>(ptr)->run();
                return nullptr;
            }, this);
        }
        pthread_attr_destroy(&attr);
    }

    ~Worker() {
        stopping = true;
        ++generation;
        if (started) {
            notify(wake);
            pthread_join(thread, nullptr);
        }
        if (wake >= 0) close(wake);
        if (done >= 0) close(done);
        pthread_mutex_destroy(&mutex);
    }

    void submit(Size size, const std::string &path, std::string fallback, Revision installed) {
        auto request = std::make_unique<Request>(Request{0, size, path, std::move(fallback), installed});
        pthread_mutex_lock(&mutex);
        request->generation = ++generation;
        pending.swap(request);
        pthread_mutex_unlock(&mutex);
        notify(wake);
    }

    std::unique_ptr<Frame> decode(const Request &job, const File &file, bool &read_error) {
        const auto &info = file.revision.info;
        if (!S_ISREG(info.st_mode) || info.st_size <= 0 || info.st_size > (32 << 20)) return {};
        const int length = static_cast<int>(info.st_size);
        std::unique_ptr<unsigned char[]> bytes(new unsigned char[length]);
        for (int pos = 0; pos < length;) {
            if (job.generation != generation) return {};
            auto n = read(file.fd, bytes.get() + pos, std::min(length - pos, 65536));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { read_error = true; return {}; }
            pos += n;
        }
        // Probe and decode exactly the same bounded snapshot, including across rename().
        active_ticket = job.generation;
        int w, h, channels;
        if (!stbi_info_from_memory(bytes.get(), length, &w, &h, &channels) || !valid_size({w, h}) ||
            job.generation != generation) return {};
        const auto orientation = ImageOrientation::from_jpeg(bytes.get(), length, [&] {
            return job.generation != generation;
        });
        if (job.generation != generation) return {};
        std::unique_ptr<unsigned char, decltype(&stbi_image_free)> rgba(
            stbi_load_from_memory(bytes.get(), length, &w, &h, &channels, 4), stbi_image_free);
        bytes.reset();
        if (!rgba || !valid_size({w, h}) || job.generation != generation) return {};
        if (orientation.swaps_axes()) std::swap(w, h);
        auto frame = std::make_unique<Frame>();
        frame->generation = job.generation;
        frame->size = job.size;
        const int width = job.size.width, height = job.size.height;
        frame->pixels.resize(width * height);
        const double scale = std::min(double(w) / width, double(h) / height);
        const double left = (w - width * scale) / 2, top = (h - height * scale) / 2;
        for (int y = 0; y < height; ++y) {
            if (generation != job.generation) return {};
            int sy = std::clamp(int(top + (y + 0.5) * scale), 0, h - 1);
            for (int x = 0; x < width; ++x) {
                int sx = std::clamp(int(left + (x + 0.5) * scale), 0, w - 1);
                const auto *p = rgba.get() + orientation.index(sx, sy, w, h) * 4;
                frame->pixels[y * width + x] = (p[0] * p[3] / 255 << 16) |
                    (p[1] * p[3] / 255 << 8) | (p[2] * p[3] / 255);
            }
        }
        return frame;
    }

    void run() {
        active_generation = &generation;
        Monitor monitor;
        Revision observed;
        std::unique_ptr<Request> job;
        bool retry = false, read_error = false;
        while (!stopping) {
            pollfd fds[] = {{wake, POLLIN, 0}, {monitor.fd, POLLIN, 0}};
            int rc = poll(fds, monitor.fd < 0 ? 1 : 2, retry ? 100 : 1500);
            if (rc < 0 && errno == EINTR) continue;
            if (stopping) break;
            if (fds[0].revents) drain(wake);
            pthread_mutex_lock(&mutex);
            auto next = std::move(pending);
            pthread_mutex_unlock(&mutex);
            try {
                bool changed = retry || next != nullptr || (read_error && rc == 0);
                retry = false;
                if (next) {
                    job = std::move(next);
                    monitor.select(job->path);
                }
                if (!job || job->generation != generation) {
                    monitor.reset();
                    job.reset();
                    continue;
                }
                changed |= monitor.events();
                changed |= monitor.arm();
                File source(job->path);
                // The first watch is armed after the initial paint. Reuse it only
                // if the path still identifies the exact version we displayed.
                if (job->installed.version.filesystem) {
                    observed = job->installed;
                    job->installed = {};
                    if (source.revision.matches(observed)) continue;
                }
                if (!changed && source.revision.matches(observed)) continue;
                observed = source.revision;
                // Never supersede a newer UI request while handling a file event.
                auto ticket = job->generation;
                if (!generation.compare_exchange_strong(ticket, ticket + 1)) continue;
                ++job->generation;
                read_error = false;
                auto frame = decode(*job, source, read_error);
                if (!frame && !job->fallback.empty() && job->generation == generation) {
                    bool fallback_error = false;
                    frame = decode(*job, File(job->fallback), fallback_error);
                }
                if (job->generation != generation) continue;
                if (monitor.events() || !observed.matches(File(job->path).revision)) {
                    retry = true;
                    continue;
                }
                if (!frame) continue;
                job->fallback.clear();
                pthread_mutex_lock(&mutex);
                if (job->generation == generation) ready.swap(frame);
                pthread_mutex_unlock(&mutex);
                notify(done);
            } catch (const std::bad_alloc &) {
                // Keep the installed pixmap; later file or display changes can recover.
            }
        }
    }
};

struct WallpaperManager::Upload {
    Display *display;
    std::unique_ptr<Frame> frame;
    Pixmap pixmap{None};
    GC gc{};
    XImage *image{};
    TimerId timer{};
    int row{};
    bool direct{};

    Upload(Display *d, std::unique_ptr<Frame> data) : display(d), frame(std::move(data)) {}

    bool allocate(::Window root, int depth) {
        // XCreatePixmap returns an XID even when the server runs out of memory.
        // Check allocation before streaming strips or retiring the old pixmap.
        static bool failed;
        XSync(display, False);
        failed = false;
        auto previous = XSetErrorHandler([](Display *, XErrorEvent *) { failed = true; return 0; });
        pixmap = XCreatePixmap(display, root, frame->size.width, frame->size.height, depth);
        if (pixmap != None) gc = XCreateGC(display, pixmap, 0, nullptr);
        XSync(display, False);
        if (failed) {
            if (gc) XFreeGC(display, gc);
            if (pixmap != None) XFreePixmap(display, pixmap);
            gc = nullptr;
            pixmap = None;
            XSync(display, False);
        }
        XSetErrorHandler(previous);
        return gc != nullptr;
    }

    ~Upload() {
        if (timer) Application::instance()->cancel_timer(timer);
        if (image) {
            if (direct) image->data = nullptr; // borrowed from frame
            XDestroyImage(image);
        }
        if (gc) XFreeGC(display, gc);
        if (pixmap != None) XFreePixmap(display, pixmap);
    }
};

WallpaperManager::WallpaperManager(Display *display, ::Window root, int screen)
    : display_(display), root_(root), screen_(screen), worker_(std::make_unique<Worker>()) {
    if (worker_->started) Application::instance()->watch_fd(worker_->done, [this] { receive(); });
}

WallpaperManager::~WallpaperManager() {
    if (worker_->started) Application::instance()->unwatch_fd(worker_->done);
    upload_.reset();
    if (pixmap_ != None) {
        XSetWindowBackground(display_, root_, BlackPixel(display_, screen_));
        XClearWindow(display_, root_);
        XFreePixmap(display_, pixmap_);
        XFlush(display_);
    }
    worker_.reset();
}

void WallpaperManager::apply(Size size, const std::string &path) {
    auto fallback = default_wallpaper();
    const auto &resolved = path.empty() || path == "auto" ? fallback : path;
    if (size == size_ && resolved == path_ && (pixmap_ != None || upload_)) return;
    upload_.reset();
    if (pixmap_ == None) {
        XSetWindowBackground(display_, root_, current_theme().background().to_argb() & 0xffffff);
        XClearWindow(display_, root_);
    }
    size_ = size;
    path_ = resolved;
    if (!valid_size(size)) {
        ++worker_->generation;
        return;
    }
    // At startup there is no previous pixmap and the UI loop isn't running
    // yet. Paint the bundled image before mapping the shell. Keep custom
    // paths (potentially removable media) on the worker when available.
    Revision installed;
    if (pixmap_ == None || !worker_->started) {
        const auto &initial = worker_->started ? fallback : path_;
        Worker::Request job{++worker_->generation, size, initial, {}};
        try {
            File file(initial);
            bool read_error = false;
            auto frame = worker_->decode(job, file, read_error);
            if (frame && file.revision.matches(File(initial).revision)) {
                pthread_mutex_lock(&worker_->mutex);
                worker_->ready.swap(frame);
                pthread_mutex_unlock(&worker_->mutex);
                receive(true);
                if (pixmap_ != None && initial == path_) installed = file.revision;
            }
        } catch (const std::bad_alloc &) {
            fputs("[szpontdesktop] Insufficient memory for initial wallpaper.\n", stderr);
        }
    }
    if (worker_->started)
        worker_->submit(size, path_, pixmap_ == None && path_ != fallback ? fallback : std::string{}, installed);
}

void WallpaperManager::receive(bool immediate) {
    if (!immediate) drain(worker_->done);
    pthread_mutex_lock(&worker_->mutex);
    auto frame = std::move(worker_->ready);
    pthread_mutex_unlock(&worker_->mutex);
    if (!frame || frame->generation != worker_->generation) return;
    upload_.reset();
    auto u = std::make_unique<Upload>(display_, std::move(frame));
    const auto depth = DefaultDepth(display_, screen_);
    auto *visual = DefaultVisual(display_, screen_);
    const int width = size_.width, height = size_.height;
    if (!u->allocate(root_, depth)) return;
    // One bounded strip per event-loop turn, even on non-native visuals.
    int rows = std::min(height, 65536 / width);
    u->image = XCreateImage(display_, visual, depth, ZPixmap, 0, nullptr, width, rows, 32, 0);
    if (!u->image) return;
    auto *image = u->image;
    u->direct = image->bits_per_pixel == 32 && image->bytes_per_line == width * 4 &&
                image->byte_order == LSBFirst && visual->red_mask == 0xff0000 &&
                visual->green_mask == 0xff00 && visual->blue_mask == 0xff;
    if (!u->direct) {
        image->data = static_cast<char *>(calloc(image->bytes_per_line, rows));
        if (!image->data) return;
    }
    upload_ = std::move(u);
    if (immediate) {
        while (upload_) upload_rows();
    } else {
        upload_->timer = Application::instance()->set_interval(1, [this] { upload_rows(); });
    }
}

void WallpaperManager::upload_rows() {
    auto &u = *upload_;
    if (u.frame->generation != worker_->generation) { upload_.reset(); return; }
    const int width = u.frame->size.width, height = u.frame->size.height;
    int rows = std::min(u.image->height, height - u.row);
    auto *pixels = u.frame->pixels.data() + u.row * width;
    if (u.direct) {
        u.image->data = reinterpret_cast<char *>(pixels);
    } else {
        auto channel = [](unsigned value, unsigned long mask) {
            if (!mask) return 0UL;
            int shift = __builtin_ctzl(mask);
            return (((value & 255) * (mask >> shift) / 255) << shift);
        };
        for (int y = 0; y < rows; ++y) {
            for (int x = 0; x < width; ++x) {
                auto rgb = pixels[y * width + x];
                XPutPixel(u.image, x, y, channel(rgb >> 16, u.image->red_mask) |
                          channel(rgb >> 8, u.image->green_mask) | channel(rgb, u.image->blue_mask));
            }
        }
    }
    XPutImage(display_, u.pixmap, u.gc, u.image, 0, 0, 0, u.row, width, rows);
    u.row += rows;
    if (u.row != height) return;
    if (u.frame->generation == worker_->generation) {
        XSetWindowBackgroundPixmap(display_, root_, u.pixmap);
        XClearWindow(display_, root_);
        std::swap(pixmap_, u.pixmap);
    }
    upload_.reset();
    XFlush(display_);
}

} // namespace SzpontDesktop
