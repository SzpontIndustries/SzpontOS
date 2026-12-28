/*
 * Szpont Experience X11 window manager
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include "WindowManager.hpp"
#include "WindowPlacementStore.hpp"
#include "RoundedShape.hpp"
#include <SzpontUI/App/Application.hpp>
#include <SzpontUI/Gfx/Artwork.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <X11/Xatom.h>
#include <X11/XKBlib.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <X11/extensions/sync.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <unistd.h>

namespace SzpontDesktop {
using SzpontUI::Rect;
using SzpontUI::Size;
using SzpontUI::Point;
using SzpontUI::Insets;
using SzpontUI::Symbol;
using SzpontUI::ui_px;

namespace {
constexpr struct { const char *name; WindowKind kind; } window_types[] = {
    {"_NET_WM_WINDOW_TYPE_NORMAL", WindowKind::Normal},
    {"_NET_WM_WINDOW_TYPE_DIALOG", WindowKind::Dialog},
    {"_NET_WM_WINDOW_TYPE_UTILITY", WindowKind::Utility},
    {"_NET_WM_WINDOW_TYPE_TOOLBAR", WindowKind::Utility},
    {"_NET_WM_WINDOW_TYPE_MENU", WindowKind::Utility},
    {"_NET_WM_WINDOW_TYPE_SPLASH", WindowKind::Passive},
    {"_NET_WM_WINDOW_TYPE_TOOLTIP", WindowKind::Passive},
    {"_NET_WM_WINDOW_TYPE_NOTIFICATION", WindowKind::Passive},
    {"_NET_WM_WINDOW_TYPE_POPUP_MENU", WindowKind::Passive},
    {"_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", WindowKind::Passive},
    {"_NET_WM_WINDOW_TYPE_COMBO", WindowKind::Passive},
    {"_NET_WM_WINDOW_TYPE_DND", WindowKind::Passive},
    {"_NET_WM_WINDOW_TYPE_DESKTOP", WindowKind::Desktop},
    {"_NET_WM_WINDOW_TYPE_DOCK", WindowKind::Dock}
};
constexpr struct { const char *name; unsigned mask; } window_actions[] = {
    {"_NET_WM_ACTION_MOVE", CanMove}, {"_NET_WM_ACTION_RESIZE", CanResize},
    {"_NET_WM_ACTION_MINIMIZE", CanMinimize}, {"_NET_WM_ACTION_CLOSE", CanClose},
    {"_NET_WM_ACTION_MAXIMIZE_HORZ", CanMaxX}, {"_NET_WM_ACTION_MAXIMIZE_VERT", CanMaxY},
    {"_NET_WM_ACTION_FULLSCREEN", CanFullscreen}, {"_NET_WM_ACTION_CHANGE_DESKTOP", CanChangeDesktop},
    {"_NET_WM_ACTION_ABOVE", CanLayer}, {"_NET_WM_ACTION_BELOW", CanLayer}
};

// Use absolute reference points, not half of a signed size delta: odd
// dimensions must round the same way on resize and on restore.
Point anchor(Size size, Insets margins, int gravity) {
    if (gravity == StaticGravity) return {margins.left, margins.top};
    return {(size.width + margins.horizontal()) * ((gravity - 1) % 3) / 2,
            (size.height + margins.vertical()) * ((gravity - 1) / 3) / 2};
}

Point reference(Rect geometry, Insets margins, int gravity) {
    return geometry.pos() + anchor(geometry.size(), margins, gravity);
}

void save_floating(ClientWindow &window) {
    if (window.fullscreen || window.placement != Placement::Floating) return;
    window.saved = window.geometry;
    window.saved_extents = window.extents;
}

// Signed outer edges; a zero row spans the full workarea height. Tiles
// constrain both axes without advertising either EWMH maximization flag.
Point tile_edges(Placement placement) {
    switch (placement) {
        case Placement::Left: return {-1, 0};
        case Placement::Right: return {1, 0};
        case Placement::TopLeft: return {-1, -1};
        case Placement::TopRight: return {1, -1};
        case Placement::BottomLeft: return {-1, 1};
        case Placement::BottomRight: return {1, 1};
        default: return {};
    }
}

Placement side_tile(int side, int row) {
    if (row < 0) return side < 0 ? Placement::TopLeft : Placement::TopRight;
    if (row > 0) return side < 0 ? Placement::BottomLeft : Placement::BottomRight;
    return side < 0 ? Placement::Left : Placement::Right;
}

Placement directional_placement(Placement current, KeySym key, const std::array<bool, 4> &held) {
    // An explicit diagonal wins over the previous tile, in either key order.
    const int column = int(held[XK_Right - XK_Left]) - int(held[0]);
    const int row = int(held[XK_Down - XK_Left]) - int(held[XK_Up - XK_Left]);
    if (column && row) return side_tile(column, row);
    const auto tile = tile_edges(current);
    if (key == XK_Left || key == XK_Right)
        return side_tile(key == XK_Left ? -1 : 1, tile.y);
    const int step = key == XK_Up ? -1 : 1;
    if (tile.x && tile.y != step) return side_tile(tile.x, tile.y + step);
    return step < 0 ? Placement::Maximized : Placement::Floating;
}

constexpr Placement corners[] = {Placement::TopLeft, Placement::TopRight, Placement::BottomLeft, Placement::BottomRight};

Placement drop_placement(Point pointer, Rect area) {
    // Negative distances include panel reservations outside the workarea.
    const int left = pointer.x - area.left(), right = area.right() - 1 - pointer.x;
    const int top = pointer.y - area.top(), bottom = area.bottom() - 1 - pointer.y;
    const int dx = std::min(left, right), dy = std::min(top, bottom);
    const bool side = dx <= ui_px(8), horizontal_edge = dy <= ui_px(5);
    const int column = left <= right ? -1 : 1;
    // Accept diagonal approaches as well as sliding along either edge.
    const int reach = side || horizontal_edge ? ui_px(48) : ui_px(16);
    if (dx < std::min(reach, area.width / 4) && dy < std::min(reach, area.height / 4))
        return side_tile(column, top <= bottom ? -1 : 1);
    if (side) return side_tile(column, 0);
    return horizontal_edge && top <= bottom ? Placement::Maximized : Placement::Floating;
}

bool shows_restore(Placement placement) {
    return placement == Placement::Maximized || tile_edges(placement).x != 0;
}

WindowAction placement_action(Placement placement) {
    switch (placement) {
        case Placement::Floating: return CanMove;
        case Placement::Horizontal: return CanMaxX;
        case Placement::Vertical: return CanMaxY;
        case Placement::Maximized: return CanMaximize;
        default: return CanTile;
    }
}

bool horizontal(Placement placement) {
    return placement == Placement::Horizontal || placement == Placement::Maximized;
}

bool vertical(Placement placement) {
    return placement == Placement::Vertical || placement == Placement::Maximized;
}

Placement maximized_axes(bool x, bool y) {
    if (x) return y ? Placement::Maximized : Placement::Horizontal;
    return y ? Placement::Vertical : Placement::Floating;
}

Placement supported_placement(Placement placement, unsigned capabilities) {
    if (horizontal(placement) || vertical(placement))
        return maximized_axes(horizontal(placement) && (capabilities & CanMaxX),
                              vertical(placement) && (capabilities & CanMaxY));
    if (tile_edges(placement).x && !(capabilities & CanTile)) return Placement::Floating;
    return placement;
}

unsigned geometry_mask(const ClientWindow &window, unsigned mask) {
    if (window.fullscreen) return 0;
    switch (window.placement) {
        case Placement::Floating: return mask & (CWX | CWY | CWWidth | CWHeight);
        case Placement::Horizontal: return mask & (CWY | CWHeight);
        case Placement::Vertical: return mask & (CWX | CWWidth);
        default: return 0;
    }
}

Rect clamp_frame(Rect bounds, Insets margins, Rect area, Placement placement) {
    const int max_x = std::max(area.x, area.right() - bounds.width - margins.horizontal());
    const int max_y = std::max(area.y, area.bottom() - bounds.height - margins.vertical());
    const auto tile = tile_edges(placement);
    bounds.x = tile.x > 0 ? max_x : std::clamp(bounds.x, area.x, max_x);
    bounds.y = tile.y > 0 ? max_y : std::clamp(bounds.y, area.y, max_y);
    return bounds;
}

// Align only after fitting size hints; a second fit can change the result
// when an aspect constraint couples a free axis to a maximized one.
Rect align_frame(const ClientWindow &window, Rect fitted, Point target, Insets margins, int gravity, Rect area) {
    const auto origin = target - anchor(fitted.size(), margins, gravity);
    const unsigned axes = geometry_mask(window, CWX | CWY);
    if (!axes) return fitted;
    if (axes & CWX) fitted.x = origin.x;
    if (axes & CWY) fitted.y = origin.y;
    return clamp_frame(fitted, margins, area, window.placement);
}

// X timestamps wrap every 2^32 milliseconds, even on LP64.
bool later(uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b) > 0; }

int redirect_error = 0;
int claim_error(Display *, XErrorEvent *event) { redirect_error = event->error_code; return 0; }

int window_error(Display *display, XErrorEvent *event) {
    // Clients can withdraw or exit between delivery of an event and our next request.
    if (event->error_code != BadWindow && event->error_code != BadDrawable &&
        event->error_code != BadMatch && event->error_code != BadAccess) {
        char message[128]{};
        XGetErrorText(display, event->error_code, message, sizeof(message));
        fprintf(stderr, "[szpontdesktop] X11: %s (%d)\n", message, event->request_code);
    }
    return 0;
}

unsigned long pixel(SzpontUI::Color color) { return color.to_argb() & 0xFFFFFF; }

bool modifiers_held(Display *display, Window root, unsigned required) {
    Window parent, child;
    int x, y, wx, wy;
    unsigned mask = 0;
    XQueryPointer(display, root, &parent, &child, &x, &y, &wx, &wy, &mask);
    return (mask & required) == required;
}

void put_surface(Display *display, int screen, Window window, GC gc, SzpontUI::BitmapSurface &buf) {
    if (buf.width() <= 0 || buf.height() <= 0) return;
    XImage *image = XCreateImage(display, DefaultVisual(display, screen), DefaultDepth(display, screen),
                                ZPixmap, 0, reinterpret_cast<char *>(buf.pixels()),
                                buf.width(), buf.height(), 32, buf.width() * 4);
    if (!image) return;
    XPutImage(display, window, gc, image, 0, 0, 0, 0, buf.width(), buf.height());
    image->data = nullptr;
    XDestroyImage(image);
}

// A bounded lattice of client pixels. Prefer visible decorations over an
// impossible minimum, and explicit bounds over a contradictory increment.
struct SizeGrid {
    int first, last, step;

    SizeGrid(int minimum, int maximum, int base, int increment, int available)
        : first(std::min(minimum, available)), last(std::min(maximum, available)), step(1) {
        if (base > last) return;
        int end = last - (last - base) % increment;
        if (end < first && minimum > available && end > 0) first = end;
        if (end < first) return;
        first = std::max(first, base);
        first = end - (end - first) / increment * increment;
        last = end;
        step = increment;
    }

    int floor(int value) const {
        return first + (std::clamp(value, first, last) - first) / step * step;
    }
};

Size fit_size(const NormalHints &h, Size wanted, Size available, bool tiled = false) {
    SizeGrid widths(h.minimum.width, h.maximum.width, h.base.width, h.increment.width, available.width);
    SizeGrid heights(h.minimum.height, h.maximum.height, h.base.height, h.increment.height, available.height);
    Size snapped{widths.floor(wanted.width), heights.floor(wanted.height)};
    if (h.min_aspect.is_empty()) return snapped;

    // First try the tile on the workarea's valid grid. Only exceed the
    // tile when no legal aspect/increment pair fits inside it.
    if (tiled) {
        widths.last = snapped.width;
        heights.last = snapped.height;
    }

    // ICCCM subtracts only an explicit base for aspect ratios. Search one
    // axis so even exact ratios on sparse, different grids can be satisfied.
    Size best = snapped;
    long long distance = -1;
    for (int y = heights.first; y <= heights.last; y += heights.step) {
        long long dy = y - h.aspect_base.height;
        if (dy <= 0) continue;
        long long low = h.aspect_base.width +
            (dy * h.min_aspect.width + h.min_aspect.height - 1) / h.min_aspect.height;
        long long high = h.aspect_base.width + dy * h.max_aspect.width / h.max_aspect.height;
        if (low > widths.last || high < widths.first) continue;
        int x = widths.floor(std::min<long long>(snapped.width, high));
        if (x < low) x = widths.floor(static_cast<int>(low) - 1) + widths.step;
        if (x > widths.last || x > high) continue;
        long long dw = x - snapped.width, dh = y - snapped.height;
        long long cost = dw * dw + dh * dh;
        if (distance < 0 || cost < distance) {
            best = {x, y};
            distance = cost;
            if (!cost) break;
        }
    }
    if (distance < 0 && tiled) return fit_size(h, wanted, available);
    return best; // No feasible aspect: keep bounds and grid.
}
}

WindowManager::WindowManager(Display *display, int screen, Window root)
    : display_(display), screen_(screen), root_(root),
      size_(DisplayWidth(display, screen), DisplayHeight(display, screen)),
      base_workarea_(0, 0, size_.width, size_.height), workarea_(base_workarea_) {
    areas_.fill(workarea_);
}

WindowManager::~WindowManager() {
    if (placement_timer_) SzpontUI::Application::instance()->cancel_timer(placement_timer_);
    for (const auto &launch : launches_) complete_launch(launch);
    on_windows_changed = nullptr;
    set_showing_desktop(false, false);
    finish_switcher();
    XUngrabKeyboard(display_, CurrentTime);
    XUngrabPointer(display_, CurrentTime);
    XUngrabKey(display_, AnyKey, AnyModifier, root_);
    XUngrabButton(display_, AnyButton, AnyModifier, root_);
    while (!clients_.empty()) remove(*clients_.back(), false);
    // Removing the last clients can enqueue a newer generation than the
    // logout timer saw. Drain its worker before releasing the store.
    if (placements_ && !placements_->finish())
        fputs("[szpontdesktop] Final window placement durability could not be confirmed.\n", stderr);
    for (const auto &[id, panel] : panels_)
        if (panel.hidden) XMapWindow(display_, id);
    if (check_window_) {
        for (const char *name : {"_NET_SUPPORTED", "_NET_SUPPORTING_WM_CHECK", "_NET_CLIENT_LIST",
                                 "_NET_CLIENT_LIST_STACKING",
                                 "_NET_ACTIVE_WINDOW", "_NET_WORKAREA", "_NET_NUMBER_OF_DESKTOPS",
                                 "_NET_CURRENT_DESKTOP", "_NET_DESKTOP_NAMES", "_NET_SHOWING_DESKTOP"}) {
            XDeleteProperty(display_, root_, atom(name));
        }
        XDestroyWindow(display_, check_window_);
    }
    if (gc_) XFreeGC(display_, gc_);
    XSync(display_, False);
}

Atom WindowManager::atom(const char *name) const {
    if (!name) return None;
    auto it = atom_cache_.find(name);
    if (it != atom_cache_.end()) return it->second;
    Atom a = XInternAtom(display_, name, False);
    atom_cache_.emplace(name, a);
    return a;
}

Shortcuts::Reply WindowManager::grab_shortcuts(const Shortcuts::Profile &profile, bool publish, bool best_effort) {
    using Shortcuts::Reply;
    unsigned alt = Mod1Mask, super = Mod4Mask, locks = LockMask | Mod2Mask;
    int first = 0, last = 0, group = 0;
    if (xkb_event_ >= 0) {
        constexpr unsigned extra = Mod1Mask | Mod2Mask | Mod3Mask | Mod4Mask | Mod5Mask;
        auto modifiers = [&](KeySym left, KeySym right) {
            return (XkbKeysymToModifiers(display_, left) | XkbKeysymToModifiers(display_, right)) & extra;
        };
        alt = modifiers(XK_Alt_L, XK_Alt_R);
        super = modifiers(XK_Super_L, XK_Super_R);
        locks = LockMask | ((XkbKeysymToModifiers(display_, XK_Num_Lock) |
                             XkbKeysymToModifiers(display_, XK_Scroll_Lock)) & extra & ~(alt | super));
        XkbStateRec state{};
        if (XkbGetState(display_, XkbUseCoreKbd, &state) == Success) group = state.group;
        XDisplayKeycodes(display_, &first, &last);
    }
    auto keycode = [&](KeySym key) -> unsigned {
        // Prefer the active group's base key; fall back to other levels or an
        // available Latin group when the current script has no matching key.
        for (int level = 0; level < 2; ++level)
            for (int code = first; code && code <= last; ++code)
                if (XkbKeycodeToKeysym(display_, code, group, level) == key) return code;
        return XKeysymToKeycode(display_, key);
    };
    constexpr size_t super_tap = std::size(Shortcuts::definitions);
    std::map<Grab, size_t> next;
    for (size_t i = 0; i < profile.keys.size(); ++i) {
        auto chord = Shortcuts::parse(profile.keys[i]);
        unsigned code = keycode(chord.key);
        if (!code || (chord.super && !super) || (chord.alt && !alt)) {
            if (best_effort) continue;
            return Reply::Busy;
        }
        unsigned base = (chord.ctrl ? ControlMask : 0) | (chord.shift ? ShiftMask : 0);
        unsigned a = chord.alt ? alt : 0, s = chord.super ? super : 0;
        for (unsigned am = a;; am = (am - 1) & a) {
            for (unsigned sm = s;; sm = (sm - 1) & s) {
                for (unsigned noise = locks;; noise = (noise - 1) & locks) {
                    auto [it, inserted] = next.emplace(Grab{code, base | am | sm | noise}, i);
                    if (!inserted && it->second != i && !best_effort) return Reply::Busy;
                    if (!noise) break;
                }
                if (!sm || !((sm - 1) & s)) break;
            }
            if (!am || !((am - 1) & a)) break;
        }
    }
    // A tap on either Super key still opens the menu. Its active grab also
    // delivers the entire chord, so dispatch must match the exact modifiers.
    for (auto key : {XK_Super_L, XK_Super_R}) {
        if (auto code = keycode(key))
            for (unsigned noise = locks;; noise = (noise - 1) & locks) {
                next.emplace(Grab{code, noise}, super_tap);
                if (!noise) break;
            }
    }

    // XGrabKey reports BadAccess asynchronously. Keep all previous grabs
    // until XSync confirms the additions and the account write succeeds.
    XSync(display_, False);
    redirect_error = 0;
    auto previous = XSetErrorHandler(claim_error);
    for (auto it = next.begin(); it != next.end();) {
        auto [code, mods] = it->first;
        if (!grabs_.count(it->first)) {
            XGrabKey(display_, code, mods, root_, False, GrabModeAsync, GrabModeAsync);
            if (best_effort) {
                XSync(display_, False);
                if (redirect_error) {
                    redirect_error = 0;
                    it = next.erase(it);
                    continue;
                }
            }
        }
        ++it;
    }
    XSync(display_, False);
    XSetErrorHandler(previous);
    Reply result = redirect_error ? Reply::Busy : publish ? Shortcuts::save(profile, false) : Reply::Saved;
    bool accepted = result == Reply::Saved || result == Reply::Unsynced;
    const auto &keep = accepted ? next : grabs_;
    for (const auto &[grab, index] : accepted ? grabs_ : next)
        if (!keep.count(grab)) XUngrabKey(display_, grab.first, grab.second, root_);
    XFlush(display_);
    if (!accepted) return result;
    if (switcher_.overlay) finish_switcher();
    grabs_.swap(next);
    shortcuts_ = profile;
    lock_mask_ = locks;
    // A remap may change the symbol sent on release of an already held key.
    super_pressed_ = super_alone_ = false;
    direction_held_.fill(false);
    std::fill_n(direction_key_release_, 4, CurrentTime);
    std::fill_n(workspace_key_release_, workspace_count, CurrentTime);
    desktop_key_release_ = layer_key_release_ = CurrentTime;

    return result;
}

bool WindowManager::initialize() {
    XSync(display_, False);
    redirect_error = 0;
    auto previous = XSetErrorHandler(claim_error);
    XSelectInput(display_, root_, SubstructureRedirectMask | SubstructureNotifyMask | StructureNotifyMask | PropertyChangeMask);
    XSync(display_, False);
    if (redirect_error) { XSetErrorHandler(previous); return false; }
    XSetErrorHandler(window_error);

    gc_ = XCreateGC(display_, root_, 0, nullptr);
    Cursor cursor = XCreateFontCursor(display_, XC_left_ptr);
    if (cursor) {
        XDefineCursor(display_, root_, cursor);
        XFreeCursor(display_, cursor);
    }
    int event_base = 0, error_base = 0;
    shape_ = XShapeQueryExtension(display_, &event_base, &error_base);
    int sync_error = 0;
    sync_ = XSyncQueryExtension(display_, &sync_event_base_, &sync_error);
    if (sync_) {
        int major = 0, minor = 0;
        sync_ = XSyncInitialize(display_, &major, &minor);
    }
    check_window_ = XCreateSimpleWindow(display_, root_, -1, -1, 1, 1, 0, 0, 0);
    // This unmapped root child bounds the managed stack below shell surfaces.
    XLowerWindow(display_, check_window_);
    Atom check = atom("_NET_SUPPORTING_WM_CHECK");
    for (auto window : {root_, check_window_}) {
        XChangeProperty(display_, window, check, XA_WINDOW, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(&check_window_), 1);
    }
    const char name[] = "Szpont Experience";
    XChangeProperty(display_, check_window_, atom("_NET_WM_NAME"), atom("UTF8_STRING"), 8,
                    PropModeReplace, reinterpret_cast<const unsigned char *>(name), sizeof(name) - 1);
    std::vector<Atom> supported;
    for (const char *item : {"_NET_SUPPORTED", "_NET_SUPPORTING_WM_CHECK", "_NET_CLIENT_LIST",
                             "_NET_CLIENT_LIST_STACKING", "_NET_RESTACK_WINDOW", "_NET_SHOWING_DESKTOP",
                             "_NET_WM_MOVERESIZE", "_NET_MOVERESIZE_WINDOW",
                             "_NET_REQUEST_FRAME_EXTENTS", "_NET_FRAME_EXTENTS",
                             "_NET_ACTIVE_WINDOW", "_NET_WORKAREA", "_NET_NUMBER_OF_DESKTOPS",
                             "_NET_DESKTOP_NAMES", "_NET_WM_DESKTOP",
                             "_NET_WM_STRUT_PARTIAL", "_NET_WM_STRUT",
                             "_NET_STARTUP_ID", "_NET_STARTUP_INFO_BEGIN", "_NET_STARTUP_INFO", "_NET_WM_PID",
                             "_NET_WM_USER_TIME", "_NET_WM_USER_TIME_WINDOW", "_NET_WM_STATE_DEMANDS_ATTENTION",
                              "_NET_CURRENT_DESKTOP", "_NET_WM_STATE", "_NET_WM_STATE_MAXIMIZED_VERT",
                              "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_HIDDEN",
                              "_NET_WM_STATE_FULLSCREEN", "_NET_WM_STATE_MODAL",
                              "_NET_WM_STATE_ABOVE", "_NET_WM_STATE_BELOW",
                              "_NET_WM_WINDOW_TYPE", "_NET_WM_ALLOWED_ACTIONS",
                              "_NET_WM_STATE_SKIP_TASKBAR", "_NET_WM_STATE_SKIP_PAGER",
                               "_NET_CLOSE_WINDOW", "_NET_WM_NAME", "_NET_WM_PING"}) {
        supported.push_back(atom(item));
    }
    if (sync_) {
        supported.push_back(atom("_NET_WM_SYNC_REQUEST"));
        supported.push_back(atom("_NET_WM_SYNC_REQUEST_COUNTER"));
    }
    for (auto type : window_types) supported.push_back(atom(type.name));
    for (auto action : window_actions) supported.push_back(atom(action.name));
    XChangeProperty(display_, root_, atom("_NET_SUPPORTED"), XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(supported.data()), supported.size());
    preferences_.load();
    workspace_ = preferences_.startup;
    const unsigned long desktops = workspace_count, current = workspace_;
    publish_workspace_names();
    XChangeProperty(display_, root_, atom("_NET_NUMBER_OF_DESKTOPS"), XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(&desktops), 1);
    XChangeProperty(display_, root_, atom("_NET_CURRENT_DESKTOP"), XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(&current), 1);
    publish_showing_desktop();

    int opcode, error, major = XkbMajorVersion, minor = XkbMinorVersion;
    if (!XkbQueryExtension(display_, &opcode, &xkb_event_, &error, &major, &minor)) xkb_event_ = -1;
    else XkbSelectEventDetails(display_, XkbUseCoreKbd, XkbStateNotify, XkbAllStateComponentsMask, XkbGroupStateMask);
    grab_shortcuts(Shortcuts::load(), false, true);
    for (unsigned int noise : {0, LockMask, Mod2Mask, LockMask | Mod2Mask}) {
        for (auto button : {Button1, Button3}) {
            XGrabButton(display_, button, Mod1Mask | noise, root_, False, ButtonPressMask,
                        GrabModeAsync, GrabModeAsync, None, None);
        }
    }
    XSelectInput(display_, check_window_, PropertyChangeMask);

    placements_ = std::make_unique<WindowPlacementStore>();
    if (auto *app = SzpontUI::Application::instance())
        placement_timer_ = app->set_interval(750, [this] {
            if (!placement_review_) placements_->flush();
        });

    Window root, parent, *children = nullptr;
    unsigned int count = 0;
    if (XQueryTree(display_, root_, &root, &parent, &children, &count)) {
        for (unsigned int i = 0; i < count; ++i) {
            XWindowAttributes attributes{};
            if (children[i] != check_window_ && XGetWindowAttributes(display_, children[i], &attributes) &&
                attributes.map_state == IsViewable) {
                if (attributes.override_redirect) watch_panel(children[i], attributes);
                else if (auto *window = manage(children[i])) map_client(*window);
            }
        }
    }
    if (children) XFree(children);
    refresh_properties();
    return true;
}

void WindowManager::update_layout(Size size, Rect workarea, const DesktopConfig &config) {
    if (size.is_empty() || size.width > UINT16_MAX || size.height > UINT16_MAX) return;
    const Rect screen{0, 0, size.width, size.height};
    const auto base = workarea.intersected(screen);
    finish_drag(true);
    finish_switcher();
    size_ = size;
    base_workarea_ = base.size().is_empty() ? screen : base;
    config_ = config;
    refresh_workareas(true);
}

Strut WindowManager::read_strut(Window id) const {
    Strut strut{};
    auto read = [&](const char *name, unsigned length) {
        Atom type = None;
        int format = 0;
        unsigned long count = 0, remaining = 0;
        unsigned char *data = nullptr;
        bool valid = XGetWindowProperty(display_, id, atom(name), 0, length, False, XA_CARDINAL,
                                        &type, &format, &count, &remaining, &data) == Success &&
                     type == XA_CARDINAL && format == 32 && count == length && !remaining && data;
        // Xlib expands format-32 elements to native longs on LP64.
        if (valid) std::copy_n(reinterpret_cast<unsigned long *>(data), length, strut.values.begin());
        if (data) XFree(data);
        return valid;
    };
    strut.partial = read("_NET_WM_STRUT_PARTIAL", 12);
    if (!strut.partial) read("_NET_WM_STRUT", 4);
    return strut;
}

void WindowManager::watch_panel(Window id, const XWindowAttributes &attributes) {
    if (attributes.c_class != InputOutput || (attributes.override_redirect && attributes.map_state != IsViewable)) return;
    // Override-redirect popups may share the shell's X connection. Keep its masks.
    XSelectInput(display_, id, attributes.your_event_mask | PropertyChangeMask);
    auto &panel = panels_[id];
    panel.unmanaged = attributes.override_redirect;
    // A redirected MapRequest has not mapped the dock yet. Let sync_panels
    // map it only if it belongs to the active desktop.
    panel.hidden = attributes.map_state == IsUnmapped;
    update_panel(id);
}

void WindowManager::update_panel(Window id) {
    auto &panel = panels_.at(id);
    panel.strut = read_strut(id);
    bool missing = false;
    if (!read_value(id, atom("_NET_WM_DESKTOP"), XA_CARDINAL, panel.desktop, &missing))
        panel.desktop = missing ? UINT32_MAX : workspace_count;
    sync_panels();
    refresh_workareas();
}

void WindowManager::sync_panels() {
    for (auto &[id, panel] : panels_) {
        // Override-redirect clients control their own mapping.
        if (panel.unmanaged) continue;
        bool hide = panel.desktop < workspace_count && panel.desktop != workspace_;
        if (hide == panel.hidden) continue;
        panel.hidden = hide;
        if (hide) {
            panel.pending_unmaps.push_back(NextRequest(display_));
            XUnmapWindow(display_, id);
        } else XMapWindow(display_, id);
    }
}

Rect WindowManager::area_for(const ClientWindow &window) const {
    return areas_[window.workspace.value_or(workspace_)];
}

void WindowManager::refresh_workareas(bool layout) {
    const auto previous = areas_;
    unsigned long area[workspace_count][4];
    for (unsigned i = 0; i < workspace_count; ++i) {
        const auto base = base_workarea_;
        int left = base.x, right = base.right(), top = base.y, bottom = base.bottom();
        auto reserve = [&](const Strut &s) {
            // Inclusive ranges and depths are root-relative, including the built-in panel.
            auto depth = [&](unsigned edge, int limit, int start, int end) {
                const auto &v = s.values;
                if (limit <= 0 || !v[edge] || v[edge] > unsigned(limit)) return 0;
                if (s.partial) {
                    const uint32_t a = v[4 + edge * 2], b = v[5 + edge * 2];
                    // After a mode shrink the dock may still report the old
                    // endpoint. Reserve the part intersecting the new screen.
                    if (a > b || a >= unsigned(end) || b < unsigned(start)) return 0;
                }
                return int(v[edge]);
            };
            // Reject an impossible depth before merging so it cannot cancel a valid dock.
            const int w = size_.width, h = size_.height;
            left = std::max(left, depth(0, base.right() - ui_px(120), base.y, base.bottom()));
            right = std::min(right, w - depth(1, w - base.x - ui_px(120), base.y, base.bottom()));
            top = std::max(top, depth(2, base.bottom() - ui_px(80), base.x, base.right()));
            bottom = std::min(bottom, h - depth(3, h - base.y - ui_px(80), base.x, base.right()));
        };
        for (const auto &[id, panel] : panels_)
            if (panel.desktop == UINT32_MAX || panel.desktop == i) reserve(panel.strut);
        for (const auto &client : clients_)
            if (!client->minimized && client->on_workspace(i)) reserve(client->strut);
        // Reject contradictory edges independently, leaving room for window controls.
        if (right - left < ui_px(120)) { left = base.x; right = base.right(); }
        if (bottom - top < ui_px(80)) { top = base.y; bottom = base.bottom(); }
        Rect workarea{left, top, right - left, bottom - top};
        areas_[i] = workarea;
        auto &rect = area[i];
        rect[0] = workarea.x;
        rect[1] = workarea.y;
        rect[2] = workarea.width;
        rect[3] = workarea.height;
    }
    const bool current_changed = workarea_ != areas_[workspace_];
    if (!layout && previous == areas_ && !current_changed) return;
    if (current_changed) finish_drag(true);
    workarea_ = areas_[workspace_];
    XChangeProperty(display_, root_, atom("_NET_WORKAREA"), XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(area), 4 * workspace_count);
    for (auto &entry : clients_) {
        refresh_actions(*entry);
        if (entry->owner) continue; // configure follows transients.
        const bool changed = entry->workspace ? previous[*entry->workspace] != area_for(*entry) : current_changed;
        if (layout || changed) refit_family(*entry, layout);
    }
    if (current_changed && switcher_.overlay) paint_switcher();
    XFlush(display_);
}

void WindowManager::refit_family(ClientWindow &root, bool layout) {
    // Visibility and fullscreen temporarily mask actions. Only the underlying
    // size capabilities determine which maximized axes can survive a refit.
    if (horizontal(root.placement) || vertical(root.placement)) {
        const auto placement = supported_placement(root.placement, capabilities(root));
        if (placement != root.placement) {
            root.placement = placement;
            publish_state(root);
            layout = true;
        }
    }
    // Always derive the fit from the saved floating rectangle. A temporary
    // reservation must not become the restore position after the dock exits.
    const auto bounds = restored_geometry(root);
    if (layout || (!root.fullscreen && !root.passive() && bounds != root.geometry))
        configure(root, bounds);
    else
        // A dialog can cross the new edge even when its owner did not move.
        reposition_transients(root, {});
}

ClientWindow *WindowManager::find(Window id) const {
    for (auto &entry : clients_)
        if (entry->client == id || entry->frame == id) return entry.get();
    return nullptr;
}

void WindowManager::read_normal_hints(ClientWindow &window) {
    auto &h = window.hints;
    h = {};
    XSizeHints raw{};
    long supplied = 0;
    if (!XGetWMNormalHints(display_, window.client, &raw, &supplied)) return;
    const long flags = raw.flags & supplied;
    h.positioned = flags & (USPosition | PPosition);
    h.user_sized = flags & USSize;
    if ((flags & PWinGravity) && raw.win_gravity >= NorthWestGravity && raw.win_gravity <= StaticGravity)
        h.gravity = raw.win_gravity;
    if (flags & PMinSize) h.minimum = {std::max(1, raw.min_width), std::max(1, raw.min_height)};
    if ((flags & PBaseSize) && raw.base_width >= 0 && raw.base_height >= 0) {
        h.base = h.aspect_base = {raw.base_width, raw.base_height};
        if (!(flags & PMinSize))
            h.minimum = {std::max(1, raw.base_width), std::max(1, raw.base_height)};
    } else if (flags & PMinSize) {
        h.base = {raw.min_width, raw.min_height};
    }
    if (flags & PMaxSize) {
        if (raw.max_width > 0) h.maximum.width = std::max(h.minimum.width, raw.max_width);
        if (raw.max_height > 0) h.maximum.height = std::max(h.minimum.height, raw.max_height);
    }
    if (flags & PResizeInc) {
        h.increment = {std::clamp(raw.width_inc, 1, 65536), std::clamp(raw.height_inc, 1, 65536)};
    }
    if ((flags & PAspect) && raw.min_aspect.x > 0 && raw.min_aspect.y > 0 &&
        raw.max_aspect.x > 0 && raw.max_aspect.y > 0 &&
        1LL * raw.min_aspect.x * raw.max_aspect.y <= 1LL * raw.max_aspect.x * raw.min_aspect.y) {
        h.min_aspect = {raw.min_aspect.x, raw.min_aspect.y};
        h.max_aspect = {raw.max_aspect.x, raw.max_aspect.y};
    }
}

void WindowManager::read_identity(ClientWindow &window) {
    XClassHint hint{};
    window.app_id.clear();
    if (XGetClassHint(display_, window.client, &hint)) {
        if (hint.res_class && *hint.res_class) {
            window.app_id = hint.res_class;
            // Never derive a persistent rule from a title or instance name.
            if (window.workspace_key.empty() && WindowPlacementStore::valid_rule_id(window.app_id))
                window.workspace_key = window.app_id;
        }
        else if (hint.res_name) window.app_id = hint.res_name;
        if (hint.res_name) XFree(hint.res_name);
        if (hint.res_class) XFree(hint.res_class);
    }
    Atom type = None;
    int format = 0;
    unsigned long count = 0, remaining = 0;
    unsigned char *data = nullptr;
    if (XGetWindowProperty(display_, window.client, atom("_NET_WM_NAME"), 0, 256, False, atom("UTF8_STRING"),
                           &type, &format, &count, &remaining, &data) == Success && format == 8 && data) {
        window.title.assign(reinterpret_cast<const char *>(data), count);
    } else {
        char *title = nullptr;
        if (XFetchName(display_, window.client, &title) && title) {
            window.title = title;
            XFree(title);
        }
    }
    if (data) XFree(data);
    if (window.title.empty()) window.title = window.app_id.empty() ? "Application" : window.app_id;
}

std::vector<Atom> WindowManager::read_atoms(Window client, Atom property) const {
    Atom type = None;
    int format = 0;
    unsigned long count = 0, remaining = 0;
    unsigned char *data = nullptr;
    std::vector<Atom> result;
    if (XGetWindowProperty(display_, client, property, 0, 256, False, XA_ATOM,
                           &type, &format, &count, &remaining, &data) == Success &&
        type == XA_ATOM && format == 32 && data) {
        auto *values = reinterpret_cast<Atom *>(data);
        result.assign(values, values + count);
    }
    if (data) XFree(data);
    return result;
}

Window WindowManager::watch_leader(Window id) const {
    if (!id || id == root_ || id == check_window_) return None;
    // A client leader can be an unmapped helper, outside the managed list.
    XWindowAttributes attrs{};
    if (!XGetWindowAttributes(display_, id, &attrs) || attrs.root != root_) return None;
    if (!(attrs.your_event_mask & StructureNotifyMask)) {
        XSelectInput(display_, id, attrs.your_event_mask | StructureNotifyMask);
        // Close the race between checking the XID and subscribing to destruction.
        if (!XGetWindowAttributes(display_, id, &attrs)) return None;
    }
    return id;
}

bool WindowManager::forget_leader(Window id) {
    bool changed = false;
    for (auto &entry : clients_) {
        if (entry->window_group == id) { entry->window_group = None; changed = true; }
        if (entry->client_leader == id) { entry->client_leader = None; changed = true; }
    }
    return changed;
}

bool WindowManager::read_window_relationship(ClientWindow &window, Atom property) {
    const auto old_owner = window.transient_for_id;
    const auto old_kind = window.kind;
    const auto old_group = window.window_group, old_leader = window.client_leader;
    const bool orphaned = window.orphaned;
    if (!property || property == XA_WM_TRANSIENT_FOR) {
        Window owner = None;
        if (!XGetTransientForHint(display_, window.client, &owner) || owner == window.client)
            owner = None;
        window.transient_for_id = owner;
        window.orphaned = false;
    }
    if (!property || property == XA_WM_HINTS) {
        window.window_group = None;
        if (auto *hints = XGetWMHints(display_, window.client)) {
            if (hints->flags & WindowGroupHint) window.window_group = watch_leader(hints->window_group);
            if (!property) window.minimized = (hints->flags & StateHint) && hints->initial_state == IconicState;
            XFree(hints);
        }
    }
    if (!property || property == atom("WM_CLIENT_LEADER")) {
        uint32_t leader = None;
        read_value(window.client, atom("WM_CLIENT_LEADER"), XA_WINDOW, leader);
        window.client_leader = watch_leader(leader);
    }
    if (!property || property == atom("_NET_WM_WINDOW_TYPE")) {
        window.kind = WindowKind::Normal;
        // EWMH orders types by preference, often with NORMAL as fallback.
        for (Atom type : read_atoms(window.client, atom("_NET_WM_WINDOW_TYPE"))) {
            auto match = std::find_if(std::begin(window_types), std::end(window_types),
                                      [&](auto item) { return atom(item.name) == type; });
            if (match == std::end(window_types)) continue;
            window.kind = match->kind;
            break;
        }
    }
    return old_owner != window.transient_for_id || old_kind != window.kind || orphaned != window.orphaned ||
           old_group != window.window_group || old_leader != window.client_leader;
}

void WindowManager::read_protocols(ClientWindow &window) {
    auto protocols = read_atoms(window.client, atom("WM_PROTOCOLS"));
    window.supports_delete = std::find(protocols.begin(), protocols.end(), atom("WM_DELETE_WINDOW")) != protocols.end();
    if (!window.supports_delete) window.close_watch = {};
    window.sync_supported = sync_ &&
        std::find(protocols.begin(), protocols.end(), atom("_NET_WM_SYNC_REQUEST")) != protocols.end();
    read_sync_counter(window);
}

static uint64_t sync_value(XSyncValue value) {
    return (uint64_t(XSyncValueHigh32(value)) << 32) | XSyncValueLow32(value);
}

void WindowManager::read_sync_counter(ClientWindow &window) {
    uint32_t id = 0;
    if (window.sync_supported) {
        Atom type = None;
        int format = 0;
        unsigned long count = 0, remaining = 0;
        unsigned char *data = nullptr;
        // The optional second counter is for extended frame timing. Use the
        // first (basic EWMH) counter and leave data.l[4] zero.
        if (XGetWindowProperty(display_, window.client, atom("_NET_WM_SYNC_REQUEST_COUNTER"),
                               0, 2, False, XA_CARDINAL, &type, &format, &count, &remaining, &data) == Success &&
            type == XA_CARDINAL && format == 32 && count && !remaining && data)
            id = *reinterpret_cast<unsigned long *>(data);
        if (data) XFree(data);
    }
    if (id == window.sync_counter) return;
    XSyncValue value{};
    if (id && (!XSyncQueryCounter(display_, id, &value) || XSyncValueIsNegative(value))) id = None;
    window.sync_counter = id;
    if (id) window.sync_serial = std::max(window.sync_serial, sync_value(value));
    if (drag_.window == &window) resume_resize(false);
}

void WindowManager::release_sync() {
    if (drag_.alarm) XSyncDestroyAlarm(display_, drag_.alarm);
    if (drag_.timer) SzpontUI::Application::instance()->cancel_timer(drag_.timer);
    drag_.alarm = None;
    drag_.timer = 0;
}

void WindowManager::resume_resize(bool failed) {
    release_sync();
    if (failed) drag_.window->sync_counter = None;
    if (drag_.pending) {
        const auto target = *drag_.pending;
        drag_.pending.reset();
        resize_drag(target);
    }
}

void WindowManager::request_sync(ClientWindow &window, bool final) {
    if (!window.sync_counter || window.sync_serial >= INT64_MAX) return;
    const uint64_t serial = ++window.sync_serial;
    if (!final) {
        auto *app = SzpontUI::Application::instance();
        if (!app) return;
        XSyncAlarmAttributes attributes{};
        attributes.trigger.counter = window.sync_counter;
        attributes.trigger.value_type = XSyncAbsolute;
        XSyncIntsToValue(&attributes.trigger.wait_value, uint32_t(serial), serial >> 32);
        attributes.trigger.test_type = XSyncPositiveComparison;
        attributes.events = True;
        // Zero delta makes this a one-shot alarm even if the counter jumps.
        drag_.alarm = XSyncCreateAlarm(display_, XSyncCACounter | XSyncCAValueType | XSyncCAValue |
                                       XSyncCATestType | XSyncCADelta | XSyncCAEvents, &attributes);
        if (!drag_.alarm) { window.sync_counter = None; return; }
        drag_.timer = app->set_timeout(250, [this] { resume_resize(true); });
    }
    XEvent request{};
    request.xclient = {ClientMessage, 0, True, display_, window.client, atom("WM_PROTOCOLS"), 32, {}};
    request.xclient.data.l[0] = atom("_NET_WM_SYNC_REQUEST");
    request.xclient.data.l[1] = drag_.time;
    request.xclient.data.l[2] = uint32_t(serial);
    request.xclient.data.l[3] = serial >> 32;
    if (!XSendEvent(display_, window.client, False, NoEventMask, &request)) {
        release_sync();
        window.sync_counter = None;
    }
}

void WindowManager::resize_drag(Rect target, bool final) {
    auto &window = *drag_.window;
    if (drag_.alarm) {
        drag_.pending = target;
        return;
    }
    if (target == window.geometry) return;
    if (target.size() != window.geometry.size()) request_sync(window, final);
    configure(window, target);
    save_floating(window);
}

unsigned WindowManager::capabilities(const ClientWindow &window) const {
    if (window.passive()) return 0;
    unsigned mask = CanMove;
    if (window.supports_delete) mask |= CanClose;
    const auto &h = window.hints;
    const auto area = area_for(window);
    const Size available{std::max(1, area.width - 2 * std::max(0, config_.border_width)),
                         std::max(1, area.height - 2 * std::max(0, config_.border_width) - ui_px(36))};
    const auto small = fit_size(h, h.minimum, available);
    const auto large = fit_size(h, available, available);
    if (small != large) mask |= CanResize;
    if (!window.application() || window.modal) return mask;
    mask |= CanChangeDesktop | CanLayer;
    if (window.on_taskbar() || window.in_switcher()) mask |= CanMinimize;
    if (window.kind == WindowKind::Normal) {
        // A temporary strut or smaller RandR mode can leave only one legal
        // grid point. Keep the tile anchored until the workarea grows again.
        if (!h.fixed() && !window.transient_for_id && !window.orphaned) mask |= CanTile;
        if (small.width != large.width) mask |= CanMaxX;
        if (small.height != large.height) mask |= CanMaxY;
        if (window.fullscreen || ((mask & CanMaximize) == CanMaximize && size_.width <= h.maximum.width &&
            size_.height <= h.maximum.height && size_.width >= h.minimum.width && size_.height >= h.minimum.height))
            mask |= CanFullscreen;
    }
    return mask;
}

void WindowManager::refresh_actions(ClientWindow &window) {
    unsigned mask = focus_target(&window) == &window ? capabilities(window) : 0;
    // A sparse increment/aspect grid can make a client effectively fixed
    // without equal min/max hints. Refits may retain its existing tile.
    if (!(mask & CanResize)) mask &= ~CanTile;
    if (window.minimized) mask &= CanClose | CanChangeDesktop | CanLayer;
    if (window.fullscreen) mask &= CanFullscreen | CanMinimize | CanClose | CanChangeDesktop | CanLayer;
    if (window.actions_published && mask == window.actions) return;
    window.actions_published = true;
    window.actions = mask;
    std::vector<Atom> actions;
    for (auto action : window_actions) if (window.allows(action.mask)) actions.push_back(atom(action.name));
    XChangeProperty(display_, window.client, atom("_NET_WM_ALLOWED_ACTIONS"), XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(actions.data()), actions.size());
    paint_frame(window);
}

void WindowManager::publish_workspace_names() {
    std::string names;
    for (const auto &name : preferences_.names) names += name + '\0';
    XChangeProperty(display_, root_, atom("_NET_DESKTOP_NAMES"), atom("UTF8_STRING"), 8, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(names.data()), names.size());
}

SzpontUI::ProfileSave WindowManager::save_workspaces(const Preferences::Names &names, unsigned startup) {
    auto result = preferences_.save(names, startup);
    if (result == SzpontUI::ProfileSave::Conflict) preferences_.load();
    if (result != SzpontUI::ProfileSave::Failed) publish_workspace_names();
    return result;
}

void WindowManager::publish_workspace(const ClientWindow &window) {
    const unsigned long index = window.desktop_property();
    XChangeProperty(display_, window.client, atom("_NET_WM_DESKTOP"), XA_CARDINAL, 32,
                    PropModeReplace, reinterpret_cast<const unsigned char *>(&index), 1);
}

bool WindowManager::attached_to_frame(const ClientWindow &window) const {
    // Query our own frame: the client's XID may already identify another window.
    Window root, parent, *children = nullptr;
    unsigned count = 0;
    const bool attached = XQueryTree(display_, window.frame, &root, &parent, &children, &count) &&
                          count && std::find(children, children + count, window.client) != children + count;
    if (children) XFree(children);
    return attached;
}

bool WindowManager::can_reveal(const ClientWindow &window) const {
    // Only an iconic client is expected to be unmapped inside its frame.
    XWindowAttributes attrs{};
    return attached_to_frame(window) && XGetWindowAttributes(display_, window.client, &attrs) &&
           (window.minimized || attrs.map_state != IsUnmapped);
}

void WindowManager::sync_visibility(const ClientWindow &window) {
    // Keep the client mapped inside its frame unless it is genuinely iconic.
    if (window.on_workspace(workspace_) && !desktop_.showing && !window.minimized)
        XMapWindow(display_, window.frame);
    else XUnmapWindow(display_, window.frame);
}

void WindowManager::release_focus() {
    if (focused_) {
        auto *previous = focused_;
        focused_ = nullptr;
        XGrabButton(display_, AnyButton, AnyModifier, previous->client, False, ButtonPressMask,
                    GrabModeSync, GrabModeAsync, None, None);
        paint_frame(*previous);
    }
    XSetInputFocus(display_, root_, RevertToPointerRoot, CurrentTime);
}

void WindowManager::switch_workspace(unsigned index) {
    if (index >= workspace_count || index == workspace_) return;
    // Pager requests need not carry an input timestamp. Even switching back
    // to an empty workspace must not renew a pending activation.
    last_action_ = server_time();
    for (auto &launch : launches_) launch.interactive = false;
    finish_drag(true);
    finish_switcher();
    release_focus();
    const bool reveal = desktop_.showing;
    if (reveal) {
        desktop_ = {};
        publish_showing_desktop();
    }
    const unsigned previous = workspace_;
    workspace_ = index;
    sync_panels();
    refresh_workareas();
    // Leave shared frames mapped across switches, except when exiting Show Desktop.
    for (auto it = stacking_.rbegin(); it != stacking_.rend(); ++it)
        if ((*it)->on_workspace(previous) && !(*it)->on_workspace(index)) sync_visibility(**it);
    for (auto *entry : stacking_)
        if (entry->on_workspace(index) && (reveal || !entry->on_workspace(previous))) sync_visibility(*entry);
    const unsigned long current = workspace_;
    XChangeProperty(display_, root_, atom("_NET_CURRENT_DESKTOP"), XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(&current), 1);
    focus_previous();
    XFlush(display_);
}

void WindowManager::forget_window(ClientWindow &window, std::optional<unsigned> keep) {
    for (unsigned i = 0; i < workspace_count; ++i) {
        if (keep == i) continue;
        auto &history = recent_[i];
        history.erase(std::remove(history.begin(), history.end(), &window), history.end());
    }
}

void WindowManager::assign_workspace(ClientWindow &window, std::optional<unsigned> destination) {
    if (window.workspace == destination) return;
    if (drag_.window == &window) finish_drag(true);
    if (destination) forget_window(window, destination);
    window.workspace = destination;
    publish_workspace(window);
    sync_visibility(window);
}

void WindowManager::move_family(ClientWindow &window, std::optional<unsigned> destination) {
    if (!window.allows(CanChangeDesktop) || (destination && *destination >= workspace_count) ||
        window.workspace == destination) return;
    finish_switcher();
    auto *root = family_root(&window);
    for (auto &entry : clients_)
        if (family_root(entry.get()) == root) assign_workspace(*entry, destination);
    refresh_workareas();
    refit_family(*root, false);
    sync_family(*root);
}

void WindowManager::refresh_relationships() {
    // A withdrawal followed by a map can reuse both the XID and the list slot.
    ++client_revision_;
    for (auto &entry : clients_) entry->owner = nullptr;
    for (auto &entry : clients_) {
        if (!entry->transient_for_id || entry->transient_for_id == root_) continue;
        auto *owner = find(entry->transient_for_id);
        // Attach in management order, rejecting only the edge closing a cycle.
        if (owner && owner->client == entry->transient_for_id && family_root(owner) != entry.get())
            entry->owner = owner;
    }
    // A toolkit may advertise both identifiers while other group members use
    // only one. Rebuild the equivalence classes so changing a hint can split
    // a group again. Direct transients follow their owner, not a second group.
    std::unordered_map<Window, Window> links;
    auto representative = [&](Window id) {
        while (links.count(id)) id = links.at(id);
        return id;
    };
    for (auto &entry : clients_) {
        if (entry->owner) continue;
        for (Window id : {entry->window_group, entry->client_leader}) {
            if (!id) continue;
            Window a = representative(entry->client), b = representative(id);
            if (a != b) links[a] = b;
        }
    }
    for (auto &entry : clients_) entry->group_id = representative(family_root(entry.get())->client);

    // Transient hints can arrive late, or before the owner is managed.
    for (auto &entry : clients_) {
        if (!entry->owner) continue;
        auto *root = family_root(entry.get());
        assign_workspace(*entry, root->workspace);
        if (entry->extents_published && (entry->fullscreen || entry->placement != Placement::Floating))
            place(*entry, Placement::Floating);
        if (entry->extents_published && entry->minimized != root->minimized) {
            entry->minimized = root->minimized;
            publish_state(*entry);
            map_frame(*entry, entry->minimized);
        }
        if (entry->layer != root->layer) {
            entry->layer = root->layer;
            publish_state(*entry);
        }
    }
    refresh_workareas();
    prune_switcher();
    cancel_blocked_operations();
}

void WindowManager::cancel_blocked_operations() {
    if (drag_.window && (focus_target(drag_.window) != drag_.window ||
        !(capabilities(*drag_.window) & (drag_.edges == Point{} ? CanMove : CanResize)))) finish_drag(true);
    // A newly opened modal owns the decision, even if it closes before the timeout.
    for (auto &entry : clients_)
        if (entry->close_watch.serial && (focus_target(entry.get()) != entry.get() || !(capabilities(*entry) & CanClose)))
            entry->close_watch = {};
}

ClientWindow *WindowManager::family_root(ClientWindow *window) const {
    while (window && window->owner) window = window->owner;
    return window;
}

ClientWindow *WindowManager::group_modal(ClientWindow *root, const std::vector<ClientWindow *> *live) const {
    // Resolve once per group, independent of the requesting sibling. A new
    // group dialog supersedes earlier ones; restacking cannot reverse this.
    ClientWindow *iconic = nullptr;
    for (auto it = clients_.rbegin(); it != clients_.rend(); ++it) {
        auto *entry = it->get();
        if (!entry->modal || entry->owner || entry->passive() || entry->group_id != root->group_id ||
            entry->orphaned || (entry->transient_for_id && entry->transient_for_id != root_)) continue;
        if (live && std::find(live->begin(), live->end(), entry) == live->end()) continue;
        if (!entry->minimized) return entry;
        if (!iconic) iconic = entry;
    }
    return iconic;
}

ClientWindow *WindowManager::active_target(ClientWindow *window, const std::vector<ClientWindow *> *live) const {
    if (!window) return nullptr;
    if (auto *dialog = group_modal(window, live)) window = dialog;
    const auto &stack = live ? *live : stacking_;
    // Prefer the topmost modal branch, even when siblings have been restacked.
    for (;;) {
        auto child = std::find_if(stack.rbegin(), stack.rend(), [&](auto *entry) {
            if (!entry->modal || entry->passive() || (entry->minimized && !window->minimized)) return false;
            for (auto *p = entry->owner; p; p = p->owner)
                if (p == window) return true;
            return false;
        });
        if (child == stack.rend()) break;
        window = *child;
    }
    return window;
}

ClientWindow *WindowManager::focus_target(ClientWindow *window, const std::vector<ClientWindow *> *live) const {
    auto *root = family_root(window);
    auto *modal = active_target(root, live);
    // An activation of a sibling must not bypass the current modal branch.
    // A control window belonging to that branch can still receive focus.
    for (auto *entry = window; entry; entry = entry->owner)
        if (entry == modal) return window;
    return modal;
}

static bool main_window(const ClientWindow &window) {
    return window.kind == WindowKind::Normal && !window.owner && !window.transient_for_id &&
           !window.orphaned && !window.modal;
}

bool WindowManager::can_set_workspace_rule(const ClientWindow &window) const {
    return main_window(window) && !window.workspace_key.empty() && window.allows(CanChangeDesktop);
}

std::optional<unsigned> WindowManager::workspace_rule(const ClientWindow &window) const {
    placements_->refresh_rules();
    return placements_->workspace_for(window.workspace_key);
}

void WindowManager::set_workspace_rule(const ClientWindow &window, bool remember) {
    if (!can_set_workspace_rule(window) || (remember && !window.workspace)) return;
    placements_->set_workspace(window.workspace_key, remember ? window.workspace : std::nullopt);
    if (!placement_review_) placements_->flush();
}

static bool placement_candidate(const ClientWindow &window) {
    return main_window(window) && WindowPlacementStore::valid_id(window.app_id);
}

bool WindowManager::bind_placement(ClientWindow &window, bool restore) {
    if (!placement_candidate(window)) {
        window.placement_slot = -1;
        return false;
    }
    if (window.placement_slot >= 0) return false;
    // Slots follow the lifetime of a managed window, never stacking or focus
    // order. Closing a sibling leaves a hole for the next main window.
    std::array<bool, WindowPlacementStore::slots> used{};
    for (const auto &entry : clients_)
        if (entry->placement_slot >= 0 && entry->app_id == window.app_id) used[entry->placement_slot] = true;
    auto free = std::find(used.begin(), used.end(), false);
    if (free == used.end()) return false;
    window.placement_slot = free - used.begin();
    if (!restore || window.hints.positioned || window.hints.user_sized || window.placement_edited ||
        window.fullscreen || drag_.window == &window || window.placement != Placement::Floating) return false;
    auto *row = placements_->find(window.app_id, window.placement_slot);
    if (!row) return false;

    const auto area = area_for(window);
    const auto margins = frame_extents(window);
    auto bounds = constrain(window, row->floating);
    // Preserve relative position in the available travel, keeping a window
    // at the right/bottom edge anchored there across resolution changes.
    auto project = [](int offset, int old_span, int new_span) {
        if (old_span <= 0 || new_span <= 0) return 0;
        return int((int64_t(std::clamp(offset, 0, old_span)) * new_span + old_span / 2) / old_span);
    };
    const auto &r = row->floating, &a = row->area;
    bounds.x = area.x + project(r.x - a.x, a.width - r.width - margins.horizontal(),
                               area.width - bounds.width - margins.horizontal());
    bounds.y = area.y + project(r.y - a.y, a.height - r.height - margins.vertical(),
                               area.height - bounds.height - margins.vertical());
    window.saved = clamp_frame(bounds, margins, area, Placement::Floating);
    window.saved_extents = margins;
    window.placement = supported_placement(row->placement, capabilities(window));
    return true;
}

void WindowManager::remember_placement(ClientWindow &window, bool closing) {
    if (window.fullscreen || drag_.window == &window) return;
    if (!closing) window.placement_edited = true;
    if (window.placement_slot < 0 || !placement_candidate(window)) return;
    // Merely viewing an existing profile on a smaller screen must not
    // permanently replace the original floating rectangle with its fit.
    if (closing && placements_->find(window.app_id, window.placement_slot)) return;
    placements_->remember({window.app_id, window.placement_slot, window.placement, window.saved, area_for(window)});
}

ClientWindow *WindowManager::manage(Window id) {
    if (id == root_ || id == check_window_) return nullptr;
    if (auto *existing = find(id)) return existing;
    XWindowAttributes attributes{};
    if (!XGetWindowAttributes(display_, id, &attributes) || attributes.override_redirect ||
        attributes.c_class != InputOutput) return nullptr;

    auto entry = std::make_unique<ClientWindow>();
    entry->client = id;
    uint32_t requested_workspace = 0;
    entry->workspace = workspace_;
    const bool client_desktop = read_value(id, atom("_NET_WM_DESKTOP"), XA_CARDINAL, requested_workspace) &&
                                (requested_workspace == UINT32_MAX || requested_workspace < workspace_count);
    if (client_desktop) {
        if (requested_workspace == UINT32_MAX) entry->workspace.reset();
        else entry->workspace = requested_workspace;
    }
    // Like the shell's override-redirect surfaces, desktop and dock windows
    // must never enter the application stack, focus history or switcher.
    XSelectInput(display_, id, attributes.your_event_mask | PropertyChangeMask | FocusChangeMask);
    read_window_relationship(*entry);
    if (entry->kind == WindowKind::Desktop || entry->kind == WindowKind::Dock) {
        if (entry->kind == WindowKind::Desktop) XLowerWindow(display_, id);
        watch_panel(id, attributes);
        return nullptr;
    }
    read_identity(*entry);
    const auto initial_states = read_atoms(id, atom("_NET_WM_STATE"));
    auto launch = main_window(*entry) ? match_launch(*entry) : launches_.end();
    if (launch != launches_.end()) {
        if (entry->workspace_key.empty() && WindowPlacementStore::valid_rule_id(launch->app))
            entry->workspace_key = launch->app;
        if (!client_desktop && launch->workspace < workspace_count) entry->workspace = launch->workspace;
    }
    // Resolve the destination before computing the frame and restoring geometry.
    if (main_window(*entry) && !client_desktop && (launch == launches_.end() || !launch->explicit_workspace) &&
        std::find(initial_states.begin(), initial_states.end(), atom("_NET_WM_STATE_MODAL")) == initial_states.end()) {
        auto target = workspace_rule(*entry);
        if (!target && launch != launches_.end() && WindowPlacementStore::valid_rule_id(launch->app)) {
            target = placements_->workspace_for(launch->app);
            if (target) entry->workspace_key = launch->app;
        }
        if (target) entry->workspace = target;
    }
    entry->strut = read_strut(id);
    read_protocols(*entry);
    read_normal_hints(*entry);
    const auto &theme = SzpontUI::current_theme();
    entry->requested_border = attributes.border_width;
    const auto margins = frame_extents(*entry);
    // Transients inherit their owner's desktop. Use its area even before
    // refresh_relationships links the newly created frame into the family.
    auto *owner = find(entry->transient_for_id);
    if (owner && owner->client == entry->transient_for_id) entry->workspace = owner->workspace;
    else owner = nullptr;
    const auto area = area_for(*entry);
    const int gravity = entry->hints.gravity;
    Rect requested{attributes.x, attributes.y, attributes.width, attributes.height};
    auto geometry = constrain(*entry, requested);
    auto origin = reference(requested, attributes.border_width, gravity) - anchor(geometry.size(), margins, gravity);
    const int frame_w = geometry.width + margins.horizontal();
    const int frame_h = geometry.height + margins.vertical();
    if (!entry->hints.positioned && (entry->kind == WindowKind::Dialog || entry->transient_for_id)) {
        auto center = owner ? reference(owner->geometry, owner->extents, CenterGravity)
                            : reference(area, {}, CenterGravity);
        origin = center - anchor(geometry.size(), margins, CenterGravity);
    } else if (!entry->hints.positioned && !attributes.x && !attributes.y) {
        int offset = ui_px(16) * (static_cast<int>(clients_.size()) % 6);
        origin = area.pos() + Point{offset, offset};
    }
    geometry = clamp_frame({origin, geometry.size()}, margins, area, entry->placement);
    entry->frame = XCreateSimpleWindow(display_, root_, geometry.x, geometry.y, frame_w, frame_h,
                                       0, 0, pixel(theme.surface()));
    Window pair[] = {check_window_, entry->frame};
    XRestackWindows(display_, pair, 2);
    XSelectInput(display_, entry->frame, ExposureMask | ButtonPressMask | ButtonReleaseMask |
                 PointerMotionMask | SubstructureRedirectMask | SubstructureNotifyMask);
    XGrabButton(display_, AnyButton, AnyModifier, id, False, ButtonPressMask,
                GrabModeSync, GrabModeAsync, None, None);
    XAddToSaveSet(display_, id);
    XSetWindowBorderWidth(display_, id, 0);
    XReparentWindow(display_, id, entry->frame, margins.left, margins.top);
    // A client lost before reparenting won't send DestroyNotify to the frame.
    Window root, parent, *children = nullptr;
    unsigned count = 0;
    const bool attached = XQueryTree(display_, id, &root, &parent, &children, &count) && parent == entry->frame;
    if (children) XFree(children);
    if (!attached) {
        XUngrabButton(display_, AnyButton, AnyModifier, id);
        XSelectInput(display_, id, NoEventMask);
        XRemoveFromSaveSet(display_, id);
        XDestroyWindow(display_, entry->frame);
        return nullptr;
    }
    auto *client = entry.get();
    if (launch != launches_.end()) {
        complete_launch(*launch);
        launches_.erase(launch);
    }
    clients_.push_back(std::move(entry));
    stacking_.push_back(client);
    client->geometry = geometry;
    client->extents = margins;
    save_floating(*client);
    refresh_relationships();
    publish_workspace(*client);
    if (client->owner) client->minimized = family_root(client)->minimized;
    else if (!client->application()) client->minimized = false;
    refresh_workareas();
    apply_state(*client, 1, initial_states, true);
    map_frame(*client, attributes.map_state != IsUnmapped);
    cancel_blocked_operations();
    return client;
}

int WindowManager::title_height(const ClientWindow &window) const {
    return window.fullscreen || window.passive() ? 0 : ui_px(36);
}

int WindowManager::border_thickness(const ClientWindow &window) const {
    return window.fullscreen || window.passive() ? 0 : std::max(0, config_.border_width);
}

Insets WindowManager::frame_extents(const ClientWindow &window) const {
    const int b = border_thickness(window);
    return {b + title_height(window), b, b, b};
}

void WindowManager::publish_extents(Window client, Insets margins) {
    const unsigned long values[] = {static_cast<unsigned long>(margins.left), static_cast<unsigned long>(margins.right),
                                    static_cast<unsigned long>(margins.top), static_cast<unsigned long>(margins.bottom)};
    XChangeProperty(display_, client, atom("_NET_FRAME_EXTENTS"), XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(values), 4);
}

Rect WindowManager::constrain(const ClientWindow &window, Rect geometry, Point edges) const {
    if (window.fullscreen) return {0, 0, size_.width, size_.height};
    const auto margins = frame_extents(window);
    const int extra_w = margins.horizontal();
    const int extra_h = margins.vertical();
    const auto area = area_for(window);
    Size available{std::max(1, area.width - extra_w), std::max(1, area.height - extra_h)};
    // Keep the opposite edge stationary even when the pointer leaves the work area.
    if (edges.x < 0) available.width = std::max(1, geometry.right() - area.x);
    if (edges.x > 0) available.width = std::max(1, area.right() - geometry.x - extra_w);
    if (edges.y < 0) available.height = std::max(1, geometry.bottom() - area.y);
    if (edges.y > 0) available.height = std::max(1, area.bottom() - geometry.y - extra_h);
    auto size = fit_size(window.hints, geometry.size(), available, tile_edges(window.placement).x != 0);
    if (edges.x < 0) geometry.x += geometry.width - size.width;
    if (edges.y < 0) geometry.y += geometry.height - size.height;
    geometry.width = size.width;
    geometry.height = size.height;
    return clamp_frame(geometry, margins, area, window.placement);
}

void WindowManager::configure(ClientWindow &window, Rect geometry, bool follow) {
    const auto old_center = reference(window.geometry, window.extents, CenterGravity);
    const auto margins = frame_extents(window);
    const auto previous = window.extents;
    const int border = margins.left;
    window.geometry = geometry;
    window.extents = margins;
    const int frame_w = geometry.width + margins.horizontal();
    const int frame_h = geometry.height + margins.vertical();
    XSetWindowBorderWidth(display_, window.frame, 0);
    XMoveResizeWindow(display_, window.frame, geometry.x, geometry.y, frame_w, frame_h);
    XMoveResizeWindow(display_, window.client, margins.left, margins.top, geometry.width, geometry.height);
    if (!window.extents_published || previous.left != margins.left || previous.top != margins.top ||
        previous.right != margins.right || previous.bottom != margins.bottom) {
        publish_extents(window.client, margins);
        window.extents_published = true;
    }
    if (shape_) {
        if (!window.fullscreen && !window.passive() && window.placement == Placement::Floating && config_.window_radius > 0) {
            int r = std::min({ui_px(config_.window_radius), frame_w / 2, frame_h / 2});
            apply_rounded_shape(display_, window.frame, frame_w, frame_h, r, true, true);
            int client_r = std::max(0, r - border);
            apply_rounded_shape(display_, window.client, geometry.width, geometry.height, client_r, false, true);
        } else {
            XShapeCombineMask(display_, window.frame, ShapeBounding, 0, 0, None, ShapeSet);
            XShapeCombineMask(display_, window.client, ShapeBounding, 0, 0, None, ShapeSet);
        }
    }
    notify_geometry(window);
    paint_frame(window);
    if (follow) reposition_transients(window, reference(geometry, margins, CenterGravity) - old_center);
}

void WindowManager::reposition_transients(ClientWindow &owner, Point delta) {
    // Move the unconstrained restore position. Clamping a dialog at a screen
    // edge must not permanently change its offset from the owner's center.
    std::vector<std::pair<ClientWindow *, Point>> pending{{&owner, delta}};
    while (!pending.empty()) {
        auto [parent, shift] = pending.back();
        pending.pop_back();
        for (auto &child : clients_) {
            if (child->owner != parent) continue;
            if (drag_.window == child.get()) finish_drag(true);
            child->saved = child->saved.translated(shift);
            const auto before = reference(child->geometry, child->extents, CenterGravity);
            configure(*child, restored_geometry(*child), false);
            pending.emplace_back(child.get(), reference(child->geometry, child->extents, CenterGravity) - before);
        }
    }
}

void WindowManager::move(ClientWindow &window, Point origin) {
    const auto before = window.geometry.pos();
    window.geometry = constrain(window, {origin, window.geometry.size()});
    save_floating(window);
    XMoveWindow(display_, window.frame, window.geometry.x, window.geometry.y);
    notify_geometry(window);
    reposition_transients(window, window.geometry.pos() - before);
}

void WindowManager::notify_geometry(const ClientWindow &window) {
    const auto &geometry = window.geometry;
    const auto client = reference(geometry, window.extents, StaticGravity);
    XEvent event{};
    event.xconfigure.type = ConfigureNotify;
    event.xconfigure.display = display_;
    event.xconfigure.event = event.xconfigure.window = window.client;
    event.xconfigure.x = client.x - window.requested_border;
    event.xconfigure.y = client.y - window.requested_border;
    event.xconfigure.border_width = window.requested_border;
    event.xconfigure.above = None;
    event.xconfigure.override_redirect = False;
    event.xconfigure.width = geometry.width;
    event.xconfigure.height = geometry.height;
    XSendEvent(display_, window.client, False, StructureNotifyMask, &event);
}

void WindowManager::paint_frame(ClientWindow &window) {
    const int width = window.geometry.width;
    const int height = window.geometry.height;
    const int bar = title_height(window);
    const int border = border_thickness(window);
    const int frame_w = width + 2 * border;
    const int frame_h = height + bar + 2 * border;
    if ((bar == 0 && border == 0) || frame_w <= 0 || frame_h <= 0 || !gc_) return;

    auto &theme = SzpontUI::current_theme();
    const bool active = &window == focused_;
    const SzpontUI::Color border_color = active ? theme.accent() : theme.surface_border();
    const SzpontUI::Color title_bg = active ? theme.surface() : theme.background();
    const int radius = (window.placement == Placement::Floating && config_.window_radius > 0)
        ? std::min({ui_px(config_.window_radius), frame_w / 2, frame_h / 2})
        : 0;

    if (bar > 0) {
        const int top_h = border + bar;
        SzpontUI::BitmapSurface buffer(frame_w, top_h);
        buffer.clear(border_color);
        SzpontUI::Painter painter(buffer);
        const int inner_r = std::max(0, radius - border);
        if (inner_r > 0) {
            painter.fill_rounded_rect({border, border, width, bar + inner_r}, inner_r, title_bg);
        } else {
            painter.fill_rect({border, border, width, bar}, title_bg);
        }
        painter.fill_rect({border, top_h - 1, width, 1}, theme.surface_border());

        int cell = ui_px(34), icon = ui_px(17), offset = (cell - icon) / 2;
        const Symbol controls[] = {
            Symbol::Close,
            shows_restore(window.placement) ? Symbol::Restore : Symbol::Maximize,
            Symbol::Minimize
        };
        const auto middle = shows_restore(window.placement) ? CanMove : CanMaximize;
        for (int i = 0; i < 3; ++i) {
            if (!window.allows(i == 0 ? CanClose : i == 1 ? middle : CanMinimize)) continue;
            int left = border + width - (i + 1) * cell;
            SzpontUI::draw_symbol(painter, controls[i], {left + offset, border + (bar - icon) / 2, icon, icon},
                                 i == 0 && active ? theme.danger() : theme.text_secondary());
        }
        painter.push_clip({border + ui_px(10), border, std::max(0, width - cell * 3 - ui_px(18)), bar});
        painter.draw_text({border + ui_px(12), border, std::max(0, width - cell * 3 - ui_px(18)), bar},
                          window.title, theme.default_font(),
                          active ? theme.text_primary() : theme.text_secondary());
        painter.pop_clip();
        put_surface(display_, screen_, window.frame, gc_, buffer);
    }

    if (border > 0) {
        XSetForeground(display_, gc_, pixel(border_color));
        const int side_y = border + bar;
        if (height > 0) {
            XFillRectangle(display_, window.frame, gc_, 0, side_y,
                           static_cast<unsigned int>(border), static_cast<unsigned int>(height));
            XFillRectangle(display_, window.frame, gc_, frame_w - border, side_y,
                           static_cast<unsigned int>(border), static_cast<unsigned int>(height));
        }
        const int bot_h = std::max(border, radius);
        XFillRectangle(display_, window.frame, gc_, 0, frame_h - bot_h,
                       static_cast<unsigned int>(frame_w), static_cast<unsigned int>(bot_h));
    }
}

void WindowManager::publish_state(const ClientWindow &window) {
    std::vector<Atom> states;
    if (window.minimized) states.push_back(atom("_NET_WM_STATE_HIDDEN"));
    if (vertical(window.placement)) states.push_back(atom("_NET_WM_STATE_MAXIMIZED_VERT"));
    if (horizontal(window.placement)) states.push_back(atom("_NET_WM_STATE_MAXIMIZED_HORZ"));
    if (window.fullscreen) states.push_back(atom("_NET_WM_STATE_FULLSCREEN"));
    if (window.layer == WindowLayer::Upper) states.push_back(atom("_NET_WM_STATE_ABOVE"));
    if (window.layer == WindowLayer::Lower) states.push_back(atom("_NET_WM_STATE_BELOW"));
    if (window.modal) states.push_back(atom("_NET_WM_STATE_MODAL"));
    if (window.skip_taskbar) states.push_back(atom("_NET_WM_STATE_SKIP_TASKBAR"));
    if (window.skip_pager) states.push_back(atom("_NET_WM_STATE_SKIP_PAGER"));
    if (window.attention) states.push_back(atom("_NET_WM_STATE_DEMANDS_ATTENTION"));
    XChangeProperty(display_, window.client, atom("_NET_WM_STATE"), XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(states.data()), states.size());
    Atom state = atom("WM_STATE");
    const unsigned long data[] = {static_cast<unsigned long>(window.minimized ? IconicState : NormalState), None};
    XChangeProperty(display_, window.client, state, state, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(data), 2);
}

WindowLayer WindowManager::effective_layer(ClientWindow *root) const {
    // Fullscreen is a temporary promotion, never a change to the EWMH preference.
    if (focused_ && family_root(focused_) == root) {
        for (auto *entry = focused_; entry; entry = entry->owner)
            if (entry->fullscreen) return WindowLayer::ActiveFullscreen;
    }
    auto layer = root->layer;
    if (root->modal && group_modal(root) == root) {
        for (const auto &entry : clients_)
            if (!entry->owner && entry->group_id == root->group_id) layer = std::max(layer, entry->layer);
    }
    return layer;
}

void WindowManager::set_family_layer(ClientWindow *root, WindowLayer layer) {
    for (auto &entry : clients_) {
        if (family_root(entry.get()) != root || entry->layer == layer) continue;
        entry->layer = layer;
        publish_state(*entry);
    }
}

bool WindowManager::read_stack(bool enforce_layers) {
    Window root, parent, *children = nullptr;
    unsigned count = 0;
    if (!XQueryTree(display_, root_, &root, &parent, &children, &count)) return false;
    std::unordered_map<Window, ClientWindow *> frames;
    for (const auto &entry : clients_) frames.emplace(entry->frame, entry.get());
    stacking_.clear();
    bool past_ceiling = false, escaped = false;
    for (unsigned i = 0; i < count; ++i) {
        if (children[i] == check_window_) past_ceiling = true;
        auto it = frames.find(children[i]);
        if (it == frames.end()) continue;
        stacking_.push_back(it->second);
        if (past_ceiling) escaped = true;
    }
    if (children) XFree(children);
    if (enforce_layers) {
        // Keep the server's order within each layer, including iconic families.
        auto lower = [&](auto *a, auto *b) {
            return effective_layer(family_root(a)) < effective_layer(family_root(b));
        };
        auto ordered = stacking_;
        std::stable_sort(ordered.begin(), ordered.end(), lower);
        // Lift only the blocking branch past its last sibling. Unrelated
        // applications above the group retain their position and focus.
        for (const auto &entry : clients_) {
            auto *dialog = entry.get();
            if (!dialog->modal || dialog->owner || group_modal(dialog) != dialog) continue;
            auto top = std::find_if(ordered.rbegin(), ordered.rend(), [&](auto *item) {
                return item->group_id == dialog->group_id;
            });
            if (top != ordered.rend())
                std::stable_partition(ordered.begin(), top.base(), [&](auto *item) { return family_root(item) != dialog; });
        }
        if (escaped || ordered != stacking_) {
            std::vector<Window> ids{check_window_};
            for (auto it = ordered.rbegin(); it != ordered.rend(); ++it) ids.push_back((*it)->frame);
            XRestackWindows(display_, ids.data(), ids.size());
            return read_stack(); // Publish only the order confirmed by the server.
        }
    }
    return true;
}

void WindowManager::refresh_properties() {
    const bool have_stack = read_stack(true);
    std::vector<Window> ids;
    for (const auto &client : clients_) {
        refresh_actions(*client);
        ids.push_back(client->client);
    }
    XChangeProperty(display_, root_, atom("_NET_CLIENT_LIST"), XA_WINDOW, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(ids.data()), ids.size());
    if (have_stack) {
        ids.clear();
        for (auto *entry : stacking_) ids.push_back(entry->client);
        XChangeProperty(display_, root_, atom("_NET_CLIENT_LIST_STACKING"), XA_WINDOW, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(ids.data()), ids.size());
    }
    Window active = focused_ ? focused_->client : None;
    XChangeProperty(display_, root_, atom("_NET_ACTIVE_WINDOW"), XA_WINDOW, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(&active), 1);
    if (switcher_.overlay) paint_switcher();
    if (on_windows_changed) on_windows_changed();
}

void WindowManager::apply_state(ClientWindow &window, long action, const std::vector<Atom> &states, bool initial) {
    if (action < 0 || action > 2) return;
    auto requested = [&](const char *name) {
        return std::find(states.begin(), states.end(), atom(name)) != states.end();
    };
    auto update = [action](bool current, bool selected) {
        return !selected ? current : action == 2 ? !current : action == 1;
    };
    // Evaluate both atoms against the same pre-drag state, including duplicate toggles.
    const bool taskbar = update(window.skip_taskbar, requested("_NET_WM_STATE_SKIP_TASKBAR"));
    const bool pager = update(window.skip_pager, requested("_NET_WM_STATE_SKIP_PAGER"));
    const bool visibility_changed = taskbar != window.skip_taskbar || pager != window.skip_pager;
    window.skip_taskbar = taskbar;
    window.skip_pager = pager;
    const bool modal = update(window.modal, requested("_NET_WM_STATE_MODAL"));
    const bool modal_changed = modal != window.modal;
    window.modal = modal;
    const unsigned allowed = initial ? capabilities(window) : window.actions & capabilities(window);
    const bool horz = (allowed & CanMaxX) && requested("_NET_WM_STATE_MAXIMIZED_HORZ");
    const bool vert = (allowed & CanMaxY) && requested("_NET_WM_STATE_MAXIMIZED_VERT");
    if (initial || modal_changed) {
        bind_placement(window, initial);
        // Explicit EWMH axes supersede the profile, but keep its restore rectangle.
        if (initial && (horz || vert)) window.placement = Placement::Floating;
    }
    const bool full = (allowed & CanFullscreen) && requested("_NET_WM_STATE_FULLSCREEN");
    if ((horz || vert || full) && drag_.window == &window) finish_drag(true);
    auto placement = window.placement;
    const bool x = update(horizontal(placement), horz);
    const bool y = update(vertical(placement), vert);
    if (x != horizontal(placement) || y != vertical(placement)) {
        placement = maximized_axes(x, y);
    }
    const bool fullscreen = update(window.fullscreen, full);
    const bool above = (allowed & CanLayer) && requested("_NET_WM_STATE_ABOVE");
    const bool below = (allowed & CanLayer) && requested("_NET_WM_STATE_BELOW");
    auto layer = window.layer;
    // Evaluate duplicate atoms once. If both would be enabled, ABOVE wins.
    if (above && update(layer == WindowLayer::Upper, true)) layer = WindowLayer::Upper;
    else if (below && update(layer == WindowLayer::Lower, true)) layer = WindowLayer::Lower;
    else if ((above && layer == WindowLayer::Upper) || (below && layer == WindowLayer::Lower))
        layer = WindowLayer::Normal;
    const bool layer_changed = layer != window.layer;
    const bool attention = update(window.attention, requested("_NET_WM_STATE_DEMANDS_ATTENTION")) &&
                           focused_ != &window;
    const bool layout_changed = placement != window.placement || fullscreen != window.fullscreen;
    if (!initial && !layout_changed && !modal_changed && !visibility_changed && !layer_changed && attention == window.attention) return;
    if (visibility_changed || modal_changed) prune_switcher();
    window.attention = attention;
    if (layer_changed) set_family_layer(family_root(&window), layer);
    if (initial || layout_changed || modal_changed) place(window, placement, fullscreen);
    else if (!layer_changed) publish_state(window);
    if (initial) return;
    if (modal_changed) {
        ++client_revision_;
        cancel_blocked_operations();
        sync_family(window);
    } else {
        if ((layout_changed || layer_changed) && focused_ && family_root(focused_) == family_root(&window))
            raise_family(focused_);
        refresh_properties();
    }
}

void WindowManager::request_placement(ClientWindow &window, Placement placement) {
    if (window.fullscreen) {
        // Exit the overlay first, retaining the underlying tile and its
        // floating restore rectangle, just like _NET_WM_STATE_FULLSCREEN.
        if (placement == Placement::Floating && window.allows(CanFullscreen))
            place(window, window.placement);
        return;
    }
    if (window.allows(placement_action(placement))) place(window, placement);
}

void WindowManager::place(ClientWindow &window, Placement placement, bool fullscreen) {
    const auto mask = capabilities(window);
    fullscreen = fullscreen && (mask & CanFullscreen);
    const bool leaving_fullscreen = window.fullscreen && !fullscreen;
    if (drag_.window == &window) finish_drag(true);
    const auto previous = window.placement;
    window.placement = supported_placement(placement, mask);
    window.fullscreen = fullscreen;
    refresh_actions(window);
    configure(window, restored_geometry(window));
    publish_state(window);
    if (previous != window.placement) remember_placement(window);
    if (leaving_fullscreen) refresh_properties();
}

Rect WindowManager::restored_geometry(const ClientWindow &window) const {
    auto bounds = placement_geometry(window, window.saved);
    const int gravity = window.hints.gravity;
    const auto target = reference(window.saved, window.saved_extents, gravity);
    return align_frame(window, bounds, target, frame_extents(window), gravity, area_for(window));
}

Rect WindowManager::placement_geometry(const ClientWindow &window, Rect geometry) const {
    const auto area = area_for(window);
    const auto placement = window.placement;
    const auto tile = tile_edges(placement);
    const auto margins = frame_extents(window);
    // Split the outer frame first. Right and bottom get the odd pixels.
    if (horizontal(placement) || tile.x) {
        geometry.x = area.x;
        const int width = tile.x < 0 ? area.width / 2 : tile.x > 0 ? area.width - area.width / 2 : area.width;
        geometry.width = std::max(1, width - margins.horizontal());
    }
    if (vertical(placement) || tile.x) {
        geometry.y = area.y;
        const int height = tile.y < 0 ? area.height / 2 : tile.y > 0 ? area.height - area.height / 2 : area.height;
        geometry.height = std::max(1, height - margins.vertical());
    }
    return constrain(window, geometry);
}

std::vector<ClientWindow *> WindowManager::family_order(ClientWindow *window) const {
    // Parent before children, with the selected branch raised last at each level.
    std::vector<ClientWindow *> order;
    std::vector<ClientWindow *> path;
    for (auto *p = window; p; p = p->owner) path.push_back(p);
    std::vector<ClientWindow *> pending{path.back()};
    while (!pending.empty()) {
        auto *parent = pending.back();
        pending.pop_back();
        order.push_back(parent);
        ClientWindow *preferred = nullptr;
        if (!path.empty() && parent == path.back()) {
            path.pop_back();
            if (!path.empty()) preferred = path.back();
        }
        if (preferred) pending.push_back(preferred);
        for (auto it = stacking_.rbegin(); it != stacking_.rend(); ++it)
            if ((*it)->owner == parent && *it != preferred) pending.push_back(*it);
    }
    return order;
}

void WindowManager::raise_family(ClientWindow *window) {
    window = focus_target(window);
    auto *root = family_root(window);
    const auto layer = effective_layer(root);
    Window ceiling = check_window_;
    for (auto *entry : stacking_) {
        if (effective_layer(family_root(entry)) > layer) {
            ceiling = entry->frame;
            break;
        }
    }
    const auto order = family_order(window);
    std::vector<Window> ids{ceiling};
    for (auto it = order.rbegin(); it != order.rend(); ++it) ids.push_back((*it)->frame);
    XRestackWindows(display_, ids.data(), ids.size());
}

void WindowManager::restack(ClientWindow &window, Window sibling, long mode) {
    if (desktop_.showing) return;
    if (mode != Above && mode != Below && mode != TopIf && mode != BottomIf && mode != Opposite)
        return;
    auto *other = sibling ? find(sibling) : nullptr;
    if ((sibling && !other) || other == &window) return;

    auto *root = family_root(&window);
    auto *other_root = family_root(other);
    if (other_root == root && active_target(root) != root) return;
    // When placing next to another family, don't split its transient chain.
    // Conditional modes must instead test the exact requested sibling: let X
    // evaluate visibility, shapes and overlap after any geometry changes.
    if (other && other_root != root && (mode == Above || mode == Below)) {
        for (auto *entry : stacking_) {
            if (family_root(entry) != other_root) continue;
            other = entry;
            if (mode == Below) break;
        }
    }
    XWindowChanges changes{};
    changes.stack_mode = static_cast<int>(mode);
    changes.sibling = other ? other->frame : None;
    if (!other && mode == Above) {
        changes.sibling = check_window_;
        changes.stack_mode = Below;
    }
    XConfigureWindow(display_, window.frame, CWStackMode | (changes.sibling ? CWSibling : 0), &changes);

    // Keep the requested frame at its server-selected position. Rebuild only
    // its family around it, preserving sibling order and enforcing ownership.
    if (other_root == root && !read_stack()) return;
    align_family(window);
    refresh_properties();
}

void WindowManager::align_family(ClientWindow &window) {
    auto *root = family_root(&window);
    auto *target = active_target(root);
    auto order = family_order(family_root(target) == root ? target : root);
    auto anchor = std::find(order.begin(), order.end(), &window);
    if (anchor != order.end()) {
        XWindowChanges changes{};
        changes.stack_mode = Below;
        for (auto it = anchor; it != order.begin(); --it) {
            changes.sibling = (*it)->frame;
            XConfigureWindow(display_, (*(it - 1))->frame, CWStackMode | CWSibling, &changes);
        }
        changes.stack_mode = Above;
        for (auto it = anchor + 1; it != order.end(); ++it) {
            changes.sibling = (*(it - 1))->frame;
            XConfigureWindow(display_, (*it)->frame, CWStackMode | CWSibling, &changes);
        }
    }
}

uint32_t WindowManager::server_time() {
    // Only consume our own round trip, leaving close-watch clocks in the queue.
    Atom clock = atom("_SZPONT_FOCUS_CLOCK");
    struct ClockRequest { Window window; Atom atom; unsigned long serial; };
    ClockRequest request{check_window_, clock, NextRequest(display_)};
    XChangeProperty(display_, check_window_, clock, XA_INTEGER, 8, PropModeReplace, nullptr, 0);
    XEvent event{};
    XIfEvent(display_, &event, [](Display *, XEvent *e, XPointer arg) -> Bool {
        const auto &r = *reinterpret_cast<ClockRequest *>(arg);
        return e->type == PropertyNotify && !e->xproperty.send_event && e->xproperty.window == r.window &&
               e->xproperty.atom == r.atom && e->xproperty.serial == r.serial;
    }, reinterpret_cast<XPointer>(&request));
    return event.xproperty.time;
}

bool WindowManager::read_value(Window id, Atom property, Atom type, uint32_t &value, bool *missing) const {
    Atom actual = None;
    int format = 0;
    unsigned long count = 0, remaining = 0;
    unsigned char *data = nullptr;
    const int status = XGetWindowProperty(display_, id, property, 0, 1, False, type, &actual, &format,
                                          &count, &remaining, &data);
    if (missing) *missing = status == Success && actual == None;
    bool ok = status == Success && actual == type && format == 32 && count == 1 && !remaining && data;
    if (ok) value = *reinterpret_cast<unsigned long *>(data);
    if (data) XFree(data);
    return ok;
}

bool WindowManager::user_time(Window client, uint32_t &time) const {
    uint32_t helper = None;
    Atom property = atom("_NET_WM_USER_TIME");
    if (read_value(client, atom("_NET_WM_USER_TIME_WINDOW"), XA_WINDOW, helper) && helper &&
        read_value(helper, property, XA_CARDINAL, time)) return true;
    return read_value(client, property, XA_CARDINAL, time);
}

SzpontUI::X11Startup WindowManager::startup_context(bool interactive) {
    SzpontUI::X11Startup startup;
    startup.display = display_;
    startup.sender = check_window_;
    startup.desktop = workspace_;
    startup.interactive = interactive;
    if (interactive) last_action_ = startup.time = server_time();
    return startup;
}

void WindowManager::complete_launch(const Launch &launch) {
    SzpontUI::X11Startup startup;
    startup.display = display_;
    startup.sender = check_window_;
    startup.id = launch.id;
    startup.complete();
}

void WindowManager::expire_launches(int exited_pid) {
    auto now = std::chrono::steady_clock::now();
    for (auto it = fragments_.begin(); it != fragments_.end();) {
        if (now >= it->second.deadline) it = fragments_.erase(it);
        else ++it;
    }
    launches_.erase(std::remove_if(launches_.begin(), launches_.end(), [&](const Launch &launch) {
        if (now < launch.deadline && !(launch.child && exited_pid && exited_pid == launch.pid)) return false;
        complete_launch(launch);
        return true;
    }), launches_.end());
}

void WindowManager::register_launch(Launch launch) {
    expire_launches();
    if (launches_.size() >= 128) {
        complete_launch(launches_.front());
        launches_.erase(launches_.begin());
    }
    // Placement outlives the much shorter activation privilege.
    launch.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    if (launch.interactive && launch.time) {
        if (!last_action_ || later(launch.time, last_action_)) last_action_ = launch.time;
        for (auto &other : launches_)
            if (other.time == launch.time) other.interactive = false;
    }
    launches_.push_back(std::move(launch));
}

void WindowManager::expect_launch(const SzpontUI::X11Startup &startup, int pid, const std::string &app) {
    register_launch({startup.id, startup.wm_class, app, pid, startup.desktop, startup.time,
                     true, startup.interactive, startup.desktop != workspace_, {}});
}

static bool startup_number(const std::string &text, uint32_t &value) {
    if (text.empty()) return false;
    uint64_t n = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        n = n * 10 + c - '0';
        if (n > UINT32_MAX) return false;
    }
    value = n;
    return true;
}

void WindowManager::startup_message(const XClientMessageEvent &message) {
    // Our own sequences are registered synchronously after exec succeeds.
    if (!message.window || message.window == check_window_ || message.format != 8) return;
    expire_launches();
    if (message.message_type == atom("_NET_STARTUP_INFO_BEGIN")) {
        if (fragments_.size() >= 64 && !fragments_.count(message.window)) return;
        fragments_[message.window] = {{}, std::chrono::steady_clock::now() + std::chrono::seconds(2)};
    }
    auto part = fragments_.find(message.window);
    if (part == fragments_.end()) return;
    auto length = strnlen(message.data.b, sizeof(message.data.b));
    auto &bytes = part->second.bytes;
    if (bytes.size() + length > 4096) { fragments_.erase(part); return; }
    bytes.append(message.data.b, length);
    if (length == sizeof(message.data.b)) return;
    std::string text = std::move(bytes);
    fragments_.erase(part);

    auto colon = text.find(':');
    auto verb = text.substr(0, colon);
    if (colon == std::string::npos || (verb != "new" && verb != "change" && verb != "remove")) return;
    std::unordered_map<std::string, std::string> fields;
    for (size_t i = colon + 1; i < text.size();) {
        if (text[i] == ' ') { ++i; continue; }
        auto eq = text.find_first_of("= ", i);
        if (eq == std::string::npos || text[eq] != '=' || eq == i) return;
        auto key = text.substr(i, eq - i);
        if (fields.count(key)) return;
        auto &value = fields[key];
        bool quoted = false;
        for (i = eq + 1; i < text.size(); ++i) {
            if (text[i] == ' ' && !quoted) break;
            if (text[i] == '"') { quoted = !quoted; continue; }
            if (text[i] == '\\' && ++i == text.size()) return;
            value += text[i];
        }
        if (quoted) return;
    }
    auto id = fields["ID"];
    if (id.empty() || id.size() > 1024) return;
    auto it = std::find_if(launches_.begin(), launches_.end(), [&](const Launch &l) { return l.id == id; });
    if (verb == "remove") {
        if (it != launches_.end()) launches_.erase(it);
        return;
    }
    if ((verb == "new") != (it == launches_.end()) || (it != launches_.end() && it->child)) return;
    Launch launch;
    if (it != launches_.end()) launch = *it;
    else {
        launch.id = id;
        launch.workspace = workspace_;
        auto pos = id.rfind("_TIME");
        if (pos != std::string::npos) startup_number(id.substr(pos + 5), launch.time);
        if (fields.count("TIMESTAMP") && !startup_number(fields["TIMESTAMP"], launch.time)) return;
        launch.interactive = launch.time && server_time() - launch.time <= 10000;
    }
    uint32_t n;
    if (fields.count("SCREEN") && (!startup_number(fields["SCREEN"], n) || n != unsigned(screen_))) return;
    if (fields.count("DESKTOP")) {
        if (!startup_number(fields["DESKTOP"], n) || n >= workspace_count) return;
        launch.workspace = n;
        launch.explicit_workspace = true;
    }
    if (fields.count("PID")) {
        if (!startup_number(fields["PID"], n) || !n || n > INT32_MAX) return;
        launch.pid = n;
    }
    if (fields.count("WMCLASS")) launch.wm_class = fields["WMCLASS"];
    if (it == launches_.end()) register_launch(std::move(launch));
    else *it = std::move(launch);
}

std::vector<WindowManager::Launch>::iterator WindowManager::match_launch(ClientWindow &window) {
    expire_launches();
    std::string id;
    auto read_text = [&](Window w, Atom key, Atom expected, std::string &out) {
        Atom type = None;
        int format;
        unsigned long count, rest;
        unsigned char *data = nullptr;
        if (XGetWindowProperty(display_, w, key, 0, 256, False, expected, &type, &format, &count, &rest,
                               &data) == Success && type == expected && format == 8 && !rest && data &&
            !memchr(data, 0, count)) out.assign(reinterpret_cast<char *>(data), count);
        if (data) XFree(data);
        return type != None;
    };
    auto startup_id = [&](Window w) { return read_text(w, atom("_NET_STARTUP_ID"), atom("UTF8_STRING"), id); };
    uint32_t leader = 0;
    bool explicit_id = startup_id(window.client) ||
        (read_value(window.client, atom("WM_CLIENT_LEADER"), XA_WINDOW, leader) && leader && startup_id(leader));
    auto match = launches_.end();
    if (explicit_id) {
        // Unknown, malformed or already consumed tokens must not fall through to another instance.
        window.background_map = true;
        if (id.empty()) return launches_.end();
        match = std::find_if(launches_.begin(), launches_.end(), [&](const Launch &l) { return l.id == id; });
    } else if (!launches_.empty()) {
        uint32_t pid;
        if (!read_value(window.client, atom("_NET_WM_PID"), XA_CARDINAL, pid) || !pid || pid > INT32_MAX)
            return launches_.end();
        std::string machine;
        char host[256]{};
        if (read_text(window.client, XA_WM_CLIENT_MACHINE, XA_STRING, machine) &&
            (machine.empty() || gethostname(host, sizeof(host) - 1) || machine != host)) return launches_.end();
        for (auto it = launches_.begin(); it != launches_.end(); ++it) {
            if (it->pid != int(pid)) continue;
            if (!it->interactive) window.background_map = true;
            if (window.app_id.empty() || (strcasecmp(window.app_id.c_str(), it->wm_class.c_str()) &&
                                          strcasecmp(window.app_id.c_str(), it->app.c_str()))) continue;
            if (match != launches_.end()) { window.background_map = true; return launches_.end(); }
            match = it;
        }
    }
    if (match != launches_.end()) {
        window.startup_time = match->time;
        window.background_map = !match->interactive || !match->time;
    }
    return match;
}

void WindowManager::set_attention(ClientWindow &window, bool attention) {
    if (&window == focused_) attention = false;
    if (window.attention == attention) return;
    window.attention = attention;
    publish_state(window);
    if (on_windows_changed) on_windows_changed();
}

bool WindowManager::request_activation(ClientWindow &window, long source, uint32_t time, Window requester) {
    if (switcher_.overlay) return false;
    // EWMH: 2 is an explicit pager action; legacy (0) gets application policy.
    if (source < 0 || source > 2) return false;
    const bool pager = source == 2;
    if (!pager && !window.on_workspace(workspace_)) return false;
    uint32_t hint = 0;
    auto *target = focus_target(&window);
    if (!pager && !target->on_workspace(workspace_)) return false;
    if (!pager && user_time(window.client, hint)) {
        if (!hint) return false;
        if (!time) time = hint;
    }
    if (!pager && target != &window && user_time(target->client, hint) && !hint) return false;
    if (!pager && requester && (!focused_ || focused_->client != requester)) return false;
    if (!time && !pager && focused_ && &window != focused_ &&
        !(window.owner && family_root(&window) == family_root(focused_)) && focus_target(focused_) != target) return false;

    const uint32_t now = server_time();
    if (time) {
        // Also consult input delivered directly to the foreground application.
        uint32_t active_time = 0;
        if (now - time > 10000 || (last_action_ && later(last_action_, time)) ||
            (focused_ && user_time(focused_->client, active_time) && active_time &&
             !later(active_time, now) && later(active_time, time))) return false;
    }
    if (!target->on_workspace(workspace_)) {
        if (desktop_.showing && !can_reveal(*target)) return false;
        switch_workspace(*target->workspace);
        time = server_time();
    }
    if (focus_client(target, time ? time : now)) return true;
    // Like a taskbar click, a pager may reveal a no-input utility.
    return pager && show_utility(*target);
}

void WindowManager::map_client(ClientWindow &window) {
    if (window.passive()) {
        sync_family(window);
        return;
    }
    const auto launch = window.startup_time;
    const bool background = window.background_map;
    window.startup_time = 0;
    window.background_map = false;
    if (window.minimized || !window.on_workspace(workspace_) || (focused_ && focus_target(focused_) != focused_)) {
        sync_family(window);
        return;
    }
    const bool inactive_owner = window.owner && (!focused_ || family_root(focused_) != family_root(&window));
    if (!background && !inactive_owner && (!desktop_.showing || launch) &&
        request_activation(window, 1, launch, None)) return;
    // A no-input or background map still needs a visible frame, but should
    // leave focus with the previously active application.
    if (desktop_.showing) { sync_family(window); return; }
    if (focused_ && family_root(&window) != family_root(focused_)) {
        restack(window, focused_->frame, Below);
    } else sync_family(window);
}

ClientWindow *WindowManager::attention_target(ClientWindow *root) const {
    for (const auto &entry : clients_)
        if (entry->attention && family_root(entry.get()) == root) return entry.get();
    return nullptr;
}

ClientWindow *WindowManager::family_target(ClientWindow *root) const {
    auto *target = active_target(root);
    if (target != root) return target;
    if (auto *attention = attention_target(root); attention && !attention->passive()) return attention;
    for (auto *candidate : recent_[root->workspace.value_or(workspace_)])
        if (!candidate->passive() && family_root(candidate) == root) return candidate;
    return root;
}

void WindowManager::activate_family(ClientWindow *root, Time time) {
    activate_window(family_target(root), time);
}

void WindowManager::cycle_switcher(bool reverse, Time time) {
    auto &s = switcher_;
    bool held = true;
    if (!s.overlay) {
        if (negotiating_ || drag_.window || clients_.empty()) return;
        // Replace the passive grab before the activation key is released.
        if (XGrabKeyboard(display_, root_, False, GrabModeAsync, GrabModeAsync, time) != GrabSuccess) return;
        held = modifiers_held(display_, root_, switch_mask_);

        std::vector<ClientWindow *> targets;
        auto append = [&](ClientWindow *window) {
            if (!window->on_workspace(workspace_)) return;
            auto *family = family_root(window);
            if (!family->in_switcher()) return;
            auto *target = family_target(family);
            auto *branch = family_root(target);
            if (std::find(targets.begin(), targets.end(), branch) != targets.end()) return;
            const auto policy = focus_policy(target->client);
            if (!policy.direct && !policy.take_focus) return;
            targets.push_back(branch);
            s.roots.push_back(family->client);
        };
        for (auto *window : recent_[workspace_]) append(window);
        // Include never-focused families, including initially iconic ones.
        for (const auto &entry : clients_) if (!entry->owner) append(entry.get());
        if (s.roots.empty()) {
            XUngrabKeyboard(display_, CurrentTime);
            XFlush(display_);
            return;
        }
        auto it = std::find(targets.begin(), targets.end(), family_root(focused_));
        s.selected = it == targets.end() ? (reverse ? 0 : targets.size() - 1) : it - targets.begin();

        XSetWindowAttributes attrs{};
        attrs.override_redirect = True;
        attrs.event_mask = ExposureMask | ButtonPressMask;
        attrs.background_pixel = pixel(SzpontUI::current_theme().surface());
        s.overlay = XCreateWindow(display_, root_, 0, 0, 1, 1, 0, CopyFromParent, InputOutput,
                                  CopyFromParent, CWOverrideRedirect | CWEventMask | CWBackPixel, &attrs);
    }
    s.reverse = reverse;
    s.selected = (s.selected + (reverse ? s.roots.size() - 1 : 1)) % s.roots.size();
    if (held) paint_switcher();
    else finish_switcher(time);
}

void WindowManager::prune_switcher() {
    auto &s = switcher_;
    if (!s.overlay) return;
    // Keep the selected XID if possible; otherwise continue in the last
    // traversal direction. Never admit new maps to an in-flight snapshot.
    std::vector<ClientWindow *> targets;
    for (size_t i = s.roots.size(); i-- > 0;) {
        auto *root = find(s.roots[i]);
        if (root && root->client == s.roots[i] && root->in_switcher() && root->on_workspace(workspace_)) {
            auto *branch = family_root(family_target(root));
            if (std::find(targets.begin(), targets.end(), branch) == targets.end()) {
                targets.push_back(branch);
                continue;
            }
        }
        s.roots.erase(s.roots.begin() + i);
        if (s.roots.empty()) return finish_switcher();
        if (i < s.selected || (i == s.selected && s.reverse))
            s.selected = s.selected ? s.selected - 1 : s.roots.size() - 1;
        if (s.selected == s.roots.size()) s.selected = 0;
    }
}

void WindowManager::finish_switcher(Time commit) {
    if (!switcher_.overlay) return;
    const Window id = commit ? switcher_.roots[switcher_.selected] : None;
    XUngrabKeyboard(display_, CurrentTime);
    XDestroyWindow(display_, switcher_.overlay);
    switcher_ = {};
    XFlush(display_);
    if (!id) return;
    // Dialogs, hints and modality may have changed since the first Tab.
    auto *root = find(id);
    if (root && root->client == id && root->in_switcher()) activate_family(root, commit);
}

void WindowManager::paint_switcher() {
    const auto &s = switcher_;
    const int pad = ui_px(8), row = ui_px(36);
    const int width = std::max(1, std::min(workarea_.width, ui_px(460)));
    const int count = static_cast<int>(s.roots.size());
    const int rows = std::clamp((workarea_.height - 2 * pad) / row, 1, std::min(count, 10));
    const int first = std::clamp(static_cast<int>(s.selected) - rows / 2, 0, count - rows);
    const int height = rows * row + 2 * pad;
    XMoveResizeWindow(display_, s.overlay, workarea_.x + (workarea_.width - width) / 2,
                      workarea_.y + (workarea_.height - height) / 2, width, height);
    XMapRaised(display_, s.overlay);
    auto &theme = SzpontUI::current_theme();
    SzpontUI::BitmapSurface buffer(width, height);
    buffer.clear(theme.surface_border());
    SzpontUI::Painter painter(buffer);
    painter.fill_rect({1, 1, width - 2, height - 2}, theme.surface());
    for (int i = 0; i < rows; ++i) {
        const size_t index = first + i;
        auto *root = find(s.roots[index]);
        if (!root) continue;
        root = family_root(family_target(root));
        const int y = pad + i * row;
        const bool selected = index == s.selected;
        if (selected) painter.fill_rounded_rect({pad, y, width - 2 * pad, row}, ui_px(6), theme.accent());
        const auto text = selected ? theme.accent_text() : theme.text_primary();
        std::string label = root->title;
        if (!root->app_id.empty() && root->app_id != label) label = root->app_id + " — " + label;
        Rect bounds{2 * pad, y, std::max(0, width - 6 * pad), row};
        painter.push_clip(bounds);
        painter.draw_text(bounds, label, theme.default_font(), text);
        painter.pop_clip();
        if (root->minimized)
            SzpontUI::draw_symbol(painter, Symbol::Minimize, {width - 3 * pad, y + row / 2 - pad, 2 * pad, 2 * pad}, text);
    }
    put_surface(display_, screen_, s.overlay, gc_, buffer);
    XFlush(display_);
}

void WindowManager::activate_window(ClientWindow *window, Time time) {
    finish_switcher();
    window = focus_target(window);
    // Explicit shell actions (including logout review) may select a hidden family.
    if (window && !window->on_workspace(workspace_)) {
        switch_workspace(*window->workspace);
        time = CurrentTime;
    }
    if (!window || focus_client(window, time ? time : server_time())) return;
    show_utility(*window);
}

bool WindowManager::show_utility(ClientWindow &window) {
    // A no-input utility can still be shown and raised by the user.
    if (!can_reveal(window)) return false;
    set_showing_desktop(false);
    if (window.minimized) set_minimized(family_root(&window), false);
    raise_family(&window);
    set_attention(window, false);
    refresh_properties();
    return true;
}

WindowManager::FocusPolicy WindowManager::focus_policy(Window client) const {
    XWMHints *hints = XGetWMHints(display_, client);
    const bool direct = !hints || !(hints->flags & InputHint) || hints->input;
    if (hints) XFree(hints);
    Atom *list = nullptr;
    int count = 0;
    Atom take_focus = atom("WM_TAKE_FOCUS");
    const bool protocol = XGetWMProtocols(display_, client, &list, &count) && list &&
                          std::find(list, list + count, take_focus) != list + count;
    if (list) XFree(list);
    return {direct, protocol};
}

bool WindowManager::within_client(Window child, Window client) const {
    while (child && child != PointerRoot && child != root_) {
        if (child == client) return true;
        Window root, parent, *children = nullptr;
        unsigned count = 0;
        if (!XQueryTree(display_, child, &root, &parent, &children, &count)) return false;
        if (children) XFree(children);
        child = parent;
    }
    return false;
}

bool WindowManager::focus_client(ClientWindow *window, uint32_t time, bool raise, Window child) {
    if (!window || window->passive() || !time || !window->on_workspace(workspace_)) return false;
    if (desktop_.showing && !can_reveal(*window)) return false;
    const auto [direct, protocol] = focus_policy(window->client);
    if (!direct && !protocol) return false;
    if (desktop_.showing) {
        set_showing_desktop(false, false);
        // The initiating key or pager timestamp can predate release_focus().
        // X rejects a focus change older than the last SetInputFocus.
        time = server_time();
    }
    last_action_ = time;
    if (drag_.window && drag_.window != window) finish_drag(true);
    if (window->minimized) set_minimized(family_root(window), false);
    auto *previous = focused_;
    if (previous && previous != window) {
        XGrabButton(display_, AnyButton, AnyModifier, previous->client, False, ButtonPressMask,
                    GrabModeSync, GrabModeAsync, None, None);
    }
    focused_ = window;
    XUngrabButton(display_, AnyButton, AnyModifier, window->client);
    if (previous && previous != window) paint_frame(*previous);
    paint_frame(*window);
    auto &history = recent_[workspace_];
    history.erase(std::remove(history.begin(), history.end(), window), history.end());
    history.insert(history.begin(), window);
    if (raise) raise_family(window);

    if (direct) {
        Window input = window->client;
        XWindowAttributes attrs{};
        if (child && child != input && within_client(child, input) &&
            XGetWindowAttributes(display_, child, &attrs) && attrs.map_state == IsViewable)
            input = child;
        XSetInputFocus(display_, input, RevertToPointerRoot, time);
    }
    if (protocol) {
        XEvent event{};
        event.xclient = {ClientMessage, 0, True, display_, window->client, atom("WM_PROTOCOLS"), 32, {}};
        event.xclient.data.l[0] = atom("WM_TAKE_FOCUS");
        event.xclient.data.l[1] = time;
        XSendEvent(display_, window->client, False, NoEventMask, &event);
    }
    for (auto *entry = window; entry; entry = entry->owner) {
        if (!entry->attention) continue;
        entry->attention = false;
        publish_state(*entry);
    }
    refresh_properties();
    XFlush(display_);
    return true;
}

void WindowManager::publish_showing_desktop() {
    const unsigned long value = desktop_.showing ? 1 : 0;
    XChangeProperty(display_, root_, atom("_NET_SHOWING_DESKTOP"), XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(&value), 1);
}

void WindowManager::set_showing_desktop(bool show, bool restore_focus) {
    if (show == desktop_.showing || (show && negotiating_)) return;
    finish_switcher();
    if (show) {
        finish_drag(true);
        if (!read_stack()) return;
        last_action_ = server_time();
        for (auto &launch : launches_) launch.interactive = false;
        desktop_.showing = true;
        // Unmapping only the frame preserves stacking and ICCCM NormalState.
        // A subsequent client UnmapNotify still means a real withdrawal.
        for (auto *entry : stacking_) {
            if (!entry->on_workspace(workspace_) || entry->minimized) continue;
            // IsViewable also requires every ancestor to be mapped.
            XWindowAttributes attrs{};
            if (!attached_to_frame(*entry) || !XGetWindowAttributes(display_, entry->client, &attrs) ||
                attrs.map_state != IsViewable) continue;
            desktop_.clients.push_back({entry, entry->owner ? entry->owner->frame : None});
            if (entry == focused_) desktop_.focus = entry;
        }
        if (desktop_.focus) {
            Window input = None;
            int revert = 0;
            XGetInputFocus(display_, &input, &revert);
            if (within_client(input, desktop_.focus->client)) desktop_.input_focus = input;
        }
        release_focus();
        for (auto it = stacking_.rbegin(); it != stacking_.rend(); ++it)
            if ((*it)->on_workspace(workspace_)) sync_visibility(**it);
        publish_showing_desktop();
        refresh_properties();
        XFlush(display_);
        return;
    }

    auto saved = std::move(desktop_);
    desktop_ = {};
    read_stack();
    // Include new maps and families moved here by a pager, but never map an
    // empty frame while its child's withdrawal is still in the event queue.
    std::vector<ClientWindow *> live;
    for (auto *entry : stacking_) {
        if (entry->on_workspace(workspace_) && !entry->minimized && can_reveal(*entry))
            live.push_back(entry);
    }
    // Mapping preserves server order. Repair only inversions, without raising
    // the group above unrelated shell surfaces. Late transient hints win.
    auto next = live.end();
    for (auto it = saved.clients.rbegin(); it != saved.clients.rend(); ++it) {
        auto *entry = it->window;
        auto pos = std::find(live.begin(), live.end(), entry);
        if (pos == live.end() || it->owner_frame != (entry->owner ? entry->owner->frame : None)) continue;
        if (pos > next) {
            XWindowChanges changes{};
            changes.stack_mode = Below;
            changes.sibling = (*next)->frame;
            XConfigureWindow(display_, entry->frame, CWStackMode | CWSibling, &changes);
            std::rotate(next, pos, pos + 1);
        } else next = pos;
    }
    for (auto &member : saved.clients) {
        auto *entry = member.window;
        if (entry->owner && entry->owner->frame != member.owner_frame &&
            std::find(live.begin(), live.end(), entry) != live.end())
            align_family(*family_root(entry));
    }
    for (auto *entry : live) sync_visibility(*entry);
    publish_showing_desktop();
    read_stack(true);
    if (!restore_focus) return;
    const auto time = server_time();
    auto restore = [&](ClientWindow *entry) {
        if (std::find(live.begin(), live.end(), entry) == live.end()) return false;
        // A modal may already be withdrawn on the server with its notification
        // still queued. Only a surviving modal can block its owner.
        auto *target = focus_target(entry, &live);
        if (target != focus_target(entry)) return false;
        XWindowAttributes attrs{};
        if (!XGetWindowAttributes(display_, target->client, &attrs) || attrs.map_state != IsViewable) return false;
        uint32_t hint = 0;
        if (target != saved.focus && user_time(target->client, hint) && !hint) return false;
        return focus_client(target, time, false, target == saved.focus ? saved.input_focus : None);
    };
    if (saved.focus && restore(saved.focus)) return;
    // If the focused family closed or was iconified, follow Alt+Tab history
    // without raising the replacement above the restored stack.
    for (auto *entry : recent_[workspace_])
        if (entry != saved.focus && restore(entry)) return;
    for (auto it = live.rbegin(); it != live.rend(); ++it)
        if (*it != saved.focus && restore(*it)) return;
    refresh_properties();
    XFlush(display_);
}

void WindowManager::focus_previous() {
    auto time = server_time();
    auto restore = [&](ClientWindow *window, bool remembered) {
        if (!window->on_workspace(workspace_) || window->minimized) return false;
        auto *target = focus_target(window);
        if (!target->on_workspace(workspace_)) return false;
        uint32_t hint = 0;
        if (!remembered && user_time(target->client, hint) && !hint) return false;
        // A queued withdrawal can race a workspace switch.
        XWindowAttributes attrs{};
        if (!XGetWindowAttributes(display_, target->client, &attrs) || attrs.map_state != IsViewable) return false;
        return focus_client(target, time);
    };
    for (auto *window : recent_[workspace_])
        if (restore(window, true)) return;
    for (auto it = stacking_.rbegin(); it != stacking_.rend(); ++it)
        if (restore(*it, false)) return;
    XSetInputFocus(display_, root_, RevertToPointerRoot, time);
    refresh_properties();
}

void WindowManager::map_frame(ClientWindow &window, bool client_mapped) {
    if (!window.minimized) {
        XMapWindow(display_, window.client);
        sync_visibility(window);
        return;
    }
    XUnmapWindow(display_, window.frame);
    if (client_mapped) {
        // A quick restore may precede delivery of our UnmapNotify. Match the
        // request itself rather than guessing from the current iconic flag.
        window.pending_unmaps.push_back(NextRequest(display_));
        XUnmapWindow(display_, window.client);
    }
}

void WindowManager::sync_family(ClientWindow &window) {
    auto *root = family_root(&window);
    if (root->minimized) set_minimized(root, true);
    align_family(*root);
    if (focused_ && (!focused_->on_workspace(workspace_) || focused_->minimized || focused_->passive())) {
        release_focus();
        focus_previous();
        return;
    }
    auto *target = focus_target(focused_);
    if (target != focused_) {
        // A late transient/modal hint can block the focused branch even while
        // Alt+Tab owns the keyboard. Retarget within that family immediately.
        finish_switcher();
        if (focus_client(target, server_time())) return;
        release_focus();
        focus_previous();
        return;
    }
    refresh_properties();
}

void WindowManager::set_minimized(ClientWindow *root, bool minimized) {
    for (auto &entry : clients_) {
        if (entry->minimized == minimized || family_root(entry.get()) != root) continue;
        entry->minimized = minimized;
        publish_state(*entry);
        map_frame(*entry, minimized);
    }
    if (drag_.window && drag_.window->minimized) finish_drag(true);
    refresh_workareas();
}

void WindowManager::minimize_window(ClientWindow *window) {
    if (!window || !window->allows(CanMinimize)) return;
    set_minimized(family_root(window), true);
    if (focused_ && focused_->minimized) {
        XGrabButton(display_, AnyButton, AnyModifier, focused_->client, False, ButtonPressMask,
                    GrabModeSync, GrabModeAsync, None, None);
        focused_ = nullptr;
        focus_previous();
    } else refresh_properties();
}

void WindowManager::close_window(ClientWindow *window, Time timestamp) {
    if (!window || !window->allows(CanClose) || window->close_watch.serial) return;
    bool ping = false;
    bool sent = send_delete(*window, timestamp, &ping);
    if (!negotiating_) {
        if (sent) watch_close(*window, true, ping);
    }
    else if (window->logout_request == CloseRequest::Pending ||
             window->logout_request == CloseRequest::Unsupported) {
        window->logout_request = sent ? CloseRequest::Requested : CloseRequest::Unsupported;
        if (on_windows_changed) on_windows_changed();
    }
    XFlush(display_);
}

void WindowManager::watch_close(ClientWindow &window, bool sent, bool ping) {
    auto &watch = window.close_watch;
    watch = {};
    watch.serial = ++close_serial_;
    watch.delete_sent = sent;
    watch.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    if (!sent || !ping) return;

    // PropertyNotify supplies real X server time even for timer-driven retries.
    const Atom clock = atom("_SZPONT_PING_CLOCK");
    watch.clock_request = NextRequest(display_);
    XChangeProperty(display_, check_window_, clock, XA_INTEGER, 8, PropModeReplace, nullptr, 0);
    XFlush(display_);
}

ClientWindow *WindowManager::expired_close(uint64_t serial) {
    auto now = std::chrono::steady_clock::now();
    ClientWindow *oldest = nullptr;
    for (auto &entry : clients_) {
        const auto &watch = entry->close_watch;
        if (!entry->on_workspace(workspace_)) continue;
        if (!watch.serial || (serial && serial != watch.serial) || now < watch.deadline) continue;
        if (!oldest || watch.serial < oldest->close_watch.serial) oldest = entry.get();
    }
    return oldest;
}

void WindowManager::resolve_close(uint64_t serial, RecoveryAction action) {
    // Never act on an XID retained by the popup: a late pong, withdrawal or
    // remap may have invalidated that exact close attempt.
    auto *window = serial ? expired_close(serial) : nullptr;
    if (!window) return;
    const auto watch = window->close_watch;
    window->close_watch = {};
    if (action == RecoveryAction::Wait) {
        watch_close(*window, watch.delete_sent, watch.ping_time != 0);
    } else if (action == RecoveryAction::Force) {
        XKillClient(display_, window->client);
        XFlush(display_);
    }
}

bool WindowManager::flush_placements() {
    return !placements_ || placements_->flush(true);
}

PlacementSave WindowManager::placement_status() const {
    return placements_->status();
}

bool WindowManager::pause_placements() {
    // Collect a result crossing the deadline without launching another write.
    placement_review_ = !placements_->flush(true, true);
    return placement_review_;
}

void WindowManager::resume_placements() {
    placement_review_ = false;
    placements_->retry_now();
}

void WindowManager::abandon_placements() {
    placement_review_ = true;
    placements_->abandon();
}

void WindowManager::request_logout() {
    finish_drag(true);
    finish_switcher();
    set_showing_desktop(false);
    if (!negotiating_) placements_->flush(true);
    negotiating_ = true;
    for (auto &entry : clients_) {
        if (entry->close_watch.serial && !entry->owner && !entry->modal)
            entry->logout_request = entry->close_watch.delete_sent ? CloseRequest::Requested : CloseRequest::Unsupported;
        entry->close_watch = {};
    }
    // Keep the request on the managed window, not the reusable XID. A modal
    // already open must finish before we ask its owner to close.
    for (auto &entry : clients_) {
        if (entry->owner || entry->modal || active_target(entry.get()) != entry.get() ||
            entry->logout_request != CloseRequest::Pending) continue;
        entry->logout_request = send_delete(*entry) ? CloseRequest::Requested : CloseRequest::Unsupported;
    }
    XFlush(display_);
}

void WindowManager::cancel_logout() {
    negotiating_ = false;
    for (auto &entry : clients_) entry->logout_request = CloseRequest::Pending;
}

bool WindowManager::client_changes_pending() const {
    // Inspect without dequeuing or reordering events. Pointer motion and
    // repaints must not prevent logout, even under continuous input.
    struct Changes {
        Atom protocols, type, state, leader;
        bool pending;
    } changes{atom("WM_PROTOCOLS"), atom("_NET_WM_WINDOW_TYPE"), atom("_NET_WM_STATE"), atom("WM_CLIENT_LEADER"), false};
    XEvent ignored{};
    XCheckIfEvent(display_, &ignored, [](Display *, XEvent *event, XPointer data) -> Bool {
        auto &changes = *reinterpret_cast<Changes *>(data);
        if (event->type == MapRequest || event->type == UnmapNotify || event->type == DestroyNotify)
            changes.pending = true;
        if (event->type == ClientMessage && event->xclient.message_type == changes.state)
            changes.pending = true;
        if (event->type == PropertyNotify) {
            Atom name = event->xproperty.atom;
            if (name == XA_WM_TRANSIENT_FOR || name == XA_WM_HINTS || name == changes.leader || name == changes.protocols ||
                name == changes.type || name == changes.state) changes.pending = true;
        }
        return False;
    }, reinterpret_cast<XPointer>(&changes));
    return changes.pending;
}

bool WindowManager::force_logout(uint64_t reviewed_revision) {
    if (!negotiating_ || reviewed_revision != client_revision_) return false;
    // Fence withdrawals and XID reuse between validation and XKillClient.
    XGrabServer(display_);
    XSync(display_, False);
    if (client_changes_pending()) {
        XUngrabServer(display_);
        XFlush(display_);
        return false;
    }
    for (auto &entry : clients_) {
        if (entry->logout_request == CloseRequest::Forced) continue;
        XKillClient(display_, entry->client);
        entry->logout_request = CloseRequest::Forced;
    }
    XUngrabServer(display_);
    XFlush(display_);
    return true;
}

bool WindowManager::send_delete(ClientWindow &window, Time timestamp, bool *ping) {
    Atom *protocols = nullptr;
    int count = 0;
    Atom close = atom("WM_DELETE_WINDOW");
    bool supported = false;
    if (XGetWMProtocols(display_, window.client, &protocols, &count)) {
        supported = std::find(protocols, protocols + count, close) != protocols + count;
        if (ping) *ping = std::find(protocols, protocols + count, atom("_NET_WM_PING")) != protocols + count;
        if (protocols) XFree(protocols);
    }
    if (supported) {
        XEvent event{};
        event.xclient = {ClientMessage, 0, True, display_, window.client, atom("WM_PROTOCOLS"), 32, {}};
        event.xclient.data.l[0] = close;
        event.xclient.data.l[1] = timestamp;
        return XSendEvent(display_, window.client, False, NoEventMask, &event) != 0;
    }
    return false;
}

void WindowManager::remove(ClientWindow &window, bool destroyed) {
    if (drag_.window == &window) {
        drag_.pending.reset();
        finish_drag(false);
    }
    remember_placement(window, true);
    auto *owner = window.owner;
    // DestroyWindow can queue UnmapNotify before DestroyNotify.
    if (!destroyed) destroyed = !attached_to_frame(window);
    auto &saved = desktop_.clients;
    saved.erase(std::remove_if(saved.begin(), saved.end(), [&](const auto &member) {
        return member.window == &window;
    }), saved.end());
    if (desktop_.focus == &window) {
        desktop_.focus = owner;
        desktop_.input_focus = None;
    }
    if (destroyed) forget_leader(window.client);
    for (auto &entry : clients_) {
        if (entry->transient_for_id != window.client) continue;
        entry->transient_for_id = None;
        // Losing a direct owner must not turn a local dialog into a group lock.
        entry->orphaned = true;
    }
    const bool active = focused_ == &window;
    if (active) focused_ = nullptr;
    forget_window(window);
    stacking_.erase(std::remove(stacking_.begin(), stacking_.end(), &window), stacking_.end());
    if (!destroyed) {
        const bool leader = std::any_of(clients_.begin(), clients_.end(), [&](const auto &entry) {
            return entry.get() != &window && (entry->window_group == window.client || entry->client_leader == window.client);
        });
        XSelectInput(display_, window.client, leader ? StructureNotifyMask : NoEventMask);
        XUngrabButton(display_, AnyButton, AnyModifier, window.client);
        const int gravity = window.hints.gravity;
        const auto origin = reference(window.geometry, window.extents, gravity) -
                            anchor(window.geometry.size(), window.requested_border, gravity);
        XReparentWindow(display_, window.client, root_, origin.x, origin.y);
        XSetWindowBorderWidth(display_, window.client, window.requested_border);
        XDeleteProperty(display_, window.client, atom("_NET_FRAME_EXTENTS"));
        XDeleteProperty(display_, window.client, atom("_NET_WM_DESKTOP"));
        XRemoveFromSaveSet(display_, window.client);
        XDeleteProperty(display_, window.client, atom("WM_STATE"));
        XDeleteProperty(display_, window.client, atom("_NET_WM_STATE"));
        XDeleteProperty(display_, window.client, atom("_NET_WM_ALLOWED_ACTIONS"));
    }
    XDestroyWindow(display_, window.frame);
    clients_.erase(std::find_if(clients_.begin(), clients_.end(), [&](const auto &item) {
        return item.get() == &window;
    }));
    refresh_relationships();
    if (active && owner && !owner->minimized) {
        auto *root = family_root(owner);
        auto *target = active_target(root);
        if (!focus_client(target == root ? owner : target, server_time())) focus_previous();
    }
    else if (active) focus_previous();
    else if (focused_ && focus_target(focused_) != focused_) sync_family(*focused_);
    else refresh_properties();
}

void WindowManager::start_drag(ClientWindow &window, const XButtonEvent &event, bool resize) {
    Point edges;
    if (resize) {
        if (event.window == root_) edges = {1, 1}; // Alt + right button
        else {
            int border = border_thickness(window);
            int x = event.x - border, y = event.y - border;
            edges.x = x < 0 ? -1 : x >= window.geometry.width ? 1 : 0;
            edges.y = y < 0 ? -1 : y >= window.geometry.height + title_height(window) ? 1 : 0;
            if (edges == Point{}) return;
        }
    }
    begin_drag(window, {event.x_root, event.y_root}, edges, event.button, false);
}

void WindowManager::begin_drag(ClientWindow &window, Point start, Point edges, unsigned button, bool keyboard) {
    if (drag_.window || switcher_.overlay || negotiating_ ||
        !window.allows(edges != Point{} ? CanResize : CanMove)) return;

    if (XGrabPointer(display_, root_, False, ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                     GrabModeAsync, GrabModeAsync, None, None, CurrentTime) != GrabSuccess) return;
    if (XGrabKeyboard(display_, root_, False, GrabModeAsync, GrabModeAsync, CurrentTime) != GrabSuccess) {
        XUngrabPointer(display_, CurrentTime);
        return;
    }
    drag_ = {&window, window.geometry, window.saved, window.geometry, window.saved_extents, window.placement,
             start, edges, {}, button, keyboard};
    super_pressed_ = super_alone_ = false;
    direction_held_.fill(false);
    // The initiating release may have gone to the client before our grab.
    if (!keyboard && button >= Button1 && button <= Button5) {
        Window root, child;
        int rx, ry, x, y;
        unsigned mask;
        if (!XQueryPointer(display_, root_, &root, &child, &rx, &ry, &x, &y, &mask) ||
            !(mask & (Button1Mask << (button - Button1)))) {
            finish_drag(false);
            return;
        }
    }
    if (keyboard || edges != Point{}) detach_for_drag();
}

void WindowManager::detach_for_drag() {
    auto &window = *drag_.window;
    if (window.placement == Placement::Floating) return;
    window.placement = Placement::Floating;
    auto bounds = restored_geometry(window);
    if (!drag_.keyboard && drag_.edges == Point{}) {
        // Keep the same fractional grab point when a narrow tile expands.
        const int width = window.geometry.width + window.extents.horizontal();
        const int offset = std::clamp(drag_.start.x - window.geometry.x, 0, width);
        const int restored = bounds.width + window.extents.horizontal();
        bounds.x = drag_.start.x - int(1LL * offset * restored / width);
        bounds.y = drag_.start.y - std::clamp(drag_.start.y - window.geometry.y, 0, window.extents.top);
    }
    drag_.origin = constrain(window, bounds);
    configure(window, drag_.origin);
    save_floating(window);
    publish_state(window);
}

void WindowManager::finish_drag(bool cancel) {
    if (!drag_.window) return;
    auto &window = *drag_.window;
    XUngrabPointer(display_, CurrentTime);
    XUngrabKeyboard(display_, CurrentTime);
    release_sync();
    if (cancel) {
        const bool changed = window.placement != drag_.placement;
        window.placement = drag_.placement;
        window.saved = drag_.saved;
        window.saved_extents = drag_.saved_extents;
        if (drag_.before.size() != window.geometry.size()) request_sync(window, true);
        configure(window, drag_.before);
        if (changed) publish_state(window);
    } else if (drag_.pending) {
        // Commit the last snapped target without extending the input grab.
        resize_drag(*drag_.pending, true);
    }
    drag_ = {};
    if (!cancel) remember_placement(window);
}

void WindowManager::update_drag(Point delta) {
    auto &window = *drag_.window;
    if (window.placement != Placement::Floating) {
        if (delta == Point{}) return;
        detach_for_drag();
    }
    auto bounds = drag_.origin;
    const Point edges = drag_.edges;
    if (edges == Point{}) {
        move(window, bounds.pos() + delta);
        return;
    }
    bounds.width += edges.x * delta.x;
    bounds.height += edges.y * delta.y;
    if (edges.x < 0) bounds.x += delta.x;
    if (edges.y < 0) bounds.y += delta.y;
    resize_drag(constrain(window, bounds, edges));
}

void WindowManager::drag_key(KeySym key, unsigned state) {
    if (key == XK_Escape || key == XK_Return || key == XK_KP_Enter) {
        finish_drag(key == XK_Escape);
        return;
    }
    Point direction;
    if (key == XK_Left) direction.x = -1;
    else if (key == XK_Right) direction.x = 1;
    else if (key == XK_Up) direction.y = -1;
    else if (key == XK_Down) direction.y = 1;
    else return;

    if (!drag_.keyboard) {
        drag_.keyboard = true;
        drag_.origin = drag_.pending.value_or(drag_.window->geometry);
    }
    const int step = state & ControlMask ? 1 : ui_px(state & ShiftMask ? 32 : 8);
    const Size inc = drag_.edges == Point{} ? Size{1, 1} : drag_.window->hints.increment;
    // Accumulate unsnapped motion so sparse aspect/increment grids remain reachable.
    auto advance = [step](int value, int sign, int grid, int limit) {
        if (value * sign < 0) value = 0;
        int stride = std::max(1, step / grid) * grid;
        return std::clamp(value + sign * stride, -limit, limit);
    };
    auto &delta = drag_.key_delta;
    delta.x = advance(delta.x, direction.x, inc.width, workarea_.width);
    delta.y = advance(delta.y, direction.y, inc.height, workarea_.height);
    update_drag(delta);
    // Rebase on the accepted result. Reversing at a workarea or hint limit
    // must not require undoing a long sequence of clamped key repeats.
    const auto actual = drag_.pending.value_or(drag_.window->geometry);
    if (actual.pos() != drag_.origin.pos() || actual.size() != drag_.origin.size()) {
        drag_.origin = actual;
        delta = {};
    }
}

void WindowManager::configure_requested(ClientWindow &window, unsigned mask, Rect request, int gravity) {
    const auto previous = window.saved;
    auto geometry = window.geometry;
    if (mask & CWWidth) geometry.width = request.width;
    if (mask & CWHeight) geometry.height = request.height;
    geometry = placement_geometry(window, geometry);
    auto target = reference(window.geometry, window.extents, gravity);
    const auto offset = anchor(geometry.size(), window.requested_border, gravity);
    if (mask & CWX) target.x = request.x + offset.x;
    if (mask & CWY) target.y = request.y + offset.y;
    configure(window, align_frame(window, geometry, target, frame_extents(window), gravity, area_for(window)));
    // Only commit the free axis to the restore rectangle.
    if (window.placement == Placement::Horizontal) {
        window.saved.y = window.geometry.y;
        window.saved.height = window.geometry.height;
        window.saved_extents.top = window.extents.top;
        window.saved_extents.bottom = window.extents.bottom;
    } else if (window.placement == Placement::Vertical) {
        window.saved.x = window.geometry.x;
        window.saved.width = window.geometry.width;
        window.saved_extents.left = window.extents.left;
        window.saved_extents.right = window.extents.right;
    } else save_floating(window);
    if (previous != window.saved) remember_placement(window);
}

void WindowManager::moveresize_window(ClientWindow &window, const long *data) {
    const uint32_t flags = data[0];
    unsigned mask = geometry_mask(window, flags >> 8);
    if (!window.allows(CanMove)) mask &= ~(CWX | CWY);
    if (!window.allows(CanResize)) mask &= ~(CWWidth | CWHeight);
    int gravity = flags & 0xff;
    if (!gravity) gravity = window.hints.gravity;
    if (!mask || gravity > StaticGravity ||
        window.minimized || drag_.window == &window || active_target(&window) != &window ||
        ((mask & CWWidth) && (data[3] <= 0 || data[3] > 65535)) ||
        ((mask & CWHeight) && (data[4] <= 0 || data[4] > 65535))) {
        notify_geometry(window);
        return;
    }
    auto coordinate = [](long value) {
        return std::clamp<int32_t>(static_cast<int32_t>(value), -65535, 65535);
    };
    configure_requested(window, mask, {coordinate(data[1]), coordinate(data[2]),
                                       coordinate(data[3]), coordinate(data[4])}, gravity);
}

bool WindowManager::handle_event(const XEvent &event) {
    if (event.type == ClientMessage && event.xclient.window == root_ && event.xclient.format == 32 &&
        event.xclient.message_type == atom(Shortcuts::message)) {
        XEvent answer = event;
        auto &data = answer.xclient.data.l;
        answer.xclient.window = uint32_t(data[0]);
        uint64_t token = uint32_t(data[1]) | (uint64_t(uint32_t(data[2])) << 32);
        auto request = Shortcuts::load(true);
        auto result = Shortcuts::Reply::Changed;
        if (token && request.revision == std::to_string(token) && request.revision != request.base)
            result = grab_shortcuts(request, true);
        data[3] = static_cast<long>(result);
        XSendEvent(display_, answer.xclient.window, False, NoEventMask, &answer);
        XFlush(display_);
        return true;
    }
    if (event.type == xkb_event_ || (event.type == MappingNotify && event.xmapping.request != MappingPointer)) {
        // SzpontUI has refreshed the shared display's Xlib map already.
        if (!event.xany.send_event) grab_shortcuts(shortcuts_, false);
        return true;
    }
    if (sync_ && event.type == sync_event_base_ + XSyncAlarmNotify) {
        XSyncAlarmNotifyEvent alarm{};
        std::memcpy(&alarm, &event, sizeof(alarm));
        if (alarm.send_event || !drag_.alarm || alarm.alarm != drag_.alarm) return false;
        const auto serial = drag_.window->sync_serial;
        const auto counter = sync_value(alarm.counter_value);
        if (alarm.state == XSyncAlarmDestroyed) drag_.alarm = None;
        const bool failed = !drag_.alarm || sync_value(alarm.alarm_value) != serial ||
                            counter < serial || counter > INT64_MAX;
        if (!failed) drag_.window->sync_serial = counter;
        resume_resize(failed);
        return true;
    }
    if (!event.xany.send_event && (event.type == KeyPress || event.type == ButtonPress)) {
        uint32_t stamp = event.type == KeyPress ? event.xkey.time : event.xbutton.time;
        if (stamp && (!last_action_ || later(stamp, last_action_))) last_action_ = stamp;
    }
    switch (event.type) {
        case MapNotify: {
            const auto &map = event.xmap;
            if (map.send_event || map.event != root_ || map.window == check_window_ ||
                map.window == switcher_.overlay || find(map.window) || panels_.count(map.window)) break;
            XWindowAttributes attributes{};
            if (XGetWindowAttributes(display_, map.window, &attributes)) watch_panel(map.window, attributes);
            break;
        }
        case MapRequest: {
            if (panels_.count(event.xmaprequest.window)) {
                update_panel(event.xmaprequest.window);
                if (!panels_.at(event.xmaprequest.window).hidden) XMapWindow(display_, event.xmaprequest.window);
                return true;
            }
            if (auto *managed = find(event.xmaprequest.window)) {
                if (managed->client == event.xmaprequest.window && managed->minimized &&
                    event.xmaprequest.parent == managed->frame) {
                    set_minimized(family_root(managed), false);
                    map_client(*managed);
                }
                return true;
            }
            auto *window = manage(event.xmaprequest.window);
            if (window) map_client(*window);
            else if (!panels_.count(event.xmaprequest.window)) XMapWindow(display_, event.xmaprequest.window);
            return true;
        }
        case ConfigureRequest: {
            const auto &request = event.xconfigurerequest;
            auto *window = find(request.window);
            if (!window) {
                XWindowChanges changes{request.x, request.y, request.width, request.height,
                                       request.border_width, request.above, request.detail};
                XConfigureWindow(display_, request.window, request.value_mask, &changes);
                return true;
            }
            const bool blocked = focus_target(window) != window;
            const unsigned mask = blocked ? 0 : geometry_mask(*window, request.value_mask);
            if (request.window == window->client && (request.value_mask & CWBorderWidth))
                window->requested_border = std::clamp(request.border_width, 0, 65535);
            if (drag_.window != window && mask) {
                configure_requested(*window, mask, {request.x, request.y, request.width, request.height},
                                    window->hints.gravity);
            } else notify_geometry(*window);
            if (!blocked && (request.value_mask & CWStackMode))
                restack(*window, (request.value_mask & CWSibling) ? request.above : None, request.detail);
            return true;
        }
        case ReparentNotify: {
            const auto &change = event.xreparent;
            if (!change.send_event && change.event == root_ && change.parent != root_ && panels_.erase(change.window))
                refresh_workareas();
            break;
        }
        case DestroyNotify: {
            if (event.xdestroywindow.send_event) break;
            if (panels_.erase(event.xdestroywindow.window)) refresh_workareas();
            if (switcher_.overlay && event.xdestroywindow.window == switcher_.overlay) {
                finish_switcher();
                return true;
            }
            if (auto *window = find(event.xdestroywindow.window)) {
                remove(*window, true);
                return true;
            }
            if (forget_leader(event.xdestroywindow.window)) {
                refresh_relationships();
                if (focused_) sync_family(*focused_);
                else refresh_properties();
                return true;
            }
            break;
        }
        case UnmapNotify: {
            if (event.xunmap.event == root_) {
                auto it = panels_.find(event.xunmap.window);
                if (it != panels_.end()) {
                    auto &pending = it->second.pending_unmaps;
                    auto request = std::find(pending.begin(), pending.end(), event.xunmap.serial);
                    if (!event.xunmap.send_event && request != pending.end()) pending.erase(request);
                    else if (!event.xunmap.send_event || !it->second.unmanaged) {
                        panels_.erase(it);
                        refresh_workareas();
                    }
                }
            }
            if (switcher_.overlay && event.xunmap.window == switcher_.overlay && !event.xunmap.send_event) {
                finish_switcher();
                return true;
            }
            if (auto *window = find(event.xunmap.window)) {
                const auto &unmap = event.xunmap;
                if (unmap.window != window->client || unmap.from_configure) return true;
                if (unmap.send_event) {
                    if (unmap.event == root_) remove(*window, false); // ICCCM synthetic withdrawal
                } else if (unmap.event == window->frame) {
                    auto &pending = window->pending_unmaps;
                    auto it = std::find(pending.begin(), pending.end(), unmap.serial);
                    if (it != pending.end()) pending.erase(it);
                    else remove(*window, false);
                }
                return true;
            }
            break;
        }
        case FocusIn: {
            auto *window = find(event.xfocus.window);
            if (window && window != focused_ && !event.xfocus.send_event &&
                event.xfocus.mode == NotifyNormal && event.xfocus.detail != NotifyPointer) {
                Window actual = None;
                int revert = 0;
                XGetInputFocus(display_, &actual, &revert);
                // A globally active client may focus a child. Ignore queued
                // notifications if focus has already moved elsewhere.
                if (within_client(actual, window->client)) {
                    auto time = server_time();
                    if (!focused_ || !focus_client(focus_target(focused_), time))
                        XSetInputFocus(display_, root_, RevertToPointerRoot, time);
                }
            }
            break;
        }
        case PropertyNotify: {
            const auto &property = event.xproperty;
            if (!property.send_event && property.window != root_) {
                const bool strut = property.atom == atom("_NET_WM_STRUT_PARTIAL") ||
                                   property.atom == atom("_NET_WM_STRUT");
                if ((strut || property.atom == atom("_NET_WM_DESKTOP")) && panels_.count(property.window)) {
                    update_panel(property.window);
                } else if (strut) {
                    auto *client = find(property.window);
                    if (client && client->client == property.window) {
                        client->strut = read_strut(client->client);
                        refresh_workareas();
                        return true;
                    }
                }
            }
            if (event.xproperty.window == check_window_ && !event.xproperty.send_event &&
                event.xproperty.atom == atom("_SZPONT_PING_CLOCK")) {
                for (auto &entry : clients_) {
                    auto &watch = entry->close_watch;
                    if (!watch.clock_request || watch.clock_request != event.xproperty.serial) continue;
                    watch.clock_request = 0;
                    uint32_t stamp = event.xproperty.time;
                    // Several requests may share a server millisecond. Compare
                    // modulo 32 bits so the X clock can wrap normally.
                    if (last_ping_time_ && static_cast<int32_t>(stamp - last_ping_time_) <= 0)
                        stamp = last_ping_time_ + 1;
                    watch.ping_time = last_ping_time_ = stamp ? stamp : 1;
                    XEvent ping{};
                    ping.xclient = {ClientMessage, 0, True, display_, entry->client, atom("WM_PROTOCOLS"), 32, {}};
                    ping.xclient.data.l[0] = atom("_NET_WM_PING");
                    ping.xclient.data.l[1] = watch.ping_time;
                    ping.xclient.data.l[2] = entry->client;
                    XSendEvent(display_, entry->client, False, NoEventMask, &ping);
                    XFlush(display_);
                    break;
                }
                return true;
            }
            if (auto *window = find(event.xproperty.window)) {
                if (event.xproperty.window != window->client) break;
                if (sync_ && property.atom == atom("_NET_WM_SYNC_REQUEST_COUNTER")) {
                    read_sync_counter(*window);
                    return true;
                }
                if (event.xproperty.atom == atom("WM_PROTOCOLS")) {
                    read_protocols(*window);
                    refresh_actions(*window);
                    if (negotiating_ && window->supports_delete && window->logout_request == CloseRequest::Unsupported)
                        window->logout_request = CloseRequest::Pending;
                    if (on_windows_changed) on_windows_changed();
                    return true;
                }
                if (event.xproperty.atom == XA_WM_NORMAL_HINTS) {
                    const auto old = window->hints;
                    read_normal_hints(*window);
                    const auto &h = window->hints;
                    // Some clients rewrite position/size hints on every ConfigureNotify.
                    if (old.minimum == h.minimum && old.maximum == h.maximum && old.base == h.base &&
                        old.increment == h.increment && old.aspect_base == h.aspect_base &&
                        old.min_aspect == h.min_aspect && old.max_aspect == h.max_aspect &&
                        old.gravity == h.gravity) return true;
                    if (drag_.window == window) finish_drag(true);
                    if (old.gravity != h.gravity && !window->fullscreen && window->placement == Placement::Floating)
                        save_floating(*window);
                    place(*window, window->placement, window->fullscreen);
                    if (on_windows_changed) on_windows_changed();
                    return true;
                }
                if (event.xproperty.atom == XA_WM_NAME || event.xproperty.atom == XA_WM_CLASS ||
                    event.xproperty.atom == atom("_NET_WM_NAME")) {
                    const auto previous = window->app_id;
                    read_identity(*window);
                    if (previous != window->app_id) {
                        window->placement_slot = -1;
                        if (bind_placement(*window, previous.empty()))
                            place(*window, window->placement);
                        else if (previous.empty() && window->placement_edited)
                            remember_placement(*window);
                    }
                    paint_frame(*window);
                    if (switcher_.overlay) paint_switcher();
                    if (on_windows_changed) on_windows_changed();
                }
                if (event.xproperty.atom == atom("_NET_WM_STATE")) {
                    // Accept late client hints atomically. Our own writes already
                    // match the model and must not trigger another publication.
                    const auto states = read_atoms(window->client, event.xproperty.atom);
                    std::vector<Atom> changed;
                    auto compare = [&](Atom state, bool current) {
                        if ((std::find(states.begin(), states.end(), state) != states.end()) != current)
                            changed.push_back(state);
                    };
                    compare(atom("_NET_WM_STATE_MODAL"), window->modal);
                    compare(atom("_NET_WM_STATE_SKIP_TASKBAR"), window->skip_taskbar);
                    compare(atom("_NET_WM_STATE_SKIP_PAGER"), window->skip_pager);
                    if (!changed.empty()) apply_state(*window, 2, changed, false);
                    return true;
                }
                if (event.xproperty.atom == XA_WM_TRANSIENT_FOR ||
                    event.xproperty.atom == XA_WM_HINTS || event.xproperty.atom == atom("WM_CLIENT_LEADER") ||
                    event.xproperty.atom == atom("_NET_WM_WINDOW_TYPE")) {
                    const bool passive = window->passive();
                    if (!read_window_relationship(*window, event.xproperty.atom)) return true;
                    refresh_relationships();
                    bind_placement(*window, false);
                    if (passive != window->passive() || window->fullscreen || window->placement != Placement::Floating)
                        place(*window, window->placement, window->fullscreen);
                    sync_family(*window);
                    return true;
                }
            }
            break;
        }
        case ClientMessage: {
            const auto &message = event.xclient;
            if (message.message_type == atom("_NET_STARTUP_INFO_BEGIN") ||
                message.message_type == atom("_NET_STARTUP_INFO")) {
                startup_message(message);
                return true;
            }
            if (message.window == root_ && message.format == 32) {
                if (message.message_type == atom("_NET_CURRENT_DESKTOP")) {
                    switch_workspace(static_cast<uint32_t>(message.data.l[0]));
                    return true;
                }
                // Fixed four-workspace policy: pagers cannot resize the grid.
                if (message.message_type == atom("_NET_NUMBER_OF_DESKTOPS")) return true;
            }
            if (message.window == root_ && message.format == 32 &&
                message.message_type == atom("_NET_SHOWING_DESKTOP")) {
                if (message.data.l[0] == 0 || message.data.l[0] == 1)
                    set_showing_desktop(message.data.l[0] == 1);
                return true;
            }
            if (message.window == root_ && message.format == 32 && message.message_type == atom("WM_PROTOCOLS") &&
                static_cast<Atom>(message.data.l[0]) == atom("_NET_WM_PING")) {
                const Window id = static_cast<uint32_t>(message.data.l[2]);
                auto *client = find(id);
                if (client && client->client == id && client->close_watch.ping_time &&
                    client->close_watch.ping_time == static_cast<uint32_t>(message.data.l[1]))
                    client->close_watch = {};
                return true;
            }
            auto *window = find(message.window);
            if (message.format == 32 && message.message_type == atom("_NET_REQUEST_FRAME_EXTENTS")) {
                if (window) {
                    if (message.window == window->client) publish_extents(window->client, window->extents);
                } else if (message.window && message.window != root_ && message.window != check_window_) {
                    XWindowAttributes attributes{};
                    if (!XGetWindowAttributes(display_, message.window, &attributes) ||
                        attributes.c_class != InputOutput || attributes.override_redirect || attributes.root != root_)
                        return true;
                    ClientWindow pending;
                    pending.client = message.window;
                    read_window_relationship(pending);
                    read_normal_hints(pending);
                    pending.owner = find(pending.transient_for_id);
                    const auto states = read_atoms(pending.client, atom("_NET_WM_STATE"));
                    pending.modal = std::find(states.begin(), states.end(), atom("_NET_WM_STATE_MODAL")) != states.end();
                    pending.fullscreen = (capabilities(pending) & CanFullscreen) &&
                        std::find(states.begin(), states.end(), atom("_NET_WM_STATE_FULLSCREEN")) != states.end();
                    publish_extents(pending.client, frame_extents(pending));
                }
                return true;
            }
            if (message.message_type == atom("_NET_WM_DESKTOP") && message.format == 32 &&
                panels_.count(message.window)) {
                const unsigned long desktop = static_cast<uint32_t>(message.data.l[0]);
                if (desktop == UINT32_MAX || desktop < workspace_count)
                    XChangeProperty(display_, message.window, message.message_type, XA_CARDINAL, 32,
                                    PropModeReplace, reinterpret_cast<const unsigned char *>(&desktop), 1);
                return true;
            }
            if (!window || message.window != window->client || message.format != 32) break;
            if (message.message_type == atom("_NET_WM_DESKTOP")) {
                const auto desktop = static_cast<uint32_t>(message.data.l[0]);
                if (desktop == UINT32_MAX) move_family(*window, std::nullopt);
                else move_family(*window, desktop);
                return true;
            }
            if (message.message_type == atom("_NET_MOVERESIZE_WINDOW")) {
                if (message.window == window->client) moveresize_window(*window, message.data.l);
                return true;
            }
            if (message.message_type == atom("_NET_WM_MOVERESIZE")) {
                if (message.window != window->client) return true;
                const auto *data = message.data.l;
                const long direction = data[2];
                if (direction == 11) {
                    if (drag_.window == window) finish_drag(true);
                    return true;
                }
                if (window != focused_ || direction < 0 || direction > 10) return true;
                // EWMH: clockwise from top left, move, keyboard size, keyboard move.
                static constexpr Point edges[] = {{-1,-1}, {0,-1}, {1,-1}, {1,0}, {1,1}, {0,1},
                                                  {-1,1}, {-1,0}, {}, {1,1}, {}};
                if (direction >= 9) begin_drag(*window, {}, edges[direction], 0, true);
                else if (data[3] >= 0 && data[3] <= 255 && data[0] >= -32768 && data[0] <= 32767 &&
                         data[1] >= -32768 && data[1] <= 32767) {
                    Point start{static_cast<int>(data[0]), static_cast<int>(data[1])};
                    begin_drag(*window, start, edges[direction], data[3], false);
                }
                return true;
            }
            if (message.message_type == atom("_NET_ACTIVE_WINDOW")) {
                if (message.window != window->client) return true;
                if (!request_activation(*window, message.data.l[0], static_cast<uint32_t>(message.data.l[1]),
                                        static_cast<uint32_t>(message.data.l[2]))) set_attention(*window, true);
            }
            else if (message.message_type == atom("_NET_RESTACK_WINDOW")) {
                if (window->allows(CanLayer)) restack(*window, static_cast<uint32_t>(message.data.l[1]), message.data.l[2]);
            }
            else if (message.message_type == atom("_NET_CLOSE_WINDOW")) close_window(window, message.data.l[0]);
            else if (message.message_type == atom("WM_CHANGE_STATE") && message.data.l[0] == IconicState)
                minimize_window(window);
            else if (message.message_type == atom("_NET_WM_STATE")) {
                if (message.window == window->client)
                    apply_state(*window, message.data.l[0], {static_cast<uint32_t>(message.data.l[1]),
                                                             static_cast<uint32_t>(message.data.l[2])}, false);
            } else break;
            return true;
        }
        case Expose: {
            if (switcher_.overlay && event.xexpose.window == switcher_.overlay) {
                if (!event.xexpose.count) paint_switcher();
                return true;
            }
            auto *window = find(event.xexpose.window);
            if (window && window->frame == event.xexpose.window) {
                if (event.xexpose.count == 0) paint_frame(*window);
                return true;
            }
            break;
        }
        case ButtonPress: {
            if (switcher_.overlay) finish_switcher();
            if (drag_.window) {
                if (drag_.keyboard) finish_drag(event.xbutton.button == Button3);
                return true;
            }
            auto *window = find(event.xbutton.window);
            if (!window && event.xbutton.window == root_) window = find(event.xbutton.subwindow);
            if (!window) break;
            if (!window->on_workspace(workspace_) || window->minimized || desktop_.showing) {
                XAllowEvents(display_, AsyncPointer, event.xbutton.time);
                return true;
            }
            auto *target = focus_target(window);
            if (target != window) {
                XAllowEvents(display_, AsyncPointer, event.xbutton.time);
                activate_window(target, event.xbutton.time);
                return true;
            }
            activate_window(window, event.xbutton.time);
            if (event.xbutton.window == root_ && (event.xbutton.state & Mod1Mask)) {
                start_drag(*window, event.xbutton, event.xbutton.button == Button3);
                return true;
            }
            if (event.xbutton.window == window->client) {
                XAllowEvents(display_, ReplayPointer, event.xbutton.time);
                XFlush(display_);
                return true;
            }
            if (event.xbutton.button != Button1) return true;
            const int border = border_thickness(*window);
            const int bar = title_height(*window);
            const int rel_x = event.xbutton.x - border;
            const int rel_y = event.xbutton.y - border;
            const int from_right = window->geometry.width - rel_x;
            if (rel_y >= 0 && rel_y < bar && from_right > 0 && from_right <= ui_px(102)) {
                if (from_right <= ui_px(34)) close_window(window, event.xbutton.time);
                else if (from_right <= ui_px(68))
                    request_placement(*window, shows_restore(window->placement) ? Placement::Floating : Placement::Maximized);
                else minimize_window(window);
            } else if (rel_y < 0 || rel_y >= bar || event.xbutton.x < border ||
                       event.xbutton.x >= border + window->geometry.width ||
                       event.xbutton.y >= border + bar + window->geometry.height) {
                start_drag(*window, event.xbutton, true);
            } else {
                start_drag(*window, event.xbutton, false);
            }
            return true;
        }
        case MotionNotify: {
            if (!drag_.window) break;
            drag_.time = event.xmotion.time;
            if (!drag_.keyboard) update_drag(Point{event.xmotion.x_root, event.xmotion.y_root} - drag_.start);
            return true;
        }
        case ButtonRelease: {
            if (!drag_.window) break;
            if (drag_.button && event.xbutton.button != drag_.button) return true;
            drag_.time = event.xbutton.time;
            auto &window = *drag_.window;
            const Point pointer{event.xbutton.x_root, event.xbutton.y_root};
            if (!drag_.keyboard && drag_.edges == Point{}) {
                if (pointer == drag_.start) {
                    finish_drag(true);
                    return true;
                }
                const auto target = drop_placement(pointer, area_for(window));
                if (target != Placement::Floating && window.allows(placement_action(target))) {
                    // Motion updated the live floating position. Restore the
                    // pre-grab snapshot without displaying an intermediate frame.
                    window.saved = drag_.saved;
                    window.saved_extents = drag_.saved_extents;
                    finish_drag(false);
                    request_placement(window, target);
                    return true;
                }
            }
            if (!drag_.keyboard) update_drag(pointer - drag_.start);
            finish_drag(false);
            return true;
        }
        case KeyPress:
        case KeyRelease: {
            if (event.xany.send_event || event.xkey.window != root_) break;
            using Shortcuts::Action;
            auto key = XLookupKeysym(const_cast<XKeyEvent *>(&event.xkey), 0);
            const unsigned mods = event.xkey.state & 0xff;
            auto found = grabs_.find({event.xkey.keycode, mods});
            auto *binding = found == grabs_.end() || found->second >= std::size(Shortcuts::definitions)
                ? nullptr : &Shortcuts::definitions[found->second];
            if (switcher_.overlay) {
                if (event.type == KeyPress) {
                    if (key == XK_Escape) finish_switcher();
                    else if (binding && (binding->action == Action::Next || binding->action == Action::Previous))
                        cycle_switcher(binding->action == Action::Previous, event.xkey.time);
                } else if (!modifiers_held(display_, root_, switch_mask_)) finish_switcher(event.xkey.time);
                return true;
            }
            if (drag_.window) {
                drag_.time = event.xkey.time;
                if (event.type == KeyPress) drag_key(key, event.xkey.state);
                return true;
            }
            if (key == XK_Super_L || key == XK_Super_R) {
                if (event.type == KeyPress && !super_pressed_ && found != grabs_.end() && !binding) {
                    direction_held_.fill(false);
                    super_pressed_ = true;
                    super_alone_ = true;
                } else if (event.type == KeyRelease && super_pressed_) {
                    direction_held_.fill(false);
                    super_pressed_ = false;
                    if (super_alone_ && on_toggle_app_menu) on_toggle_app_menu();
                    super_alone_ = false;
                }
                return true;
            }
            if (event.type == KeyPress) super_alone_ = false;
            if (!binding) break;
            const auto index = binding->index;
            const auto time = event.xkey.time;
            if (event.type == KeyRelease) {
                if (binding->action == Action::Desktop) desktop_key_release_ = time;
                if (binding->action == Action::ToggleAbove) layer_key_release_ = time;
                if (binding->action == Action::Direction) {
                    direction_held_[index] = false;
                    direction_key_release_[index] = time;
                }
                if (binding->action == Action::Send) workspace_key_release_[index] = time;
                return true;
            }
            switch (binding->action) {
            case Action::Next:
            case Action::Previous:
                switch_mask_ = mods & ~(ShiftMask | lock_mask_);
                super_pressed_ = false;
                direction_held_.fill(false);
                cycle_switcher(binding->action == Action::Previous, time);
                break;
            case Action::Workspace: switch_workspace(index); break;
            case Action::Send:
                if (focused_ && time != workspace_key_release_[index]) move_family(*focused_, index);
                break;
            case Action::Desktop:
                if (time != desktop_key_release_) set_showing_desktop(!desktop_.showing);
                break;
            case Action::Corner:
                if (focused_ && focused_->placement != corners[index]) request_placement(*focused_, corners[index]);
                break;
            case Action::ToggleAbove:
                if (focused_ && time != layer_key_release_)
                    apply_state(*focused_, 2, {atom("_NET_WM_STATE_ABOVE")}, false);
                break;
            case Action::Direction: {
                if (!focused_ || direction_held_[index] || direction_key_release_[index] == time) break;
                direction_held_[index] = super_pressed_;
                const KeySym direction = XK_Left + index;
                if (focused_->fullscreen && direction == XK_Down) request_placement(*focused_, Placement::Floating);
                else request_placement(*focused_, directional_placement(focused_->placement, direction, direction_held_));
                break;
            }
            case Action::Launch: if (on_quick_launch) on_quick_launch(shortcuts_.apps[index]); break;
            case Action::Menu: if (on_toggle_app_menu) on_toggle_app_menu(); break;
            case Action::Documents: if (on_pick_documents) on_pick_documents(); break;
            case Action::Close: if (!on_close_popup || !on_close_popup()) close_window(focused_, time); break;
            case Action::Move:
            case Action::Resize:
                if (focused_) begin_drag(*focused_, {}, binding->action == Action::Resize ? Point{1, 1} : Point{}, 0, true);
                break;
            case Action::Minimize: minimize_window(focused_); break;
            case Action::Logout: if (on_session_exit_requested) on_session_exit_requested(); break;
            }
            return true;
        }
    }
    return false;
}

} // namespace SzpontDesktop
