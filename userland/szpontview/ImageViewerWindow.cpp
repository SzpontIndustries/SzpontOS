#include "ImageViewerWindow.hpp"
#include <cstdio>
#include <cmath>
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

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_SIMD
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"

namespace SzpontView {

using namespace SzpontUI;

static unsigned char *read_file_to_buffer(const char *path, size_t *out_size) {
    if (!path || !path[0]) return nullptr;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return nullptr;

    off_t size = lseek(fd, 0, SEEK_END);
    if (size <= 0) {
        close(fd);
        return nullptr;
    }
    lseek(fd, 0, SEEK_SET);

    unsigned char *buf = (unsigned char *)malloc((size_t)size);
    if (!buf) {
        close(fd);
        return nullptr;
    }

    size_t total_read = 0;
    while (total_read < (size_t)size) {
        ssize_t n = read(fd, buf + total_read, (size_t)size - total_read);
        if (n <= 0) break;
        total_read += (size_t)n;
    }
    close(fd);

    if (total_read != (size_t)size) {
        free(buf);
        return nullptr;
    }

    *out_size = (size_t)size;
    return buf;
}

ImageViewerWindow::ImageViewerWindow(int width, int height, const std::string &initial_path)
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
    auto start = initial_path.empty() ? default_wallpaper() : initial_path;
    if (!open_image(start)) status_ = "This image could not be opened.";
}

void ImageViewerWindow::choose_file() {
    if (picker_ && picker_->is_visible()) picker_->close();
    picker_ = std::make_shared<FilePicker>("Open Image", false, current_file_, this);
    picker_->on_path.connect([this](const std::string &path) {
        if (!open_image(path)) { status_ = "This image could not be opened."; update(); }
    });
    picker_->show();
}

std::string ImageViewerWindow::filename_only(const std::string &path) const {
    size_t slash = path.find_last_of('/');
    return (slash != std::string::npos) ? path.substr(slash + 1) : path;
}

void ImageViewerWindow::scan_directory(const std::string &filepath) {
    folder_images_.clear();
    current_index_ = -1;

    size_t slash = filepath.find_last_of('/');
    std::string dir_path = (slash != std::string::npos) ? filepath.substr(0, slash) : ".";
    if (dir_path.empty()) dir_path = "/";

    DIR *dir = opendir(dir_path.c_str());
    if (!dir) return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != nullptr) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;

        std::string name = ent->d_name;
        size_t dot = name.find_last_of('.');
        if (dot == std::string::npos) continue;

        std::string ext = name.substr(dot);
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp") {
            std::string full = dir_path;
            if (full.back() != '/') full += '/';
            full += name;
            folder_images_.push_back(full);
        }
    }
    closedir(dir);

    std::sort(folder_images_.begin(), folder_images_.end());

    for (size_t i = 0; i < folder_images_.size(); ++i) {
        if (folder_images_[i] == filepath) {
            current_index_ = (int)i;
            break;
        }
    }
}

bool ImageViewerWindow::load_image_file(const std::string &path) {
    size_t file_size = 0;
    unsigned char *file_buf = read_file_to_buffer(path.c_str(), &file_size);
    if (!file_buf) return false;

    int w = 0, h = 0, channels = 0;
    unsigned char *data = stbi_load_from_memory(file_buf, (int)file_size, &w, &h, &channels, 4);
    free(file_buf);

    if (!data || w <= 0 || h <= 0) return false;

    orig_w_ = w;
    orig_h_ = h;
    rotation_deg_ = 0;

    original_surface_.resize(w, h);
    const uint32_t *src32 = (const uint32_t *)data;

    for (int y = 0; y < h; ++y) {
        const uint32_t *src_row = src32 + y * w;
        for (int x = 0; x < w; ++x) {
            uint32_t rgba = src_row[x];
            uint32_t r = rgba & 0xFF;
            uint32_t g = (rgba >> 8) & 0xFF;
            uint32_t b = (rgba >> 16) & 0xFF;
            uint32_t a = (rgba >> 24) & 0xFF;

            if (a == 0) {
                r = g = b = 0;
            } else if (a < 255) {
                r = (r * a) / 255;
                g = (g * a) / 255;
                b = (b * a) / 255;
            }

            original_surface_.set_pixel(x, y, Color((uint8_t)r, (uint8_t)g, (uint8_t)b, (uint8_t)a));
        }
    }

    stbi_image_free(data);
    return true;
}

bool ImageViewerWindow::open_image(const std::string &path) {
    status_.clear();
    if (!load_image_file(path)) return false;

    current_file_ = path;
    scan_directory(path);

    is_fit_ = true;
    zoom_scale_ = 1.0f;
    pan_x_ = 0;
    pan_y_ = 0;
    rotation_deg_ = 0;

    cached_w_ = 0;
    cached_h_ = 0;
    cached_rot_ = 0;

    set_title("SzpontView - " + filename_only(current_file_));
    update(Rect{0, 0, bounds_.width, bounds_.height});
    return true;
}

void ImageViewerWindow::next_image() {
    if (folder_images_.empty()) return;
    int next_idx = (current_index_ + 1) % folder_images_.size();
    open_image(folder_images_[next_idx]);
}

void ImageViewerWindow::prev_image() {
    if (folder_images_.empty()) return;
    int prev_idx = (current_index_ - 1 + (int)folder_images_.size()) % folder_images_.size();
    open_image(folder_images_[prev_idx]);
}

