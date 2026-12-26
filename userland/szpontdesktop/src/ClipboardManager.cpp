#include "ClipboardManager.hpp"
#include <X11/Xatom.h>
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
    XFlush(display_);
}

void ClipboardManager::cancel() {
    if (!source_) return;
    // cancel_pastes completes the pending callback synchronously with failure.
    backend_.cancel_pastes(this);
}

void ClipboardManager::shutdown() {
    if (!window_) return;
    cancel();
    backend_.discard_snapshot(window_);
    // Destroying the owner releases only selections we still own.
    XDestroyWindow(display_, window_);
    window_ = None;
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
        reply(pending_, saved ? property : None);
        source_ = None;
        pending_ = {};
    }, this);
}

} // namespace SzpontDesktop
