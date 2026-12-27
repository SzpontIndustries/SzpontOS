#pragma once

#include <SzpontUI/Gfx/Artwork.hpp>
#include <X11/Xlib.h>

namespace SzpontDesktop {

class WallpaperManager {
public:
    WallpaperManager(Display *display, Window root, int screen);
    ~WallpaperManager();
    void apply(SzpontUI::Size size, const std::string &path);

private:
    struct Worker;
    struct Upload;
    void receive(bool immediate = false);
    void upload_rows();

    Display *display_;
    Window root_;
    int screen_;
    Pixmap pixmap_{None};
    SzpontUI::Size size_;
    std::string path_;
    std::unique_ptr<Worker> worker_;
    std::unique_ptr<Upload> upload_;
};

} // namespace SzpontDesktop
