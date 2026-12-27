#include "ClipboardManager.hpp"
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <X11/Xatom.h>
#include <algorithm>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

static std::string clipboard_profile() {
    return "clipboard-history-" + std::to_string(geteuid());
}

static bool read_collecting(int fd, bool &enabled) {
    struct stat st{};
    SzpontUI::ProfileIO::Entries entries;
    if (fstat(fd, &st) || st.st_uid != geteuid() || st.st_nlink != 1 ||
        !SzpontUI::ProfileIO::read_ini(fd, entries) || entries.size() != 1) return false;
    const auto &value = entries["collecting"];
    if (value != "0" && value != "1") return false;
    enabled = value == "1";
    return true;
}

void ClipboardManager::load_preference() {
    using namespace SzpontUI;
    profile_ = clipboard_profile();
    directory_ = ProfileIO::profile_directory();
    ProfileRead state;
    bool enabled = ProfileIO::read_profile(profile_, false, read_collecting, &state);
    // Only a new account defaults to collection. An unreadable opt-out must stay private.
    collecting_ = state == ProfileRead::Missing || enabled;
    preference_ = state == ProfileRead::Missing || state == ProfileRead::Loaded
        ? Preference::Ready : Preference::ReadError;
}

bool ClipboardManager::save_preference(bool enabled) const try {
    using namespace SzpontUI;
    auto attached = [this] {
        return profile_ == clipboard_profile() && directory_ == ProfileIO::profile_directory();
    };
    if (!attached()) return false;
    bool published{};
    std::string error;
    auto result = ProfileIO::update_profile(profile_, published, read_collecting,
        [](bool) { return ProfileSave::Saved; },
        [enabled](FILE *out) { return fprintf(out, "collecting=%d\n", enabled) > 0; }, error,
        [&](const std::string &path, int) { return attached() && path == directory_ + "/" + profile_ + ".conf"; });
    return result == ProfileSave::Saved && published == enabled;
} catch (const std::bad_alloc &) {
    return false;
}

void ClipboardManager::poll_preference() {
    // The worker owns a frozen bit, never the live history or X connection.
    // While it runs, collecting_ alone represents the latest requested value.
    if (writing_) {
        if (!done_) return;
        pthread_join(writer_, nullptr);
        writing_ = false;
        if (saving_value_ == collecting_) preference_ = saved_ ? Preference::Ready : Preference::SaveError;
    }
    if (preference_ == Preference::Saving) {
        saving_value_ = collecting_;
        done_ = false;
        writing_ = !pthread_create(&writer_, nullptr, [](void *arg) -> void * {
            auto &manager = *static_cast<ClipboardManager *>(arg);
            manager.saved_ = manager.save_preference(manager.saving_value_);
            manager.done_ = true;
            return nullptr;
        }, this);
        if (writing_) return;
        preference_ = Preference::SaveError;
    }
    app_.cancel_timer(save_timer_);
    save_timer_ = 0;
    if (on_history_changed) on_history_changed();
}

void ClipboardManager::finish_preference() {
    if (save_timer_) app_.cancel_timer(save_timer_);
    save_timer_ = 0;
    if (writing_) {
        pthread_join(writer_, nullptr);
        writing_ = false;
        if (saved_ && saving_value_ == collecting_) preference_ = Preference::Ready;
    }
    // The event loop may stop before the debounce timer or a follow-up write.
    if (preference_ == Preference::Saving || preference_ == Preference::SaveError)
        preference_ = save_preference(collecting_) ? Preference::Ready : Preference::SaveError;
}

void ClipboardManager::initialize() {
    load_preference();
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
        watch_ = backend_.watch_clipboard(window_);
        if (watch_.event_type < 0) {
            // Older servers without XFixes can still report owner transitions.
            monitor_ = app_.set_interval(250, [this] {
                if (!window_ || !collecting_) return;
                Window owner = XGetSelectionOwner(display_, clipboard_);
                if (owner == watch_.owner) return;
                watch_.owner = owner;
                ++watch_.generation;
                read_generation();
            });
        }
        if (collecting_) read_generation();
    }
    XFlush(display_);
}

void ClipboardManager::cancel_history() {
    if (!reading_) return;
    reading_ = 0;
    backend_.cancel_pastes(&reading_);
}

void ClipboardManager::reset_history_watch() {
    cancel_history();
    if (window_) backend_.reset_clipboard_watch(watch_);
}

void ClipboardManager::read_generation() {
    cancel_history();
    const Window owner = watch_.owner;
    if (!collecting_ || !owner || owner == window_) return;

    // Snapshot negotiation checks the complete TARGETS for cut/file offers,
    // pins the source and bounds INCR by the backend's five-second deadline.
    reading_ = watch_.generation;
    backend_.request_snapshot(window_, owner, text_targets_, [this, owner, generation = reading_](auto formats) {
        if (reading_ != generation || watch_.generation != generation) return;
        reading_ = 0;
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
    if (!window_ || enabled == collecting_) return;
    // Do not import the clipboard left behind while collection was paused.
    reset_history_watch();
    collecting_ = enabled;
    preference_ = Preference::Saving;
    if (!save_timer_) save_timer_ = app_.set_interval(100, [this] { poll_preference(); });
}

void ClipboardManager::clear_history() {
    reset_history_watch();
    history_.clear();
}

void ClipboardManager::remove(size_t index) {
    if (index < history_.size()) history_.erase(history_.begin() + index);
}

bool ClipboardManager::publish(size_t index, void *panel_handle) {
    if (!window_ || index >= history_.size() || !backend_.copy_text(panel_handle, history_[index])) return false;
    publisher_ = static_cast<SzpontUI::X11WindowData *>(panel_handle)->x_win;
    reset_history_watch();
    return true;
}

void ClipboardManager::cancel() {
    if (!source_) return;
    // cancel_pastes completes the pending callback synchronously with failure.
    backend_.cancel_pastes(this);
}

void ClipboardManager::shutdown() {
    if (!window_) return;
    if (monitor_) app_.cancel_timer(monitor_);
    cancel_history();
    history_.clear();
    cancel();
    backend_.discard_snapshot(publisher_);
    backend_.discard_snapshot(window_);
    // Destroying the owner releases only selections we still own.
    XDestroyWindow(display_, window_);
    window_ = None;
    XFlush(display_);
    finish_preference();
    if (on_history_changed) on_history_changed();
}

bool ClipboardManager::handle_event(const XEvent &event) {
    if (!window_) return false;
    const auto previous = watch_.generation;
    if (backend_.update_clipboard_watch(watch_, event)) {
        // SelectionRequest and XFixes notifications arrive in server order.
        // Never adopt an obsolete save, even if the XID was reused.
        cancel();
        if (watch_.generation != previous) read_generation();
        return true;
    }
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
    if (event.type == DestroyNotify && event.xdestroywindow.window == watch_.owner) {
        cancel_history();
        watch_.owner = None;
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
        if (saved && watch_.owner == source_ && !reading_)
            reset_history_watch();
        reply(pending_, saved ? property : None);
        source_ = None;
        pending_ = {};
    }, this);
}

} // namespace SzpontDesktop
