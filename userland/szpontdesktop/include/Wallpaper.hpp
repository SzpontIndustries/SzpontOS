#pragma once

#include <SzpontUI/Gfx/Artwork.hpp>
#include <X11/Xlib.h>

namespace SzpontDesktop {

class WallpaperManager {
public:
    WallpaperManager(Display *display, Window root, int screen)
        : display_(display), root_(root), screen_(screen) {}
    ~WallpaperManager();
    void apply(SzpontUI::Size size, const std::string &path);

private:
    Display *display_;
    Window root_;
    int screen_;
    Pixmap pixmap_{None};
    SzpontUI::Size size_;
    std::string path_;
};

} // namespace SzpontDesktop
