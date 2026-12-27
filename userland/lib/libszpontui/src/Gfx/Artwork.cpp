#include <SzpontUI/Gfx/Artwork.hpp>
#include <SzpontUI/Gfx/ImageOrientation.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <dirent.h>
#include <map>
#include <unordered_set>
#include <sys/stat.h>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_SIMD
#define STBI_NO_THREAD_LOCALS
#define STBI_MAX_DIMENSIONS 8192
#include "stb_image.h"

namespace SzpontUI {

std::unique_ptr<BitmapSurface> load_artwork(const std::string &path, Size size, bool cover) {
    if (path.empty() || size.is_empty() || size.width > 8192 || size.height > 8192 ||
        static_cast<int64_t>(size.width) * size.height > 20000000) return nullptr;
    struct stat status {};
    if (stat(path.c_str(), &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_size <= 0 || status.st_size > 32 * 1024 * 1024) return nullptr;

    // Inspect metadata and decode from the same bounded file snapshot.
    const int length = static_cast<int>(status.st_size);
    std::unique_ptr<unsigned char[]> bytes(new (std::nothrow) unsigned char[length]);
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path.c_str(), "rb"), fclose);
    if (!bytes || !file || fread(bytes.get(), 1, length, file.get()) != static_cast<size_t>(length))
        return nullptr;
    file.reset();
    int width = 0, height = 0, channels = 0;
    if (!stbi_info_from_memory(bytes.get(), length, &width, &height, &channels) || width <= 0 || height <= 0 ||
        static_cast<int64_t>(width) * height > 20000000) return nullptr;
    const auto orientation = ImageOrientation::from_jpeg(bytes.get(), length);
    std::unique_ptr<unsigned char, decltype(&stbi_image_free)> image(
        stbi_load_from_memory(bytes.get(), length, &width, &height, &channels, 4), stbi_image_free);
    bytes.reset();
    if (!image) return nullptr;
    if (orientation.swaps_axes()) std::swap(width, height);

    auto surface = std::make_unique<BitmapSurface>(size.width, size.height);
    double scale_x = static_cast<double>(width) / size.width;
    double scale_y = static_cast<double>(height) / size.height;
    if (cover) scale_x = scale_y = std::min(scale_x, scale_y);
    double left = (width - size.width * scale_x) * 0.5;
    double top = (height - size.height * scale_y) * 0.5;
    const auto pixel = [&](int x, int y) {
        const auto *rgba = image.get() + orientation.index(x, y, width, height) * 4;
        return Color(rgba[0] * rgba[3] / 255, rgba[1] * rgba[3] / 255,
                     rgba[2] * rgba[3] / 255, rgba[3]);
    };

    for (int y = 0; y < size.height; ++y) {
        double sy = std::clamp(top + (y + 0.5) * scale_y - 0.5, 0.0, height - 1.0);
        int y1 = static_cast<int>(sy);
        int y2 = std::min(y1 + 1, height - 1);
        for (int x = 0; x < size.width; ++x) {
            double sx = std::clamp(left + (x + 0.5) * scale_x - 0.5, 0.0, width - 1.0);
            int x1 = static_cast<int>(sx);
            int x2 = std::min(x1 + 1, width - 1);
            if (cover) {
                surface->set_pixel(x, y, pixel(static_cast<int>(sx + 0.5), static_cast<int>(sy + 0.5)));
            } else {
                auto above = Color::lerp(pixel(x1, y1), pixel(x2, y1), sx - x1);
                auto below = Color::lerp(pixel(x1, y2), pixel(x2, y2), sx - x1);
                surface->set_pixel(x, y, Color::lerp(above, below, sy - y1));
            }
        }
    }
    return surface;
}

std::string default_wallpaper() {
    return ThemeManager::instance().is_dark() ? "/usr/share/artwork/szpont-dark.png"
                                              : "/usr/share/artwork/szpont-light.png";
}

