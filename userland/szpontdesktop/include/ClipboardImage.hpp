#pragma once

#include <SzpontUI/Gfx/BitmapSurface.hpp>
#include <atomic>
#include <memory>
#include <string>

namespace SzpontDesktop {

struct ClipboardImage {
    std::string png;
    int width{}, height{};
    SzpontUI::BitmapSurface thumbnail;

    size_t bytes() const { return png.size() + size_t(thumbnail.stride()) * thumbnail.height(); }
};

struct ClipboardDecode {
    std::shared_ptr<const std::string> input;
    std::shared_ptr<const ClipboardImage> result;
    std::atomic<bool> cancelled{}, done{};
    uint64_t generation{};
    void run();
};

} // namespace SzpontDesktop