void ImageViewerWindow::zoom_in() {
    is_fit_ = false;
    zoom_scale_ *= 1.25f;
    if (zoom_scale_ > 10.0f) zoom_scale_ = 10.0f;
    cached_w_ = 0;
    update(Rect{0, 0, bounds_.width, bounds_.height});
}

void ImageViewerWindow::zoom_out() {
    is_fit_ = false;
    zoom_scale_ /= 1.25f;
    if (zoom_scale_ < 0.1f) zoom_scale_ = 0.1f;
    cached_w_ = 0;
    update(Rect{0, 0, bounds_.width, bounds_.height});
}

void ImageViewerWindow::zoom_fit() {
    is_fit_ = true;
    pan_x_ = 0;
    pan_y_ = 0;
    cached_w_ = 0;
    update(Rect{0, 0, bounds_.width, bounds_.height});
}

void ImageViewerWindow::zoom_actual() {
    is_fit_ = false;
    zoom_scale_ = 1.0f;
    pan_x_ = 0;
    pan_y_ = 0;
    cached_w_ = 0;
    update(Rect{0, 0, bounds_.width, bounds_.height});
}

void ImageViewerWindow::rotate_90() {
    rotation_deg_ = (rotation_deg_ + 90) % 360;
    cached_w_ = 0;
    update(Rect{0, 0, bounds_.width, bounds_.height});
}

void ImageViewerWindow::recompute_scaled_image() {
    if (orig_w_ <= 0 || orig_h_ <= 0) return;

    int eff_orig_w = (rotation_deg_ == 90 || rotation_deg_ == 270) ? orig_h_ : orig_w_;
    int eff_orig_h = (rotation_deg_ == 90 || rotation_deg_ == 270) ? orig_w_ : orig_h_;

    int avail_w = canvas_rect_.width - ui_px(32);
    int avail_h = canvas_rect_.height - ui_px(32);
    if (avail_w < 10) avail_w = 10;
    if (avail_h < 10) avail_h = 10;

    int target_w = 0;
    int target_h = 0;

    if (is_fit_) {
        float scale_w = (float)avail_w / (float)eff_orig_w;
        float scale_h = (float)avail_h / (float)eff_orig_h;
        float fit_scale = std::min(scale_w, scale_h);
        if (fit_scale > 1.0f) fit_scale = 1.0f; // don't upscale beyond 100% on fit
        zoom_scale_ = fit_scale;
        target_w = (int)(eff_orig_w * fit_scale);
        target_h = (int)(eff_orig_h * fit_scale);
    } else {
        target_w = (int)(eff_orig_w * zoom_scale_);
        target_h = (int)(eff_orig_h * zoom_scale_);
    }

    auto pixels = static_cast<double>(target_w) * target_h;
    if (pixels > 10000000) {
        auto factor = sqrt(10000000 / pixels);
        target_w = static_cast<int>(target_w * factor);
        target_h = static_cast<int>(target_h * factor);
        zoom_scale_ *= factor;
    }
    if (target_w < 4) target_w = 4;
    if (target_h < 4) target_h = 4;

    if (target_w == cached_w_ && target_h == cached_h_ && rotation_deg_ == cached_rot_) {
        return;
    }

    cached_w_ = target_w;
    cached_h_ = target_h;
    cached_rot_ = rotation_deg_;

    rendered_surface_.resize(target_w, target_h);

    for (int dy = 0; dy < target_h; ++dy) {
        int sy = (dy * eff_orig_h) / target_h;
        if (sy >= eff_orig_h) sy = eff_orig_h - 1;

        for (int dx = 0; dx < target_w; ++dx) {
            int sx = (dx * eff_orig_w) / target_w;
            if (sx >= eff_orig_w) sx = eff_orig_w - 1;

            // Map (sx, sy) through rotation
            int src_x = sx;
            int src_y = sy;
            if (rotation_deg_ == 90) {
                src_x = sy;
                src_y = orig_h_ - 1 - sx;
            } else if (rotation_deg_ == 180) {
                src_x = orig_w_ - 1 - sx;
                src_y = orig_h_ - 1 - sy;
            } else if (rotation_deg_ == 270) {
                src_x = orig_w_ - 1 - sy;
                src_y = sx;
            }

            if (src_x >= 0 && src_x < orig_w_ && src_y >= 0 && src_y < orig_h_) {
                rendered_surface_.set_pixel(dx, dy, original_surface_.get_pixel(src_x, src_y));
            }
        }
    }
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
}

void ImageViewerWindow::on_paint(Painter &painter) {
    auto &theme = current_theme();
    painter.fill_rect(toolbar_rect_, theme.surface());
    painter.fill_rect({0, toolbar_rect_.bottom() - 1, width(), 1}, theme.surface_border());
    painter.fill_rect(canvas_rect_, theme.background());

    if (orig_w_ > 0 && orig_h_ > 0) recompute_scaled_image();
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
    int x = (canvas_rect_.width - cached_w_) / 2 + pan_x_;
    int y = canvas_rect_.y + (canvas_rect_.height - cached_h_) / 2 + pan_y_;
    painter.draw_bitmap({x, y}, rendered_surface_);
    painter.draw_rect({x - 1, y - 1, cached_w_ + 2, cached_h_ + 2}, theme.surface_border());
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
