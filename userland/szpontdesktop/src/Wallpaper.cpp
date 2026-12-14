#include "Wallpaper.hpp"
#include <SzpontUI/Theme/Theme.hpp>
#include <X11/Xutil.h>
#include <cstdlib>
#include <cstring>

namespace SzpontDesktop {

using namespace SzpontUI;

WallpaperManager::~WallpaperManager() {
    if (pixmap_ == None) return;
    XSetWindowBackgroundPixmap(display_, root_, None);
    XFreePixmap(display_, pixmap_);
}

void WallpaperManager::apply(Size size, const std::string &path) {
    const auto resolved = path.empty() || path == "auto" ? default_wallpaper() : path;
    if (size == size_ && resolved == path_ && pixmap_ != None) return;
    if (size.is_empty()) return;
    auto surface = load_artwork(resolved, size, true);
    if (!surface && resolved != default_wallpaper()) surface = load_artwork(default_wallpaper(), size, true);
    if (!surface) {
        surface = std::make_unique<BitmapSurface>(size.width, size.height);
        Painter painter(*surface);
        painter.fill_gradient({0, 0, size.width, size.height}, current_theme().background(),
                              current_theme().surface_active(), false);
    }
    const auto depth = DefaultDepth(display_, screen_);
    auto *visual = DefaultVisual(display_, screen_);
    Pixmap next = XCreatePixmap(display_, root_, size.width, size.height, depth);
    if (next == None) return;
    XImage *image = XCreateImage(display_, visual, depth, ZPixmap, 0, nullptr,
                                 size.width, size.height, 32, 0);
    if (!image) { XFreePixmap(display_, next); return; }
    image->data = static_cast<char *>(calloc(image->bytes_per_line, size.height));
    if (!image->data) { XDestroyImage(image); XFreePixmap(display_, next); return; }
    if (image->bits_per_pixel == 32 && image->bytes_per_line == size.width * 4 &&
        visual->red_mask == 0xff0000 && visual->green_mask == 0xff00 && visual->blue_mask == 0xff) {
        memcpy(image->data, surface->pixels(), static_cast<size_t>(image->bytes_per_line) * size.height);
    } else {
        for (int y = 0; y < size.height; ++y)
            for (int x = 0; x < size.width; ++x)
                XPutPixel(image, x, y, surface->get_pixel(x, y).to_argb() & 0xFFFFFF);
    }
    GC gc = XCreateGC(display_, next, 0, nullptr);
    XPutImage(display_, next, gc, image, 0, 0, 0, 0, size.width, size.height);
    XFreeGC(display_, gc);
    XDestroyImage(image);
    XSetWindowBackgroundPixmap(display_, root_, next);
    XClearWindow(display_, root_);
    if (pixmap_ != None) XFreePixmap(display_, pixmap_);
    pixmap_ = next;
    size_ = size;
    path_ = resolved;
}

} // namespace SzpontDesktop
