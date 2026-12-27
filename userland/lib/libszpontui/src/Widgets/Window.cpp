#include <SzpontUI/Widgets/Window.hpp>
#include <SzpontUI/App/Application.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <X11/keysym.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <algorithm>

namespace SzpontUI {

Window::Window(Size size, std::string title)
    : Widget("Window"), title_(std::move(title)), backbuffer_(size.width, size.height) {
    bounds_ = Rect{0, 0, size.width, size.height};
    dirty_rect_ = bounds_;
    ui_scale_ = ui_px(100);

    if (auto app = Application::instance()) {
        backend_handle_ = app->backend().create_window(this, size, title_);
        app->register_window(this);
    }
}

Window::~Window() {
    if (auto app = Application::instance()) {
        app->unregister_window(this);
        if (backend_handle_) {
            app->backend().destroy_window(backend_handle_);
            backend_handle_ = nullptr;
        }
    }
}

void Window::set_title(const std::string &title) {
    title_ = title;
    if (auto app = Application::instance()) {
        if (backend_handle_) {
            app->backend().set_title(backend_handle_, title_);
        }
    }
}

void Window::show() {
    set_visible(true);
    if (auto app = Application::instance()) {
        if (backend_handle_) {
            app->backend().show_window(backend_handle_);
        }
    }
    invalidate_window(Rect{0, 0, bounds_.width, bounds_.height});
    render_and_present();
}

void Window::refresh_style() {
    const int next_scale = ui_px(100);
    if (!redirected_ && next_scale != ui_scale_) {
        auto &backend = X11Backend::instance();
        Size available = backend.screen_size();
        if (auto *display = backend.display()) {
            Atom type;
            int format;
            unsigned long count, remaining;
            unsigned char *data = nullptr;
            Atom property = static_cast<Atom>(backend.atom_net_workarea());
            if (property && XGetWindowProperty(display, backend.root_window(), property, 0, 4,
                                               False, XA_CARDINAL, &type, &format, &count, &remaining,
                                               &data) == Success && type == XA_CARDINAL && format == 32 &&
                count == 4 && data) {
                auto *workarea = reinterpret_cast<const unsigned long *>(data);
                available.width = std::min(available.width, static_cast<int>(workarea[2]));
                available.height = std::min(available.height, static_cast<int>(workarea[3]));
            }
            if (data) XFree(data);
        }
        Size next{std::min(std::max(1, available.width - ui_px(8)), width() * next_scale / ui_scale_),
                  std::min(std::max(1, available.height - ui_px(44)), height() * next_scale / ui_scale_)};
        ui_scale_ = next_scale;
        if (next != size()) { resize(next); return; }
    }
    ui_scale_ = next_scale;
    ResizeEvent event({width(), height()});
    on_resize(event);
}

void Window::set_app_id(const std::string &id) {
    if (backend_handle_) X11Backend::instance().set_app_id(backend_handle_, id);
}

bool Window::drag_files(const std::vector<std::string> &paths) {
    if (!X11Backend::instance().drag_files(backend_handle_, paths)) return false;
    captured_mouse_widget_ = nullptr;
    return true;
}

void Window::set_file_drop_handler(std::function<bool(const std::vector<std::string> &)> handler) {
    X11Backend::instance().set_file_drop_handler(backend_handle_, std::move(handler));
}

void Window::hide() {
    set_visible(false);
    if (auto app = Application::instance()) {
        if (backend_handle_) {
            app->backend().hide_window(backend_handle_);
        }
    }
}

void Window::close() {
    if (close_guard_ && !close_guard_()) return;
    on_close();
    if (backend_handle_) X11Backend::instance().save_clipboard(backend_handle_);
    hide();
    if (auto app = Application::instance()) {
        app->unregister_window(this);
    }
}

void Window::set_position(Point pos) {
    bounds_.x = pos.x;
    bounds_.y = pos.y;
    if (auto app = Application::instance()) {
        if (backend_handle_) {
            app->backend().set_position(backend_handle_, pos);
        }
    }
}

void Window::resize(Size size) {
    if (size.is_empty() || size == bounds_.size()) return;
    if (auto app = Application::instance()) {
        if (backend_handle_) app->backend().resize_window(backend_handle_, size);
    }
    ResizeEvent event(size);
    on_resize(event);
}

void Window::set_override_redirect(bool val) {
    redirected_ = val;
    if (auto app = Application::instance()) {
        if (backend_handle_) {
            app->backend().set_override_redirect(backend_handle_, val);
        }
    }
}

void Window::set_root_widget(std::shared_ptr<Widget> root) {
    if (root_widget_) {
        remove_child(root_widget_);
    }
    root_widget_ = root;
    if (root_widget_) {
        add_child(root_widget_);
        root_widget_->arrange(Rect{0, 0, bounds_.width, bounds_.height});
    }
    invalidate_window(bounds_);
}

void Window::invalidate_window(Rect dirty) {
    if (dirty.is_empty()) return;
    if (dirty_rect_.is_empty()) {
        dirty_rect_ = dirty;
    } else {
        dirty_rect_ = dirty_rect_.united(dirty);
    }
    dirty_rect_ = dirty_rect_.intersected(Rect{0, 0, bounds_.width, bounds_.height});
    needs_redraw_ = true;
}

void Window::render_and_present() {
    if (!needs_redraw_ || dirty_rect_.is_empty() || !is_visible()) return;

    Painter painter(backbuffer_);

    // Clip to dirty region
    painter.push_clip(dirty_rect_);

    // Paint window background or custom window drawing
    on_paint(painter);

    // Paint root layout and children
    if (root_widget_ && root_widget_->is_visible()) {
        root_widget_->paint(painter);
    } else {
        for (const auto &child_obj : children()) {
            if (auto child = std::dynamic_pointer_cast<Widget>(child_obj)) {
                child->paint(painter);
            }
        }
    }

    painter.pop_clip();

    // Present buffer to X11 display
    if (auto app = Application::instance()) {
        if (backend_handle_) {
            app->backend().present(backend_handle_, backbuffer_, dirty_rect_);
        }
    }

    dirty_rect_ = Rect{0, 0, 0, 0};
    needs_redraw_ = false;
}

void Window::release_input_targets(const Object *subtree) {
    auto removed = [subtree](const Object *target) {
        for (; target; target = target->parent()) {
            if (target == subtree) return true;
        }
        return false;
    };
    if (removed(hovered_widget_)) hovered_widget_ = nullptr;
    if (removed(captured_mouse_widget_)) captured_mouse_widget_ = nullptr;
    if (removed(focus_scope_)) focus_scope_ = nullptr;
    if (removed(focused_widget_)) set_focused_widget(nullptr);
}

void Window::set_focused_widget(Widget *w) {
    if (focused_widget_ == w) return;
    if (focused_widget_) {
        Event fo(EventType::LostFocus);
        focused_widget_->handle_event(fo);
    }
    focused_widget_ = w;
    if (focused_widget_) {
        Event fi(EventType::GainedFocus);
        focused_widget_->handle_event(fi);
    }
}

static void collect_focusable(Widget &widget, std::vector<Widget *> &result) {
    if (!widget.is_visible() || !widget.is_enabled()) return;
    if (widget.is_focusable()) result.push_back(&widget);
    for (const auto &child : widget.children()) {
        if (auto *control = dynamic_cast<Widget *>(child.get())) collect_focusable(*control, result);
    }
}

void Window::focus_next(bool reverse) {
    std::vector<Widget *> order;
    collect_focusable(focus_scope_ ? *focus_scope_ : *this, order);
    if (order.empty()) return;
    auto current = std::find(order.begin(), order.end(), focused_widget_);
    if (reverse) {
        if (current == order.begin() || current == order.end()) current = order.end();
        --current;
    } else if (current == order.end() || ++current == order.end()) {
        current = order.begin();
    }
    set_focused_widget(*current);
}

void Window::on_paint(Painter &painter) {
    painter.fill_rect(Rect{0, 0, bounds_.width, bounds_.height}, current_theme().background());
}

void Window::on_resize(ResizeEvent &event) {
    bounds_ = Rect{0, 0, event.width(), event.height()};
    backbuffer_.resize(event.width(), event.height());

    if (root_widget_) {
        root_widget_->arrange(bounds_);
    } else if (layout_) {
        layout_->arrange(bounds_);
    }

    invalidate_window(bounds_);
}

void Window::handle_backend_event(Event &event) {
    switch (event.type()) {
        case EventType::GainedFocus:
        case EventType::LostFocus:
            Widget::handle_event(event);
            break;
        case EventType::Paint: {
            auto &pe = static_cast<PaintEvent&>(event);
            invalidate_window(pe.dirty_rect());
            break;
        }
        case EventType::Resize: {
            auto &re = static_cast<ResizeEvent&>(event);
            on_resize(re);
            break;
        }
        case EventType::MouseMove: {
            auto &me = static_cast<MouseEvent&>(event);
            Point pt = me.pos();

            Widget *target = captured_mouse_widget_ ? captured_mouse_widget_ : child_at(pt);

            if (target != hovered_widget_) {
                if (hovered_widget_) {
                    MouseEvent le(EventType::MouseLeave, hovered_widget_->from_screen(pt));
                    hovered_widget_->handle_event(le);
                }
                hovered_widget_ = target;
                if (hovered_widget_) {
                    MouseEvent ee(EventType::MouseEnter, hovered_widget_->from_screen(pt));
                    hovered_widget_->handle_event(ee);
                }
            }

            if (target) {
                MouseEvent local_me(EventType::MouseMove, target->from_screen(pt), me.button(), me.modifiers());
                target->handle_event(local_me);
            } else {
                on_mouse_move(me);
            }
            break;
        }
        case EventType::MouseDown: {
            auto &me = static_cast<MouseEvent&>(event);
            Point pt = me.pos();
            Widget *target = child_at(pt);
            if (target) {
                if (target != hovered_widget_) {
                    if (hovered_widget_) {
                        MouseEvent leave(EventType::MouseLeave, hovered_widget_->from_screen(pt));
                        hovered_widget_->handle_event(leave);
                    }
                    hovered_widget_ = target;
                    MouseEvent enter(EventType::MouseEnter, target->from_screen(pt));
                    target->handle_event(enter);
                }
                if (target->is_focusable()) set_focused_widget(target);
                captured_mouse_widget_ = target;
                MouseEvent local_me(EventType::MouseDown, target->from_screen(pt), me.button(), me.modifiers());
                target->handle_event(local_me);
            } else {
                set_focused_widget(nullptr);
                on_mouse_down(me);
            }
            break;
        }
        case EventType::MouseUp: {
            auto &me = static_cast<MouseEvent&>(event);
            Point pt = me.pos();
            Widget *target = captured_mouse_widget_ ? captured_mouse_widget_ : child_at(pt);
            if (target) {
                MouseEvent local_me(EventType::MouseUp, target->from_screen(pt), me.button(), me.modifiers());
                target->handle_event(local_me);
            } else {
                on_mouse_up(me);
            }
            captured_mouse_widget_ = nullptr;
            break;
        }
        case EventType::MouseWheel: {
            auto &me = static_cast<MouseEvent&>(event);
            auto *target = child_at(me.pos());
            Object *cursor = target ? static_cast<Object *>(target) : static_cast<Object *>(this);
            while (cursor && cursor != this && !me.is_accepted()) {
                auto *parent = cursor->parent();
                if (auto *widget = dynamic_cast<Widget *>(cursor)) {
                    MouseEvent local(EventType::MouseWheel, widget->from_screen(me.pos()),
                                     me.button(), me.modifiers(), me.wheel());
                    widget->handle_event(local);
                    if (local.is_accepted()) me.accept();
                }
                cursor = parent;
            }
            if (!me.is_accepted()) on_mouse_wheel(me);
            break;
        }
        case EventType::KeyDown: {
            auto &key = static_cast<KeyEvent&>(event);
            if ((key.keysym() == XK_Tab || key.keysym() == XK_ISO_Left_Tab) &&
                !(focused_widget_ && focused_widget_->wants_tab())) {
                focus_next(key.modifiers().shift || key.keysym() == XK_ISO_Left_Tab);
                break;
            }
            auto *target = static_cast<Object *>(focused_widget_);
            while (target && target != this && !event.is_accepted()) {
                auto *parent = target->parent();
                if (auto *widget = dynamic_cast<Widget *>(target)) widget->handle_event(event);
                target = parent;
            }
            if (!event.is_accepted()) on_key_down(key);
            break;
        }
        case EventType::KeyUp: {
            if (focused_widget_) {
                focused_widget_->handle_event(event);
            }
            on_key_up(static_cast<KeyEvent&>(event));
            break;
        }
        case EventType::Close: {
            close();
            break;
        }
        default:
            break;
    }
}

void Window::on_key_down(KeyEvent &) {}
void Window::on_key_up(KeyEvent &) {}

} // namespace SzpontUI
