#include "ImageViewerWindow.hpp"
#include <cstdio>
#include <cerrno>
#include <sys/inotify.h>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <X11/keysym.h>
#include <zlib.h>

namespace {
// stbi can grow temporary buffers independently of the advertised pixel count
// (notably while inflating PNG). Account for all live decoder allocations.
constexpr size_t decoder_limit = 128u << 20;
struct alignas(16) Allocation { size_t bytes; };
size_t decoder_bytes = 0; // Decoding runs synchronously on the UI thread.

void *decoder_resize(void *ptr, size_t bytes) {
    auto *block = ptr ? static_cast<Allocation *>(ptr) - 1 : nullptr;
    size_t retained = decoder_bytes - (block ? block->bytes : 0);
    if (bytes > decoder_limit - retained) return nullptr;
    block = static_cast<Allocation *>(realloc(block, sizeof(Allocation) + bytes));
    if (!block) return nullptr;
    block->bytes = bytes;
    decoder_bytes = retained + bytes;
    return block + 1;
}

void decoder_free(void *ptr) {
    if (!ptr) return;
    auto *block = static_cast<Allocation *>(ptr) - 1;
    decoder_bytes -= block->bytes;
    free(block);
}
}

#define STBI_MALLOC(n) decoder_resize(nullptr, (n))
#define STBI_REALLOC(p,n) decoder_resize((p), (n))
#define STBI_FREE(p) decoder_free(p)
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
#define STBI_MAX_DIMENSIONS 16384
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_SIMD
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"

namespace SzpontView {

using namespace SzpontUI;

struct File {
    int fd;
    explicit File(const std::string &path, int flags = 0) {
        do { fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | flags); }
        while (fd < 0 && errno == EINTR);
    }
    ~File() { if (fd >= 0) ::close(fd); }
    File(const File &) = delete;
    File &operator=(const File &) = delete;
};

bool ImageViewerWindow::Snapshot::capture(int fd) {
    if (fd < 0 || fstat(fd, &info)) return false;
    version = {};
    return !fversion(fd, &version) || errno == EOPNOTSUPP || errno == ENOSYS;
}

bool ImageViewerWindow::Snapshot::lookup(const std::string &path, bool directory) {
    File file(path, directory ? O_DIRECTORY : 0);
    return capture(file.fd);
}

bool ImageViewerWindow::Snapshot::same_object(const Snapshot &other) const {
    if (version.filesystem || other.version.filesystem)
        return version.filesystem == other.version.filesystem && version.inode == other.version.inode &&
               version.generation == other.version.generation;
    return info.st_dev == other.info.st_dev && info.st_ino == other.info.st_ino;
}

bool ImageViewerWindow::Snapshot::matches(const Snapshot &other) const {
    return same_object(other) && version.changes == other.version.changes &&
           info.st_size == other.info.st_size && info.st_mode == other.info.st_mode &&
           info.st_mtime == other.info.st_mtime && info.st_mtim.tv_nsec == other.info.st_mtim.tv_nsec &&
           info.st_ctime == other.info.st_ctime && info.st_ctim.tv_nsec == other.info.st_ctim.tv_nsec;
}

ImageViewerWindow::ImageViewerWindow(int width, int height)
    : Window(Size{ui_px(width), ui_px(height)}, "Image Viewer") {
    set_app_id("szpontview");
    auto button = [this](const char *name, std::function<void()> action) {
        auto control = std::make_shared<Button>(name);
        control->on_click.connect(std::move(action));
        controls_.push_back(control);
        add_child(control);
    };
    button("Open", [this]() { choose_file(); });
    button("Prev", [this]() { prev_image(); });
    button("Next", [this]() { next_image(); });
    button("−", [this]() { zoom_out(); });
    button("+", [this]() { zoom_in(); });
    button("Fit", [this]() { zoom_fit(); });
    button("100%", [this]() { zoom_actual(); });
    button("Rotate", [this]() { rotate_90(); });
    refresh_style();
    on_close.connect([this] {
        stop_monitor();
        if (picker_ && picker_->is_visible()) picker_->close();
    });
}

ImageViewerWindow::~ImageViewerWindow() {
    stop_monitor();
}