const BitmapSurface &app_icon(const std::string &name, const std::string &app_id, int size) {
    size = std::clamp(size, 8, 256);
    static std::map<std::string, std::unique_ptr<BitmapSurface>> cache;
    static std::unordered_set<std::string> catalog;
    static bool catalog_built = false;
    static const auto connection = ThemeManager::instance().changed.connect([]() {
        cache.clear();
        catalog.clear();
        catalog_built = false;
    });
    (void)connection;
    std::string key = std::to_string(size) + "/" + name + "/" + app_id;
    auto found = cache.find(key);
    if (found != cache.end()) return *found->second;

    if (!catalog_built) {
        catalog_built = true;
        auto scan_dir = [&](const std::string &dir_path) {
            DIR *dir = opendir(dir_path.c_str());
            if (!dir) return;
            while (auto *ent = readdir(dir)) {
                if (ent->d_name[0] == '.') continue;
                catalog.emplace(dir_path + ent->d_name);
            }
            closedir(dir);
        };
        for (const char *theme : {"Szpont", "hicolor"}) {
            for (int source : {24, 32, 48, 64, 128}) {
                scan_dir(std::string("/usr/share/icons/") + theme + "/" +
                         std::to_string(source) + "x" + std::to_string(source) + "/apps/");
            }
        }
        for (const char *dir : {"/usr/share/pixmaps/", "/usr/share/icons/", "/usr/share/artwork/"}) {
            scan_dir(dir);
        }
    }

    auto image = name.empty() || name.front() != '/' ? nullptr : load_artwork(name, {size, size});
    int sizes[] = {24, 32, 48, 64, 128};
    std::sort(std::begin(sizes), std::end(sizes), [size](int a, int b) {
        int da = std::abs(a - size), db = std::abs(b - size);
        return da == db ? a > b : da < db;
    });
    for (auto candidate : {name, app_id}) {
        if (image) break;
        if (candidate.empty() || candidate.find('/') != std::string::npos) continue;
        if (candidate.size() > 4 && candidate.substr(candidate.size() - 4) == ".png")
            candidate.resize(candidate.size() - 4);
        for (const char *theme : {"Szpont", "hicolor"}) {
            for (int source : sizes) {
                auto path = std::string("/usr/share/icons/") + theme + "/" +
                            std::to_string(source) + "x" + std::to_string(source) +
                            "/apps/" + candidate + ".png";
                if (catalog.count(path)) {
                    image = load_artwork(path, {size, size});
                    if (image) break;
                }
            }
            if (image) break;
        }
        for (const char *dir : {"/usr/share/pixmaps/", "/usr/share/icons/", "/usr/share/artwork/"}) {
            if (image) break;
            auto path = std::string(dir) + candidate + ".png";
            if (catalog.count(path)) {
                image = load_artwork(path, {size, size});
            }
        }
    }
    if (!image) {
        image = std::make_unique<BitmapSurface>(size, size);
        Painter painter(*image);
        painter.fill_rounded_rect({0, 0, size, size}, size / 4, current_theme().surface_active());
        draw_symbol(painter, Symbol::Apps, {size / 5, size / 5, size * 3 / 5, size * 3 / 5},
                    current_theme().accent());
    }
    if (cache.size() >= 192) cache.clear();
    return *cache.emplace(key, std::move(image)).first->second;
}

