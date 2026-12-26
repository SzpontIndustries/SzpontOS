#pragma once

#include <SzpontUI/App/Application.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <X11/Xlib.h>

namespace SzpontDesktop {

class ClipboardManager {
public:
    ClipboardManager(SzpontUI::Application &app, SzpontUI::X11Backend &backend)
        : app_(app), backend_(backend), display_(backend.display()) {}
    ~ClipboardManager() { shutdown(); }
    void initialize();
    bool handle_event(const XEvent &event);
    void shutdown();

private:
    void request(const XSelectionRequestEvent &event);
    void reply(const XSelectionRequestEvent &event, Atom property);
    void cancel();

    SzpontUI::Application &app_;
    SzpontUI::X11Backend &backend_;
    Display *display_;
    Window window_{}, source_{};
    Atom manager_{}, clipboard_{}, save_{}, targets_{}, owner_property_{};
    XSelectionRequestEvent pending_{};
    SzpontUI::TimerId timeout_{};
};

} // namespace SzpontDesktop
