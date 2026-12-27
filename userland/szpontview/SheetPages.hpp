#pragma once

#include "PngExport.hpp"
#include <algorithm>
#include <string>

namespace SzpontView {

// Pages are ranges in the pinned selection, never a collection of canvases.
struct SheetPages {
    static constexpr size_t max_images = 65536, max_pages = 4096;
    PngSheet layout;
    int rows{};
    std::string pattern = "contact-sheet-{page}.png";

    size_t capacity() const { return size_t(rows) * layout.columns; }
    size_t count(size_t images) const {
        if (!images || images > max_images || rows < 1 || rows > PngSize::max_side ||
            layout.columns < 1 || layout.columns > PngSize::max_side ||
            !layout.dimensions(std::min(images, capacity())).valid()) return 0;
        size_t pages = 1 + (images - 1) / capacity();
        return pages <= max_pages ? pages : 0;
    }
    size_t first(size_t page) const { return page * capacity(); }
    size_t end(size_t page, size_t images) const { return std::min(first(page + 1), images); }
    PngSize dimensions(size_t page, size_t images) const {
        return layout.dimensions(end(page, images) - first(page));
    }
    std::string range(size_t page, size_t images) const {
        return std::to_string(first(page) + 1) + "–" + std::to_string(end(page, images));
    }
    bool valid_pattern() const {
        auto at = pattern.find("{page}");
        return at != std::string::npos && pattern.size() <= 255 && pattern.rfind("{page}") == at &&
               pattern.size() >= 10 && !pattern.compare(pattern.size() - 4, 4, ".png") &&
               std::none_of(pattern.begin(), pattern.end(), [](unsigned char c) { return c < 32 || c == '/'; });
    }
    std::string name(size_t page) const {
        auto leaf = pattern;
        return leaf.replace(leaf.find("{page}"), 6, std::to_string(10001 + page).substr(1));
    }
};

} // namespace SzpontView