void ImageViewerWindow::choose_file() {
    if (picker_ && picker_->is_visible()) picker_->close();
    picker_ = std::make_shared<FilePicker>("Open Image", false, current_file_, this);
    picker_->on_path.connect([this](const std::string &path) {
        open_image(path);
    });
    picker_->show();
}

std::string ImageViewerWindow::filename_only(const std::string &path) const {
    size_t slash = path.find_last_of('/');
    return (slash != std::string::npos) ? path.substr(slash + 1) : path;
}

void ImageViewerWindow::scan_directory() {
    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(directory_.c_str()), closedir);
    if (!dir) { drop_watch(); return; }
    std::vector<std::string> images;
    for (;;) {
        errno = 0;
        auto *ent = readdir(dir.get());
        if (!ent) {
            if (errno == EINTR) continue;
            if (errno) { drop_watch(); return; }
            break;
        }
        std::string name = ent->d_name;
        size_t dot = name.find_last_of('.');
        if (dot == std::string::npos) continue;

        std::string ext = name.substr(dot);
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
        if (ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp") {
            std::string full = directory_;
            if (full.back() != '/') full += '/';
            full += name;
            struct stat st{};
            if (!stat(full.c_str(), &st) && S_ISREG(st.st_mode)) images.push_back(std::move(full));
        }
    }
    std::sort(images.begin(), images.end());
    folder_images_.swap(images);
}

bool ImageViewerWindow::fail(const std::string &path, const std::string &reason) {
    status_ = reason + ": " + filename_only(path);
    update();
    return false;
}

