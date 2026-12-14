/*
 * Szpont Experience X11 window manager
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include "WindowManager.hpp"
#include "RoundedShape.hpp"
#include <SzpontUI/Gfx/Artwork.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace SzpontDesktop {
using SzpontUI::Rect;
using SzpontUI::Size;
using SzpontUI::Point;
using SzpontUI::Symbol;
using SzpontUI::ui_px;

namespace {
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
}

WindowManager::WindowManager(Display *display, int screen, Window root)
    : display_(display), screen_(screen), root_(root),
      size_(DisplayWidth(display, screen), DisplayHeight(display, screen)),
      workarea_(0, 0, size_.width, size_.height) {}

WindowManager::~WindowManager() {
    XUngrabKeyboard(display_, CurrentTime);
    XUngrabPointer(display_, CurrentTime);
    XUngrabKey(display_, AnyKey, AnyModifier, root_);
    XUngrabButton(display_, AnyButton, AnyModifier, root_);
    while (!clients_.empty()) remove(*clients_.back(), false);
    if (check_window_) {
        for (const char *name : {"_NET_SUPPORTED", "_NET_SUPPORTING_WM_CHECK", "_NET_CLIENT_LIST",
                                 "_NET_ACTIVE_WINDOW", "_NET_WORKAREA", "_NET_NUMBER_OF_DESKTOPS",
                                 "_NET_CURRENT_DESKTOP"}) {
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

bool WindowManager::initialize() {
    XSync(display_, False);
    redirect_error = 0;
    auto previous = XSetErrorHandler(claim_error);
    XSelectInput(display_, root_, SubstructureRedirectMask | SubstructureNotifyMask | StructureNotifyMask);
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
    check_window_ = XCreateSimpleWindow(display_, root_, -1, -1, 1, 1, 0, 0, 0);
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
                             "_NET_ACTIVE_WINDOW", "_NET_WORKAREA", "_NET_NUMBER_OF_DESKTOPS",
                             "_NET_CURRENT_DESKTOP", "_NET_WM_STATE", "_NET_WM_STATE_MAXIMIZED_VERT",
                             "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_HIDDEN",
                             "_NET_WM_STATE_FULLSCREEN", "_NET_CLOSE_WINDOW", "_NET_WM_NAME"}) {
        supported.push_back(atom(item));
    }
    XChangeProperty(display_, root_, atom("_NET_SUPPORTED"), XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(supported.data()), supported.size());
    const unsigned long one = 1, zero = 0;
    XChangeProperty(display_, root_, atom("_NET_NUMBER_OF_DESKTOPS"), XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(&one), 1);
    XChangeProperty(display_, root_, atom("_NET_CURRENT_DESKTOP"), XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(&zero), 1);

    for (auto key : {XK_1, XK_2, XK_3, XK_4, XK_q, XK_w, XK_F4, XK_Tab, XK_F1, XK_space, XK_m}) {
        auto code = XKeysymToKeycode(display_, key);
        if (!code) continue;
        for (unsigned int noise : {0, LockMask, Mod2Mask, LockMask | Mod2Mask}) {
            XGrabKey(display_, code, Mod1Mask | noise, root_, False, GrabModeAsync, GrabModeAsync);
        }
    }
    for (auto key : {XK_Super_L, XK_Super_R, XK_Left, XK_Right, XK_Up, XK_Down}) {
        auto code = XKeysymToKeycode(display_, key);
        if (!code) continue;
        if (key == XK_Super_L || key == XK_Super_R) {
            XGrabKey(display_, code, AnyModifier, root_, False, GrabModeAsync, GrabModeAsync);
        } else {
            for (unsigned int noise : {0, LockMask, Mod2Mask, LockMask | Mod2Mask})
                XGrabKey(display_, code, Mod4Mask | noise, root_, False, GrabModeAsync, GrabModeAsync);
        }
    }
    for (unsigned int noise : {0, LockMask, Mod2Mask, LockMask | Mod2Mask}) {
        for (auto button : {Button1, Button3}) {
            XGrabButton(display_, button, Mod1Mask | noise, root_, False, ButtonPressMask,
                        GrabModeAsync, GrabModeAsync, None, None);
        }
    }
    XSelectInput(display_, check_window_, PropertyChangeMask);

    Window root, parent, *children = nullptr;
    unsigned int count = 0;
    if (XQueryTree(display_, root_, &root, &parent, &children, &count)) {
        for (unsigned int i = 0; i < count; ++i) {
            XWindowAttributes attributes{};
            if (children[i] != check_window_ && XGetWindowAttributes(display_, children[i], &attributes) &&
                attributes.map_state == IsViewable && !attributes.override_redirect)
                activate_window(manage(children[i]));
        }
    }
    if (children) XFree(children);
    refresh_properties();
    return true;
}

void WindowManager::update_layout(Size size, Rect workarea, const DesktopConfig &config) {
    size_ = size;
    workarea_ = workarea;
    config_ = config;
    const unsigned long area[] = {static_cast<unsigned long>(workarea.x),
                                  static_cast<unsigned long>(workarea.y),
                                  static_cast<unsigned long>(workarea.width),
                                  static_cast<unsigned long>(workarea.height)};
    XChangeProperty(display_, root_, atom("_NET_WORKAREA"), XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(area), 4);
    for (auto &entry : clients_) {
        if (entry->placement == Placement::Floating) {
            auto geometry = entry->geometry;
            geometry.x = std::clamp(geometry.x, workarea_.x, std::max(workarea_.x, workarea_.right() - ui_px(100)));
            geometry.y = std::clamp(geometry.y, workarea_.y, std::max(workarea_.y, workarea_.bottom() - title_height(*entry)));
            configure(*entry, geometry);
        } else {
            place(*entry, entry->placement);
        }
    }
    XFlush(display_);
}

ClientWindow *WindowManager::find(Window id) const {
    for (auto &entry : clients_)
        if (entry->client == id || entry->frame == id) return entry.get();
    return nullptr;
}

void WindowManager::read_identity(ClientWindow &window) {
    XClassHint hint{};
    if (XGetClassHint(display_, window.client, &hint)) {
        if (hint.res_class && *hint.res_class) window.app_id = hint.res_class;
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

ClientWindow *WindowManager::manage(Window id) {
    if (id == root_ || id == check_window_) return nullptr;
    if (auto *existing = find(id)) return existing;
    XWindowAttributes attributes{};
    if (!XGetWindowAttributes(display_, id, &attributes) || attributes.override_redirect ||
        attributes.c_class != InputOutput) return nullptr;

    auto entry = std::make_unique<ClientWindow>();
    entry->client = id;
    read_identity(*entry);
    const auto &theme = SzpontUI::current_theme();
    const int border = border_thickness(*entry);
    const int bar = title_height(*entry);
    int width = std::min(attributes.width, std::max(80, workarea_.width - 2 * border));
    int height = std::min(attributes.height, std::max(55, workarea_.height - bar - 2 * border));
    int offset = ui_px(16) * (static_cast<int>(clients_.size()) % 6);
    int max_x = std::max(workarea_.x, workarea_.right() - width - 2 * border);
    int max_y = std::max(workarea_.y, workarea_.bottom() - height - bar - 2 * border);
    int x = std::min(max_x, std::max(workarea_.x, attributes.x) + offset);
    int y = std::min(max_y, std::max(workarea_.y, attributes.y - bar) + offset);
    entry->frame = XCreateSimpleWindow(display_, root_, x, y, width + 2 * border, height + bar + 2 * border,
                                       0, 0, pixel(theme.surface()));
    XSelectInput(display_, entry->frame, ExposureMask | ButtonPressMask | ButtonReleaseMask |
                 PointerMotionMask | SubstructureRedirectMask | SubstructureNotifyMask);
    XSelectInput(display_, id, PropertyChangeMask);
    XAddToSaveSet(display_, id);
    XSetWindowBorderWidth(display_, id, 0);
    XReparentWindow(display_, id, entry->frame, border, border + bar);
    auto *client = entry.get();
    clients_.push_back(std::move(entry));
    configure(*client, {x, y, width, height});
    XMapWindow(display_, id);
    XMapWindow(display_, client->frame);
    publish_state(*client);
    return client;
}

int WindowManager::title_height(const ClientWindow &window) const {
    return window.placement == Placement::Fullscreen ? 0 : ui_px(36);
}

int WindowManager::border_thickness(const ClientWindow &window) const {
    return window.placement == Placement::Fullscreen ? 0 : std::max(0, config_.border_width);
}

void WindowManager::configure(ClientWindow &window, Rect geometry) {
    const int bar = title_height(window);
    const int border = border_thickness(window);
    geometry.width = std::max(1, geometry.width);
    geometry.height = std::max(1, geometry.height);
    window.geometry = geometry;
    const int frame_w = geometry.width + 2 * border;
    const int frame_h = geometry.height + bar + 2 * border;
    XSetWindowBorderWidth(display_, window.frame, 0);
    XMoveResizeWindow(display_, window.frame, geometry.x, geometry.y, frame_w, frame_h);
    XMoveResizeWindow(display_, window.client, border, border + bar, geometry.width, geometry.height);
    if (shape_) {
        if (window.placement == Placement::Floating && config_.window_radius > 0) {
            int r = std::min({ui_px(config_.window_radius), frame_w / 2, frame_h / 2});
            apply_rounded_shape(display_, window.frame, frame_w, frame_h, r, true, true);
            int client_r = std::max(0, r - border);
            apply_rounded_shape(display_, window.client, geometry.width, geometry.height, client_r, false, true);
        } else {
            XShapeCombineMask(display_, window.frame, ShapeBounding, 0, 0, None, ShapeSet);
            XShapeCombineMask(display_, window.client, ShapeBounding, 0, 0, None, ShapeSet);
        }
    }
    XEvent event{};
    event.xconfigure.type = ConfigureNotify;
    event.xconfigure.display = display_;
    event.xconfigure.event = event.xconfigure.window = window.client;
    event.xconfigure.x = geometry.x + border;
    event.xconfigure.y = geometry.y + border + bar;
    event.xconfigure.width = geometry.width;
    event.xconfigure.height = geometry.height;
    XSendEvent(display_, window.client, False, StructureNotifyMask, &event);
    paint_frame(window);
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

    auto blit = [&](const SzpontUI::BitmapSurface &buf, int dst_x, int dst_y) {
        if (buf.width() <= 0 || buf.height() <= 0) return;
        XImage *image = XCreateImage(display_, DefaultVisual(display_, screen_), DefaultDepth(display_, screen_),
                                      ZPixmap, 0, reinterpret_cast<char *>(const_cast<uint32_t *>(buf.pixels())),
                                      buf.width(), buf.height(), 32, buf.width() * 4);
        if (!image) return;
        XPutImage(display_, window.frame, gc_, image, 0, 0, dst_x, dst_y, buf.width(), buf.height());
        image->data = nullptr;
        XDestroyImage(image);
    };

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
            window.placement == Placement::Maximized ? Symbol::Restore : Symbol::Maximize,
            Symbol::Minimize
        };
        for (int i = 0; i < 3; ++i) {
            int left = border + width - (i + 1) * cell;
            SzpontUI::draw_symbol(painter, controls[i], {left + offset, border + (bar - icon) / 2, icon, icon},
                                 i == 0 && active ? theme.danger() : theme.text_secondary());
        }
        painter.push_clip({border + ui_px(10), border, std::max(0, width - cell * 3 - ui_px(18)), bar});
        painter.draw_text({border + ui_px(12), border, std::max(0, width - cell * 3 - ui_px(18)), bar},
                          window.title, theme.default_font(),
                          active ? theme.text_primary() : theme.text_secondary());
        painter.pop_clip();
        blit(buffer, 0, 0);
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
    if (window.placement == Placement::Maximized) {
        states.push_back(atom("_NET_WM_STATE_MAXIMIZED_VERT"));
        states.push_back(atom("_NET_WM_STATE_MAXIMIZED_HORZ"));
    }
    if (window.placement == Placement::Fullscreen) states.push_back(atom("_NET_WM_STATE_FULLSCREEN"));
    XChangeProperty(display_, window.client, atom("_NET_WM_STATE"), XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(states.data()), states.size());
    Atom state = atom("WM_STATE");
    const unsigned long data[] = {static_cast<unsigned long>(window.minimized ? IconicState : NormalState), None};
    XChangeProperty(display_, window.client, state, state, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(data), 2);
}

void WindowManager::refresh_properties() {
    std::vector<Window> ids;
    for (const auto &client : clients_) ids.push_back(client->client);
    XChangeProperty(display_, root_, atom("_NET_CLIENT_LIST"), XA_WINDOW, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(ids.data()), ids.size());
    Window active = focused_ ? focused_->client : None;
    XChangeProperty(display_, root_, atom("_NET_ACTIVE_WINDOW"), XA_WINDOW, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(&active), 1);
    if (on_windows_changed) on_windows_changed();
}

void WindowManager::place(ClientWindow &window, Placement placement) {
    if (window.placement == Placement::Floating && placement != Placement::Floating)
        window.saved = window.geometry;
    auto previous = window.placement;
    window.placement = placement;
    Rect geometry = workarea_;
    if (placement == Placement::Floating)
        geometry = previous == Placement::Floating ? window.geometry : window.saved;
    else if (placement == Placement::Fullscreen)
        geometry = {0, 0, size_.width, size_.height};
    else {
        if (placement == Placement::Left || placement == Placement::Right) {
            int left_width = geometry.width / 2;
            if (placement == Placement::Right) geometry.x += left_width;
            geometry.width = placement == Placement::Left ? left_width : geometry.width - left_width;
        }
        geometry.width -= border_thickness(window) * 2;
        geometry.height -= border_thickness(window) * 2 + title_height(window);
    }
    configure(window, geometry);
    publish_state(window);
    XFlush(display_);
}

void WindowManager::activate_window(ClientWindow *window) {
    if (!window) return;
    if (window->minimized) {
        window->minimized = false;
        XMapWindow(display_, window->frame);
        publish_state(*window);
    }
    auto *previous = focused_;
    if (previous && previous != window) {
        XGrabButton(display_, AnyButton, AnyModifier, previous->client, False, ButtonPressMask,
                    GrabModeSync, GrabModeAsync, None, None);
    }
    focused_ = window;
    XUngrabButton(display_, AnyButton, AnyModifier, window->client);
    if (previous && previous != window) paint_frame(*previous);
    paint_frame(*window);
    recent_.erase(std::remove(recent_.begin(), recent_.end(), window), recent_.end());
    recent_.insert(recent_.begin(), window);
    XRaiseWindow(display_, window->frame);

    XWMHints *hints = XGetWMHints(display_, window->client);
    bool direct_focus = !hints || !(hints->flags & InputHint) || hints->input;
    if (hints) XFree(hints);
    if (direct_focus) XSetInputFocus(display_, window->client, RevertToPointerRoot, CurrentTime);
    Atom *list = nullptr;
    int count = 0;
    if (XGetWMProtocols(display_, window->client, &list, &count)) {
        Atom take_focus = atom("WM_TAKE_FOCUS");
        if (std::find(list, list + count, take_focus) != list + count) {
            XEvent event{};
            event.xclient = {ClientMessage, 0, True, display_, window->client, atom("WM_PROTOCOLS"), 32, {}};
            event.xclient.data.l[0] = take_focus;
            event.xclient.data.l[1] = CurrentTime;
            XSendEvent(display_, window->client, False, NoEventMask, &event);
        }
        if (list) XFree(list);
    }
    refresh_properties();
    XFlush(display_);
}

void WindowManager::focus_previous() {
    auto item = std::find_if(recent_.begin(), recent_.end(),
                             [](auto *window) { return !window->minimized; });
    if (item != recent_.end()) activate_window(*item);
    else {
        XSetInputFocus(display_, root_, RevertToPointerRoot, CurrentTime);
        refresh_properties();
    }
}

void WindowManager::minimize_window(ClientWindow *window) {
    if (!window || window->minimized) return;
    window->minimized = true;
    publish_state(*window);
    XUnmapWindow(display_, window->frame);
    if (focused_ == window) {
        focused_ = nullptr;
        XGrabButton(display_, AnyButton, AnyModifier, window->client, False, ButtonPressMask,
                    GrabModeSync, GrabModeAsync, None, None);
        focus_previous();
    } else refresh_properties();
}

void WindowManager::close_window(ClientWindow *window) {
    if (!window) return;
    Atom *protocols = nullptr;
    int count = 0;
    Atom close = atom("WM_DELETE_WINDOW");
    bool supported = false;
    if (XGetWMProtocols(display_, window->client, &protocols, &count)) {
        supported = std::find(protocols, protocols + count, close) != protocols + count;
        if (protocols) XFree(protocols);
    }
    if (supported) {
        XEvent event{};
        event.xclient = {ClientMessage, 0, True, display_, window->client, atom("WM_PROTOCOLS"), 32, {}};
        event.xclient.data.l[0] = close;
        event.xclient.data.l[1] = CurrentTime;
        XSendEvent(display_, window->client, False, NoEventMask, &event);
    } else XKillClient(display_, window->client);
    XFlush(display_);
}

void WindowManager::remove(ClientWindow &window, bool destroyed) {
    if (dragging_ == &window) {
        XUngrabPointer(display_, CurrentTime);
        dragging_ = nullptr;
    }
    const bool active = focused_ == &window;
    if (active) focused_ = nullptr;
    recent_.erase(std::remove(recent_.begin(), recent_.end(), &window), recent_.end());
    if (!destroyed) {
        XUngrabButton(display_, AnyButton, AnyModifier, window.client);
        XReparentWindow(display_, window.client, root_, window.geometry.x, window.geometry.y);
        XRemoveFromSaveSet(display_, window.client);
        XDeleteProperty(display_, window.client, atom("WM_STATE"));
    }
    XDestroyWindow(display_, window.frame);
    clients_.erase(std::find_if(clients_.begin(), clients_.end(), [&](const auto &item) {
        return item.get() == &window;
    }));
    if (active) focus_previous();
    else refresh_properties();
}

void WindowManager::start_drag(ClientWindow &window, const XButtonEvent &event, bool resize) {
    if (window.placement == Placement::Fullscreen) return;
    int delta = event.x_root - window.geometry.x;
    if (window.placement != Placement::Floating) {
        place(window, Placement::Floating);
        if (!resize) {
            window.geometry.x = event.x_root - std::clamp(delta, 8, std::max(8, window.geometry.width - 30));
            window.geometry.y = std::max(workarea_.y, event.y_root - ui_px(15));
            XMoveWindow(display_, window.frame, window.geometry.x, window.geometry.y);
        }
    }
    if (XGrabPointer(display_, root_, False, ButtonReleaseMask | PointerMotionMask, GrabModeAsync,
                     GrabModeAsync, None, None, CurrentTime) != GrabSuccess) return;
    dragging_ = &window;
    resizing_ = resize;
    drag_start_ = {event.x_root, event.y_root};
    drag_origin_ = window.geometry;
}

bool WindowManager::handle_event(const XEvent &event) {
    switch (event.type) {
        case MapRequest: {
            auto *window = manage(event.xmaprequest.window);
            if (window) activate_window(window);
            else XMapWindow(display_, event.xmaprequest.window);
            return true;
        }
        case ConfigureRequest: {
            const auto &request = event.xconfigurerequest;
            auto *window = find(request.window);
            if (!window) {
                XWindowChanges changes{request.x, request.y, request.width, request.height,
                                       request.border_width, request.above, request.detail};
                XConfigureWindow(display_, request.window, request.value_mask, &changes);
            } else if (window->placement == Placement::Floating) {
                auto bounds = window->geometry;
                if (request.value_mask & CWWidth) bounds.width = request.width;
                if (request.value_mask & CWHeight) bounds.height = request.height;
                if (request.value_mask & CWX) bounds.x = request.x;
                if (request.value_mask & CWY) bounds.y = std::max(workarea_.y, request.y - title_height(*window) - border_thickness(*window));
                configure(*window, bounds);
            } else configure(*window, window->geometry);
            return true;
        }
        case DestroyNotify: {
            if (auto *window = find(event.xdestroywindow.window)) {
                if (event.xdestroywindow.window == window->client) remove(*window, true);
                return true;
            }
            break;
        }
        case UnmapNotify: {
            if (auto *window = find(event.xunmap.window)) {
                if (event.xunmap.window == window->client && event.xunmap.event == window->frame)
                    remove(*window, false);
                return true;
            }
            break;
        }
        case PropertyNotify: {
            if (auto *window = find(event.xproperty.window)) {
                if (event.xproperty.atom == XA_WM_NAME || event.xproperty.atom == XA_WM_CLASS ||
                    event.xproperty.atom == atom("_NET_WM_NAME")) {
                    read_identity(*window);
                    paint_frame(*window);
                    if (on_windows_changed) on_windows_changed();
                }
            }
            break;
        }
        case ClientMessage: {
            const auto &message = event.xclient;
            auto *window = find(message.window);
            if (!window || message.format != 32) break;
            if (message.message_type == atom("_NET_ACTIVE_WINDOW")) activate_window(window);
            else if (message.message_type == atom("_NET_CLOSE_WINDOW")) close_window(window);
            else if (message.message_type == atom("WM_CHANGE_STATE") && message.data.l[0] == IconicState)
                minimize_window(window);
            else if (message.message_type == atom("_NET_WM_STATE")) {
                if (message.data.l[0] < 0 || message.data.l[0] > 2) break;
                auto state = [&](const char *name) {
                    auto id = static_cast<long>(atom(name));
                    return message.data.l[1] == id || message.data.l[2] == id;
                };
                Placement wanted;
                if (state("_NET_WM_STATE_FULLSCREEN")) wanted = Placement::Fullscreen;
                else if (state("_NET_WM_STATE_MAXIMIZED_VERT") && state("_NET_WM_STATE_MAXIMIZED_HORZ"))
                    wanted = Placement::Maximized;
                else break;
                bool enable = message.data.l[0] == 1 ||
                              (message.data.l[0] == 2 && window->placement != wanted);
                if (enable || window->placement == wanted)
                    place(*window, enable ? wanted : Placement::Floating);
            } else break;
            return true;
        }
        case Expose: {
            auto *window = find(event.xexpose.window);
            if (window && window->frame == event.xexpose.window) {
                if (event.xexpose.count == 0) paint_frame(*window);
                return true;
            }
            break;
        }
        case ButtonPress: {
            auto *window = find(event.xbutton.window);
            if (!window && event.xbutton.window == root_) window = find(event.xbutton.subwindow);
            if (!window) break;
            activate_window(window);
            if (event.xbutton.window == root_ && (event.xbutton.state & Mod1Mask)) {
                XUngrabPointer(display_, CurrentTime);
                start_drag(*window, event.xbutton, event.xbutton.button == Button3);
                return true;
            }
            if (event.xbutton.window == window->client) {
                XAllowEvents(display_, ReplayPointer, CurrentTime);
                return true;
            }
            if (event.xbutton.button != Button1) return true;
            const int border = border_thickness(*window);
            const int bar = title_height(*window);
            const int rel_x = event.xbutton.x - border;
            const int rel_y = event.xbutton.y - border;
            const int from_right = window->geometry.width - rel_x;
            if (rel_y >= 0 && rel_y < bar && from_right >= 0 && from_right <= ui_px(102)) {
                if (from_right <= ui_px(34)) close_window(window);
                else if (from_right <= ui_px(68))
                    place(*window, window->placement == Placement::Maximized ? Placement::Floating : Placement::Maximized);
                else minimize_window(window);
            } else if (rel_y >= bar || event.xbutton.x < border ||
                       event.xbutton.x >= border + window->geometry.width ||
                       event.xbutton.y >= border + bar + window->geometry.height) {
                start_drag(*window, event.xbutton, true);
            } else {
                start_drag(*window, event.xbutton, false);
            }
            return true;
        }
        case MotionNotify: {
            if (!dragging_) break;
            Point delta{event.xmotion.x_root - drag_start_.x, event.xmotion.y_root - drag_start_.y};
            if (resizing_) {
                configure(*dragging_, {drag_origin_.x, drag_origin_.y,
                                       std::max(ui_px(180), drag_origin_.width + delta.x),
                                       std::max(ui_px(90), drag_origin_.height + delta.y)});
            } else {
                dragging_->geometry.x = drag_origin_.x + delta.x;
                dragging_->geometry.y = std::clamp(drag_origin_.y + delta.y, workarea_.y,
                                                    std::max(workarea_.y, workarea_.bottom() - title_height(*dragging_)));
                XMoveWindow(display_, dragging_->frame, dragging_->geometry.x, dragging_->geometry.y);
            }
            return true;
        }
        case ButtonRelease: {
            if (!dragging_) break;
            XUngrabPointer(display_, CurrentTime);
            auto &window = *dragging_;
            dragging_ = nullptr;
            if (!resizing_) {
                if (event.xbutton.y_root <= workarea_.top() + ui_px(5)) place(window, Placement::Maximized);
                else if (event.xbutton.x_root <= workarea_.left() + ui_px(8)) place(window, Placement::Left);
                else if (event.xbutton.x_root >= workarea_.right() - ui_px(9)) place(window, Placement::Right);
                else configure(window, window.geometry);
            }
            return true;
        }
        case KeyPress:
        case KeyRelease: {
            auto key = XLookupKeysym(const_cast<XKeyEvent *>(&event.xkey), 0);
            if (key == XK_Super_L || key == XK_Super_R) {
                if (event.type == KeyPress && !super_pressed_) {
                    super_pressed_ = true;
                    super_alone_ = true;
                } else if (event.type == KeyRelease && super_pressed_) {
                    super_pressed_ = false;
                    if (super_alone_ && on_toggle_app_menu) on_toggle_app_menu();
                    super_alone_ = false;
                }
                return true;
            }
            if (event.type == KeyRelease) break;
            if (super_pressed_ || (event.xkey.state & Mod4Mask)) {
                super_alone_ = false;
                if (!focused_) return true;
                if (key == XK_Left) place(*focused_, Placement::Left);
                else if (key == XK_Right) place(*focused_, Placement::Right);
                else if (key == XK_Up) place(*focused_, Placement::Maximized);
                else if (key == XK_Down) place(*focused_, Placement::Floating);
                return true;
            }
            if (!(event.xkey.state & Mod1Mask)) break;
            if (key >= XK_1 && key <= XK_4 && on_quick_launch) on_quick_launch(key - XK_1);
            else if (key == XK_F1 || key == XK_space) { if (on_toggle_app_menu) on_toggle_app_menu(); }
            else if (key == XK_F4 || key == XK_w) close_window(focused_);
            else if (key == XK_m) minimize_window(focused_);
            else if (key == XK_q) { if (on_session_exit_requested) on_session_exit_requested(); }
            else if (key == XK_Tab) {
                if (recent_.size() > 1 && focused_ == recent_.front()) activate_window(recent_[1]);
                else if (!recent_.empty()) activate_window(recent_.front());
            } else break;
            return true;
        }
    }
    return false;
}

} // namespace SzpontDesktop
