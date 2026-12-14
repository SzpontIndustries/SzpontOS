#pragma once

#include <SzpontUI/Gfx/Painter.hpp>
#include <memory>
#include <string>

namespace SzpontUI {

std::unique_ptr<BitmapSurface> load_artwork(const std::string &path, Size size, bool cover = false);
std::string default_wallpaper();
const BitmapSurface &app_icon(const std::string &name, const std::string &app_id, int size);

enum class Symbol {
    Apps, Folder, File, Power, Sun, Moon, Close, Minimize, Maximize, Restore,
    Palette, Desktop, Terminal, Display, Network, Info, Search, Plus, Check
};
void draw_symbol(Painter &painter, Symbol symbol, const Rect &bounds, Color color);

} // namespace SzpontUI