// stb skips PNG CRCs and tolerates missing BMP scanlines and truncated JPEGs.
static bool complete_payload(const unsigned char *p, size_t size, int w, int h) {
    if (size < 2) return false;
    if (p[0] == 0x89) {
        auto big_endian = [](const unsigned char *b) {
            return (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
        };
        for (size_t pos = 8; pos + 12 <= size;) {
            size_t length = big_endian(p + pos);
            if (length > size - pos - 12) return false;
            const auto *type = p + pos + 4;
            if (crc32(0, type, length + 4) != big_endian(type + length + 4)) return false;
            if (!memcmp(type, "IEND", 4)) return length == 0;
            pos += length + 12;
        }
        return false;
    }
    if (p[0] == 0xff && p[1] == 0xd8) {
        for (size_t i = size - 1; i > 0; --i)
            if (p[i] == 0xd9 && p[i - 1] == 0xff) return true;
        return false;
    }
    if (p[0] != 'B' || p[1] != 'M') return true;
    if (size < 26) return false;
    uint32_t offset, header;
    memcpy(&offset, p + 10, 4);
    memcpy(&header, p + 14, 4);
    size_t depth = header == 12 ? 24 : 28;
    if (size < depth + 2 || offset > size || offset < 14ull + header) return false;
    size_t bits = p[depth] + 256u * p[depth + 1];
    return bits && ((w * bits + 31) / 32) * 4 * h <= size - offset;
}

static BitmapSurface scale_image(const BitmapSurface &source, Rect canvas, bool fit, float &zoom, int rotation);

bool ImageViewerWindow::open_image(const std::string &input) try {
    if (input.empty() || input.find('\0') != std::string::npos) return fail(input, "Invalid path");
    std::string path = input.find('/') == std::string::npos ? "./" + input : input;
    auto slash = path.rfind('/');
    std::string directory = slash ? path.substr(0, slash) : "/";
    struct stat st{};
    if (stat(path.c_str(), &st)) return fail(path, strerror(errno));
    if (!S_ISREG(st.st_mode)) return fail(path, "Not a regular file");
    File file(path);
    Snapshot before, after, named;
    if (!before.capture(file.fd)) return fail(path, strerror(errno));
    if (!S_ISREG(before.info.st_mode)) return fail(path, "Not a regular file");
    if (before.info.st_size <= 0) return fail(path, "Empty image");
    if (before.info.st_size > (32 << 20)) return fail(path, "File exceeds 32 MiB");
    const int size = static_cast<int>(before.info.st_size);
    auto bytes = std::make_unique<unsigned char[]>(size);
    for (int pos = 0; pos < size;) {
        ssize_t n = read(file.fd, bytes.get() + pos, std::min(size - pos, 65536));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return fail(path, strerror(errno));
        if (!n) return fail(path, "Unexpected end of file");
        pos += static_cast<int>(n);
    }
    auto stable = [&] {
        return after.capture(file.fd) && before.matches(after) && named.lookup(path) && before.matches(named);
    };
    if (!stable()) return fail(path, "File changed while reading");
    int w, h, channels;
    if (!stbi_info_from_memory(bytes.get(), size, &w, &h, &channels))
        return fail(path, "Invalid or unsupported image (PNG, JPEG, BMP)");
    if (bytes[0] == 'B' && h < 0 && h >= -STBI_MAX_DIMENSIONS) h = -h;
    if (w <= 0 || h <= 0 || w > STBI_MAX_DIMENSIONS || h > STBI_MAX_DIMENSIONS ||
        static_cast<size_t>(w) * h > (16u << 20)) return fail(path, "Image exceeds dimension or memory limit");
    if (!complete_payload(bytes.get(), size, w, h)) return fail(path, "Incomplete or corrupt image");
    int decoded_w, decoded_h;
    std::unique_ptr<unsigned char, decltype(&stbi_image_free)> data(
        stbi_load_from_memory(bytes.get(), size, &decoded_w, &decoded_h, &channels, 4), stbi_image_free);
    bytes.reset();
    if (!data || decoded_w != w || decoded_h != h) return fail(path, "Corrupt image or decoder memory limit");
    BitmapSurface original(w, h);
    if (!original.pixman_image()) return fail(path, "Cannot allocate image surface");
    auto *pixels = original.pixels();
    for (int i = 0; i < w * h; ++i) {
        const auto *p = data.get() + i * 4;
        int a = p[3];
        pixels[i] = Color(p[0] * a / 255, p[1] * a / 255, p[2] * a / 255, a).to_argb();
    }
    data.reset();
    float zoom = 1;
    auto rendered = scale_image(original, canvas_rect_, true, zoom, 0);
    if (!rendered.pixman_image()) return fail(path, "Cannot allocate preview");
    auto title = "SzpontView - " + filename_only(path);
    if (!stable()) return fail(path, "File changed during decoding");

    bool changed_dir = directory != directory_;
    if (changed_dir) stop_monitor();
    current_file_ = std::move(path);
    directory_ = std::move(directory);
    displayed_ = observed_ = before;
    missing_ = false;
    navigation_cursor_.clear();
    status_.clear();
    original_surface_ = std::move(original);
    rendered_surface_ = std::move(rendered);
    orig_w_ = w;
    orig_h_ = h;
    is_dragging_ = false;
    is_fit_ = true;
    zoom_scale_ = zoom;
    pan_x_ = 0;
    pan_y_ = 0;
    rotation_deg_ = 0;

    render_dirty_ = false;

    set_title(title);
    if (changed_dir) {
        folder_images_.clear();
        poll_timer_ = Application::instance()->set_interval(2000, [this] { synchronize(false); });
        synchronize(false);
    }
    update(Rect{0, 0, bounds_.width, bounds_.height});
    return true;
} catch (const std::bad_alloc &) {
    return fail(input, "Not enough memory for image");
}

void ImageViewerWindow::navigate(bool forward) {
    if (folder_images_.empty()) { fail(directory_, "No images in folder"); return; }
    const auto &cursor = navigation_cursor_.empty() ? current_file_ : navigation_cursor_;
    auto begin = folder_images_.begin(), end = folder_images_.end();
    auto it = forward ? std::upper_bound(begin, end, cursor) : std::lower_bound(begin, end, cursor);
    if (forward && it == end) it = begin;
    if (!forward) it = std::prev(it == begin ? end : it);
    // Advance past a broken entry on the next click without changing the displayed image.
    if (!open_image(*it)) navigation_cursor_ = *it;
}

void ImageViewerWindow::next_image() { navigate(true); }
void ImageViewerWindow::prev_image() { navigate(false); }

void ImageViewerWindow::drop_watch() {
    if (watch_fd_ < 0) return;
    Application::instance()->unwatch_fd(watch_fd_);
    ::close(watch_fd_); // Each instance owns exactly one directory watch.
    watch_fd_ = -1;
}

void ImageViewerWindow::stop_monitor() {
    drop_watch();
    auto *app = Application::instance();
    if (poll_timer_) app->cancel_timer(poll_timer_);
    if (refresh_timer_) app->cancel_timer(refresh_timer_);
    poll_timer_ = refresh_timer_ = 0;
    folder_ = {};
}

void ImageViewerWindow::drain_events() {
    char buffer[4096];
    bool lost = false;
    // Bound each callback so a busy directory cannot starve the X11 connection.
    for (int batch = 0; batch < 8 && !lost; ++batch) {
        ssize_t n = read(watch_fd_, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n <= 0) { lost = true; break; }
        size_t left = static_cast<size_t>(n);
        while (left >= sizeof(inotify_event)) {
            inotify_event event;
            memcpy(&event, buffer + n - left, sizeof(event));
            left -= sizeof(event);
            if (event.len > left || (event.mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_DELETE_SELF |
                                                   IN_MOVE_SELF | IN_UNMOUNT))) {
                lost = true;
                break;
            }
            left -= event.len;
        }
        if (left) lost = true;
    }
    if (lost) drop_watch();
    if (!refresh_timer_) {
        refresh_timer_ = Application::instance()->set_timeout(140, [this] {
            refresh_timer_ = 0;
            synchronize(true);
        });
    }
}

