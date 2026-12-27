#include "ClipboardManager.hpp"
#include <SzpontUI/Core/Utf8.hpp>
#include <X11/Xatom.h>
#include <algorithm>
#include <set>

namespace SzpontDesktop {

void ClipboardManager::initialize() {
    manager_ = XInternAtom(display_, "CLIPBOARD_MANAGER", False);
    clipboard_ = XInternAtom(display_, "CLIPBOARD", False);
    save_ = XInternAtom(display_, "SAVE_TARGETS", False);
    targets_ = XInternAtom(display_, "TARGETS", False);
    owner_property_ = XInternAtom(display_, SzpontUI::X11Backend::save_property, False);

    XGrabServer(display_);
    if (!XGetSelectionOwner(display_, manager_)) {
        window_ = XCreateSimpleWindow(display_, backend_.root_window(), 0, 0, 1, 1, 0, 0, 0);
        if (window_) XSetSelectionOwner(display_, manager_, window_, CurrentTime);
    }
    XUngrabServer(display_);
    if (window_ && XGetSelectionOwner(display_, manager_) != window_) shutdown();
    if (window_) {
        for (auto name : {"UTF8_STRING", "text/plain;charset=utf-8", "text/plain", "COMPOUND_TEXT", "TEXT"})
            text_targets_.push_back(XInternAtom(display_, name, False));
        text_targets_.push_back(XA_STRING);
        monitor_ = app_.set_interval(250, [this] { poll_owner(); });
    }
    XFlush(display_);
}

void ClipboardManager::cancel_history() {
    if (!reading_) return;
    reading_ = None;
    backend_.cancel_pastes(&reading_);
}

void ClipboardManager::poll_owner() {
    if (!window_ || !collecting_) return;
    Window owner = XGetSelectionOwner(display_, clipboard_);
    if (owner == observed_) return;
    cancel_history();
    observed_ = owner;
    if (!owner || owner == window_) return;

    // Snapshot negotiation checks the complete TARGETS for cut/file offers,
    // pins the source and bounds INCR by the backend's five-second deadline.
    reading_ = owner;
    backend_.request_snapshot(window_, owner, text_targets_, [this, owner](auto formats) {
        if (reading_ != owner) return;
        reading_ = None;
        auto text = formats.find(text_targets_.front());
        if (collecting_ && text != formats.end() && backend_.selection_current(owner))
            remember(*text->second);
    }, &reading_);
}

void ClipboardManager::remember(const std::string &text) {
    constexpr size_t max_entries = 20, max_bytes = 1024 * 1024, max_item = 256 * 1024;
    if (text.empty() || text.size() > max_item || text.find('\0') != text.npos || !SzpontUI::Utf8::valid(text)) return;
    if (!history_.empty() && history_.front() == text) return;
    auto duplicate = std::find(history_.begin(), history_.end(), text);
    if (duplicate != history_.end()) history_.erase(duplicate);
    size_t bytes = text.size();
    for (const auto &entry : history_) bytes += entry.size();
    while (history_.size() >= max_entries || bytes > max_bytes) {
        bytes -= history_.back().size();
        history_.pop_back();
    }
    // Copy only the normalized bytes, never the transfer's spare capacity or aliases.
    history_.insert(history_.begin(), std::string(text.data(), text.size()));
    if (on_history_changed) on_history_changed();
}

void ClipboardManager::set_collecting(bool enabled) {
    cancel_history();
    // Do not import the clipboard left behind while collection was paused.
    observed_ = XGetSelectionOwner(display_, clipboard_);
    collecting_ = enabled;
}

void ClipboardManager::clear_history() {
    cancel_history();
    observed_ = XGetSelectionOwner(display_, clipboard_);
    history_.clear();
}

void ClipboardManager::remove(size_t index) {
    if (index < history_.size()) history_.erase(history_.begin() + index);
}

bool ClipboardManager::publish(size_t index, void *panel_handle) {
    if (!window_ || index >= history_.size() || !backend_.copy_text(panel_handle, history_[index])) return false;
    publisher_ = static_cast<SzpontUI::X11WindowData *>(panel_handle)->x_win;
    cancel_history();
    // copy_text uses a fresh offer window, distinct from the panel itself.
    observed_ = XGetSelectionOwner(display_, clipboard_);
    return true;
}

void ClipboardManager::cancel() {
    if (!source_) return;
    // cancel_pastes completes the pending callback synchronously with failure.
    backend_.cancel_pastes(this);
}

void ClipboardManager::shutdown() {
    if (!window_) return;
    app_.cancel_timer(monitor_);
    cancel_history();
    history_.clear();
    cancel();
    backend_.discard_snapshot(publisher_);
    backend_.discard_snapshot(window_);
    // Destroying the owner releases only selections we still own.
    XDestroyWindow(display_, window_);
    window_ = None;
    if (on_history_changed) on_history_changed();
    XFlush(display_);
}

bool ClipboardManager::handle_event(const XEvent &event) {
    if (!window_) return false;
    if (event.type == SelectionRequest && event.xselectionrequest.owner == window_ &&
        event.xselectionrequest.selection == manager_) {
        request(event.xselectionrequest);
        return true;
    }
    if (event.type == SelectionClear && event.xselectionclear.window == window_ &&
        event.xselectionclear.selection == manager_) {
        shutdown();
        return true;
    }
    if (event.type == DestroyNotify && source_ &&
        (event.xdestroywindow.window == source_ || event.xdestroywindow.window == pending_.requestor))
        cancel();
    if (event.type == DestroyNotify && event.xdestroywindow.window == observed_) {
        cancel_history();
        observed_ = None;
    }
    return false; // The window manager also needs DestroyNotify.
}

void ClipboardManager::reply(const XSelectionRequestEvent &r, Atom property) {
    XEvent event{};
    event.xselection = {SelectionNotify, 0, True, display_, r.requestor, manager_, r.target, property, r.time};
    XSendEvent(display_, r.requestor, False, NoEventMask, &event);
    XFlush(display_);
}

void ClipboardManager::request(const XSelectionRequestEvent &r) {
    Atom property = r.property ? r.property : r.target;
    if (r.target == targets_) {
        Atom types[] = {targets_, save_};
        XChangeProperty(display_, r.requestor, property, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(types), 2);
        return reply(r, property);
    }
    if (r.target != save_ || !r.requestor) return reply(r, None);
    Window owner = XGetSelectionOwner(display_, clipboard_);
    if (!owner || owner == window_ || source_ == owner) return reply(r, None);
    // SzpontUI uses the unique offer window as requestor. A queued request
    // for an older copy must not consume the current owner's offer.
    if (r.property == owner_property_ && owner != r.requestor) return reply(r, None);

    // An absent property requests all targets. An explicit list restricts
    // negotiation, but we still inspect the full offer for file/cut formats.
    std::vector<Atom> requested;
    if (r.property) {
        Atom type{};
        int format{};
        unsigned long count{}, more{};
        unsigned char *data = nullptr;
        int status = XGetWindowProperty(display_, r.requestor, r.property, 0, 256, False,
                                        AnyPropertyType, &type, &format, &count, &more, &data);
        bool ok = status == Success && !more && (!type || (type == XA_ATOM && format == 32 && count && data));
        if (ok && type) {
            auto *atoms = reinterpret_cast<Atom *>(data);
            requested.assign(atoms, atoms + count);
            // A saved group must negotiate each representation exactly once.
            std::set<Atom> unique(requested.begin(), requested.end());
            ok = !unique.count(None) && unique.size() == requested.size();
        }
        if (data) XFree(data);
        if (!ok) return reply(r, None);
    }

    cancel();
    source_ = owner;
    pending_ = r;
    timeout_ = app_.set_timeout(5000, [this] { cancel(); });
    backend_.request_snapshot(window_, owner, requested, [this, property](SzpontUI::X11Backend::ClipboardSnapshot formats) {
        app_.cancel_timer(timeout_);
        bool saved = !formats.empty() && backend_.selection_current(source_) &&
                     backend_.adopt_snapshot(window_, source_, pending_.requestor,
                                                                pending_.time, std::move(formats));
        // Do not re-import an already handled (or explicitly cleared) offer
        // under the new identity created by SAVE_TARGETS. An unseen offer
        // remains eligible for the independent history reader after exit.
        if (saved && observed_ == source_ && !reading_)
            observed_ = XGetSelectionOwner(display_, clipboard_);
        reply(pending_, saved ? property : None);
        source_ = None;
        pending_ = {};
    }, this);
}

} // namespace SzpontDesktop