void draw_symbol(Painter &painter, Symbol symbol, const Rect &bounds, Color color) {
    auto x = [&](int value) { return bounds.x + value * bounds.width / 24; };
    auto y = [&](int value) { return bounds.y + value * bounds.height / 24; };
    int stroke = std::max(1, bounds.width / 11);
    auto line = [&](int x1, int y1, int x2, int y2) {
        painter.draw_line({x(x1), y(y1)}, {x(x2), y(y2)}, color, stroke);
    };
    auto rect = [&](int left, int top, int right, int bottom) {
        painter.draw_rounded_rect({x(left), y(top), x(right) - x(left), y(bottom) - y(top)}, stroke, color, stroke);
    };
    switch (symbol) {
        case Symbol::Apps:
            rect(3, 3, 10, 10); rect(14, 3, 21, 10);
            rect(3, 14, 10, 21); rect(14, 14, 21, 21);
            break;
        case Symbol::Folder:
            rect(2, 8, 22, 21); line(3, 8, 3, 4); line(3, 4, 10, 4); line(10, 4, 14, 8);
            break;
        case Symbol::File:
            rect(5, 2, 19, 22); line(8, 11, 16, 11); line(8, 16, 16, 16);
            break;
        case Symbol::Power:
            line(12, 2, 12, 12); line(6, 6, 3, 12); line(3, 12, 6, 19);
            line(6, 19, 12, 22); line(12, 22, 18, 19); line(18, 19, 21, 12); line(21, 12, 18, 6);
            break;
        case Symbol::Sun:
            painter.draw_rounded_rect({x(7), y(7), x(17)-x(7), y(17)-y(7)}, x(12)-x(7), color, stroke);
            line(12, 1, 12, 4); line(12, 20, 12, 23); line(1, 12, 4, 12); line(20, 12, 23, 12);
            line(4, 4, 6, 6); line(18, 18, 20, 20); line(18, 6, 20, 4); line(4, 20, 6, 18);
            break;
        case Symbol::Moon:
            line(12, 3, 6, 5); line(6, 5, 3, 11); line(3, 11, 6, 18); line(6, 18, 13, 21);
            line(13, 21, 19, 18); line(19, 18, 22, 12); line(22, 12, 16, 15);
            line(16, 15, 11, 11); line(11, 11, 12, 3);
            break;
        case Symbol::Close: line(6, 6, 18, 18); line(18, 6, 6, 18); break;
        case Symbol::Minimize: line(5, 14, 19, 14); break;
        case Symbol::Maximize: rect(5, 5, 19, 19); break;
        case Symbol::Restore: rect(4, 8, 16, 20); line(8, 4, 20, 4); line(20, 4, 20, 16); break;
        case Symbol::Palette:
            rect(3, 3, 21, 21); line(7, 8, 17, 8); line(7, 13, 14, 13);
            painter.fill_rounded_rect({x(14), y(15), std::max(3, x(19) - x(14)), std::max(3, y(20) - y(15))},
                                      std::max(1, stroke), color);
            break;
        case Symbol::Desktop:
            rect(2, 4, 22, 18); line(8, 21, 16, 21); line(12, 18, 12, 21); line(5, 15, 19, 15);
            break;
        case Symbol::Terminal:
            rect(2, 4, 22, 20); line(6, 9, 10, 12); line(10, 12, 6, 15); line(12, 15, 18, 15);
            break;
        case Symbol::Display:
            rect(3, 4, 21, 17); line(9, 20, 15, 20); line(12, 17, 12, 20);
            break;
        case Symbol::Network:
            rect(3, 4, 21, 12); line(12, 12, 12, 18); line(6, 18, 18, 18);
            line(7, 8, 10, 8); line(13, 8, 17, 8);
            break;
        case Symbol::Info:
            painter.draw_rounded_rect({x(3), y(3), x(21) - x(3), y(21) - y(3)}, x(12) - x(3), color, stroke);
            line(12, 11, 12, 17); line(12, 7, 12, 8);
            break;
        case Symbol::Search:
            painter.draw_rounded_rect({x(3), y(3), x(15) - x(3), y(15) - y(3)}, x(9) - x(3), color, stroke);
            line(14, 14, 21, 21);
            break;
        case Symbol::Plus:
            line(12, 5, 12, 19); line(5, 12, 19, 12);
            break;
        case Symbol::Check:
            line(5, 12, 10, 17); line(10, 17, 19, 7);
            break;
    }
}

} // namespace SzpontUI