void ImageViewerWindow::synchronize(bool notified) try {
    bool rescan = notified;
    Snapshot folder;
    if (!folder.lookup(directory_, true)) {
        drop_watch();
        folder_images_.clear();
        if (!missing_) fail(current_file_, "Folder unavailable; showing last image");
        missing_ = true;
        return;
    }
    if (!folder.same_object(folder_)) drop_watch();
    if (watch_fd_ < 0) {
        rescan = true;
        int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd >= 0) {
            constexpr uint32_t mask = IN_ONLYDIR | IN_CREATE | IN_DELETE | IN_MOVE | IN_ATTRIB |
                                      IN_MODIFY | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF;
            if (inotify_add_watch(fd, directory_.c_str(), mask) < 0) ::close(fd);
            else {
                watch_fd_ = fd;
                Application::instance()->watch_fd(fd, [this] { drain_events(); });
            }
        }
    }
    // Arm before enumerating. A change during the scan queues another pass.
    rescan = rescan || !folder.version.filesystem || !folder.matches(folder_);
    folder_ = folder;
    if (rescan) scan_directory();

    Snapshot now;
    if (!now.lookup(current_file_)) {
        // Prefer a replacement at the same path. Only follow a rename when
        // the old name disappeared and the VFS generation still matches.
        if (errno == ENOENT && rescan && displayed_.version.filesystem) {
            for (const auto &candidate : folder_images_) {
                Snapshot moved;
                if (moved.lookup(candidate) && moved.same_object(displayed_)) {
                    if (open_image(candidate)) return;
                    missing_ = true;
                    return;
                }
            }
        }
        if (!missing_) fail(current_file_, "File removed or unavailable; showing last image");
        missing_ = true;
        return;
    }
    if (!missing_ && now.matches(observed_) && (now.version.filesystem || !notified)) return;
    // Remember even a failed revision to avoid decoding a corrupt file every tick.
    observed_ = now;
    missing_ = false;
    open_image(current_file_);
} catch (const std::bad_alloc &) {
    drop_watch();
    fail(directory_, "Not enough memory to refresh folder");
}

void ImageViewerWindow::zoom_in() {
    is_fit_ = false;
    zoom_scale_ *= 1.25f;
    if (zoom_scale_ > 10.0f) zoom_scale_ = 10.0f;
    render_dirty_ = true;
    update(Rect{0, 0, bounds_.width, bounds_.height});
}

void ImageViewerWindow::zoom_out() {
    is_fit_ = false;
    zoom_scale_ /= 1.25f;
    if (zoom_scale_ < 0.1f) zoom_scale_ = 0.1f;
    render_dirty_ = true;
    update(Rect{0, 0, bounds_.width, bounds_.height});
}

void ImageViewerWindow::zoom_fit() {
    is_fit_ = true;
    pan_x_ = 0;
    pan_y_ = 0;
    render_dirty_ = true;
    update(Rect{0, 0, bounds_.width, bounds_.height});
}

void ImageViewerWindow::zoom_actual() {
    is_fit_ = false;
    zoom_scale_ = 1.0f;
    pan_x_ = 0;
    pan_y_ = 0;
    render_dirty_ = true;
    update(Rect{0, 0, bounds_.width, bounds_.height});
}

void ImageViewerWindow::rotate_90() {
    rotation_deg_ = (rotation_deg_ + 90) % 360;
    render_dirty_ = true;
    update(Rect{0, 0, bounds_.width, bounds_.height});
}

void ImageViewerWindow::recompute_scaled_image() try {
    render_dirty_ = false;
    auto next = scale_image(original_surface_, canvas_rect_, is_fit_, zoom_scale_, rotation_deg_);
    if (next.pixman_image()) rendered_surface_ = std::move(next);
    else status_ = "Cannot allocate preview";
} catch (const std::bad_alloc &) {
    status_ = "Not enough memory for preview";
}

static BitmapSurface scale_image(const BitmapSurface &source, Rect canvas, bool fit, float &zoom, int rotation) {
    const int w = source.width(), h = source.height();

    int eff_orig_w = (rotation == 90 || rotation == 270) ? h : w;
    int eff_orig_h = (rotation == 90 || rotation == 270) ? w : h;

    int avail_w = canvas.width - ui_px(32);
    int avail_h = canvas.height - ui_px(32);
    if (avail_w < 10) avail_w = 10;
    if (avail_h < 10) avail_h = 10;

    int target_w = 0;
    int target_h = 0;

    if (fit) {
        float scale_w = (float)avail_w / (float)eff_orig_w;
        float scale_h = (float)avail_h / (float)eff_orig_h;
        float fit_scale = std::min(scale_w, scale_h);
        if (fit_scale > 1.0f) fit_scale = 1.0f; // don't upscale beyond 100% on fit
        zoom = fit_scale;
        target_w = (int)(eff_orig_w * fit_scale);
        target_h = (int)(eff_orig_h * fit_scale);
    } else {
        target_w = (int)(eff_orig_w * zoom);
        target_h = (int)(eff_orig_h * zoom);
    }

    auto pixels = static_cast<double>(target_w) * target_h;
    if (pixels > 10000000) {
        auto factor = sqrt(10000000 / pixels);
        target_w = static_cast<int>(target_w * factor);
        target_h = static_cast<int>(target_h * factor);
        zoom *= factor;
    }
    if (target_w < 4) target_w = 4;
    if (target_h < 4) target_h = 4;

    BitmapSurface rendered(target_w, target_h);

    for (int dy = 0; dy < target_h; ++dy) {
        int sy = (static_cast<int64_t>(dy) * eff_orig_h) / target_h;
        if (sy >= eff_orig_h) sy = eff_orig_h - 1;

        for (int dx = 0; dx < target_w; ++dx) {
            int sx = (static_cast<int64_t>(dx) * eff_orig_w) / target_w;
            if (sx >= eff_orig_w) sx = eff_orig_w - 1;

            // Map (sx, sy) through rotation
            int src_x = sx;
            int src_y = sy;
            if (rotation == 90) {
                src_x = sy;
                src_y = h - 1 - sx;
            } else if (rotation == 180) {
                src_x = w - 1 - sx;
                src_y = h - 1 - sy;
            } else if (rotation == 270) {
                src_x = w - 1 - sy;
                src_y = sx;
            }

            rendered.scanline(dy)[dx] = source.scanline(src_y)[src_x];
        }
    }
    return rendered;
}

void ImageViewerWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    int pad = ui_px(8), x = pad, y = pad;
    int row = ThemeManager::instance().control_height();
    for (size_t i = 0; i < controls_.size(); ++i) {
        int w = ui_px(i == 3 || i == 4 ? 34 : 62);
        if (x + w > width() - pad && x > pad) { x = pad; y += row + pad; }
        controls_[i]->set_bounds({x, y, w, row});
        x += w + pad;
    }
    int toolbar_height = y + row + ui_px(30);
    toolbar_rect_ = {0, 0, width(), toolbar_height};
    canvas_rect_ = {0, toolbar_height, width(), height() - toolbar_height};
    if (is_fit_) render_dirty_ = true;
}

void ImageViewerWindow::on_paint(Painter &painter) {
    auto &theme = current_theme();
    painter.fill_rect(toolbar_rect_, theme.surface());
    painter.fill_rect({0, toolbar_rect_.bottom() - 1, width(), 1}, theme.surface_border());
    painter.fill_rect(canvas_rect_, theme.background());

    if (orig_w_ > 0 && render_dirty_) recompute_scaled_image();
    std::string caption = status_;
    if (caption.empty() && orig_w_ > 0 && orig_h_ > 0) {
        caption = filename_only(current_file_) + "   ·   " + std::to_string(orig_w_) + " × " +
                  std::to_string(orig_h_) + "   ·   " + std::to_string(static_cast<int>(zoom_scale_ * 100)) + "%";
    }
    painter.draw_text({ui_px(10), toolbar_rect_.bottom() - ui_px(25), width() - ui_px(20), ui_px(22)},
                      caption, theme.caption_font(), status_.empty() ? theme.text_secondary() : theme.danger());
    if (orig_w_ <= 0 || orig_h_ <= 0) {
        painter.draw_text(canvas_rect_, "Open an image to view it here", theme.default_font(),
                          theme.text_secondary(), TextAlignment::Center);
        return;
    }
    painter.push_clip(canvas_rect_);
    int x = (canvas_rect_.width - rendered_surface_.width()) / 2 + pan_x_;
    int y = canvas_rect_.y + (canvas_rect_.height - rendered_surface_.height()) / 2 + pan_y_;
    painter.draw_bitmap({x, y}, rendered_surface_);
    painter.draw_rect({x - 1, y - 1, rendered_surface_.width() + 2, rendered_surface_.height() + 2}, theme.surface_border());
    painter.pop_clip();
}

void ImageViewerWindow::on_mouse_wheel(MouseEvent &event) {
    if (!canvas_rect_.contains(event.pos())) return;
    if (event.wheel() < 0) zoom_in();
    else zoom_out();
}

void ImageViewerWindow::on_mouse_down(MouseEvent &event) {
    if (event.button() == MouseButton::Left && canvas_rect_.contains(event.pos())) {
        is_dragging_ = true;
        drag_start_mouse_ = event.pos();
        drag_start_pan_x_ = pan_x_;
        drag_start_pan_y_ = pan_y_;
    }
}

void ImageViewerWindow::on_mouse_up(MouseEvent &) {
    is_dragging_ = false;
}

void ImageViewerWindow::on_mouse_move(MouseEvent &event) {
    if (is_dragging_) {
        Point p = event.pos();
        pan_x_ = drag_start_pan_x_ + (p.x - drag_start_mouse_.x);
        pan_y_ = drag_start_pan_y_ + (p.y - drag_start_mouse_.y);
        update(canvas_rect_);
    }
}

void ImageViewerWindow::on_key_down(KeyEvent &event) {
    uint32_t sym = event.keysym();
    if (event.modifiers().ctrl && sym == XK_o) { choose_file(); return; }
    if (sym == XK_Left || sym == XK_BackSpace) {
        prev_image();
        return;
    }
    if (sym == XK_Right || sym == XK_space) {
        next_image();
        return;
    }
    if (sym == XK_plus || sym == XK_equal || sym == XK_KP_Add) {
        zoom_in();
        return;
    }
    if (sym == XK_minus || sym == XK_KP_Subtract) {
        zoom_out();
        return;
    }
    if (sym == XK_f || sym == XK_0) {
        zoom_fit();
        return;
    }
    if (sym == XK_1) {
        zoom_actual();
        return;
    }
    if (sym == XK_r || sym == XK_R) {
        rotate_90();
        return;
    }
    if (sym == XK_q || sym == XK_Q || sym == XK_Escape) {
        close();
        return;
    }
}

} // namespace SzpontView
