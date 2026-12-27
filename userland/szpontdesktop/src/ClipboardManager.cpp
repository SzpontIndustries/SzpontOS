#include "ClipboardManager.hpp"
#include "ClipboardPreferenceJournal.hpp"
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
    if (fstat(fd, &st) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077) ||
        !SzpontUI::ProfileIO::read_ini(fd, entries) || entries.size() != 1) return false;
    const auto &value = entries["collecting"];
    if (value != "0" && value != "1") return false;
    enabled = value == "1";
    return true;
}

bool ClipboardManager::Transaction::matches(const Transaction &other) const {
    return enabled == other.enabled && version.filesystem == other.version.filesystem &&
           version.inode == other.version.inode && version.generation == other.version.generation &&
           version.changes == other.version.changes;
}

ClipboardManager::Transaction ClipboardManager::PreferenceJob::resolve_preference(std::optional<bool> edit) try {
    using namespace SzpontUI;
    const auto expected = directory_ + "/" + profile_ + ".conf";
    auto attached = [this] {
        return !directory_.empty() && getuid() == geteuid() && profile_ == clipboard_profile() &&
               directory_ == ProfileIO::profile_directory();
    };
    if (!attached()) return {};
    ProfileIO::ProfileFile file(profile_);
    if (file.open_locked(true) != ProfileRead::Loaded || !attached()) return {};

    // All sessions take the same locks in profile -> journal order, including
    // periodic readers. A missing profile is never evidence of consent.
    ClipboardPreferenceJournal journal(directory_, profile_);
    auto pending = journal.load();
    // Stop accepting snapshots even if recovery blocks on the disk barrier.
    if (pending != ProfileRead::Missing) recovering_ = true;
    if (pending != ProfileRead::Missing && pending != ProfileRead::Loaded) return {};
    auto snapshot = [&](Transaction &out) {
        out = {Preference::Ready, false};
        auto state = file.snapshot([&](int fd, const std::string &path) {
            return path == expected && !fversion(fd, &out.version) && out.version.filesystem &&
                   read_collecting(fd, out.enabled);
        });
        return attached() && (state == ProfileRead::Loaded || state == ProfileRead::Missing);
    };
    Transaction current;
    if (!snapshot(current)) return {};
    const Transaction uncertain{Preference::Indeterminate};
    auto complete = [&](Transaction installed) {
        Transaction checked;
        if (!sync_parent_directory(expected) || !snapshot(checked) || !checked.matches(installed) ||
            !journal.retire() || !attached()) return uncertain;
        return installed;
    };

    const bool recovering = pending == ProfileRead::Loaded;
    if (recovering) {
        // Reconfirm an installed change without publishing it twice. Never
        // replay over a different revision, even one with the same old bit.
        if (!journal.present()) return uncertain;
        if (current.enabled == journal.intended && current.version.filesystem) {
            current.superseded = true;
            return complete(current);
        }
        Transaction base{Preference::Ready, !journal.intended, journal.base};
        if (!current.matches(base)) return uncertain;
        // An interrupted opt-in requires a fresh decision. Only an opt-out
        // may be rolled forward from the original, still installed version.
        if (journal.intended) {
            current.superseded = true;
            return complete(current);
        }
        edit = false;
    } else {
        if (!edit) return current;
        // The journal may already have been unlinked when its final sync failed.
        if (current.enabled == *edit) {
            Transaction checked;
            if (!sync_parent_directory(expected) || !snapshot(checked) || !checked.matches(current))
                return uncertain;
            return checked;
        }
        if (!current.matches(transaction_)) {
            current.superseded = true;
            return current;
        }
        if (!journal.prepare(current.version, *edit)) return uncertain;
    }

    const bool enabled = *edit;
    staged = {Preference::Ready, enabled, {}, recovering};
    std::string error;
    auto result = file.publish(
        [enabled](FILE *out) { return fprintf(out, "collecting=%d\n", enabled) > 0; },
        [&](const std::string &path, int) { return attached() && path == expected && journal.present(); }, error,
        [&](int fd, const std::string &) {
            bool value{};
            return !fversion(fd, &staged.version) && staged.version.filesystem &&
                   read_collecting(fd, value) && value == enabled;
        });
    if (!attached()) return uncertain;
    if (result == ProfileSave::Saved) return complete(staged);
    if (result == ProfileSave::PublishedUnsynced) return {Preference::PublishedUnsynced};
    return uncertain;
} catch (const std::bad_alloc &) {
    return {};
}

// Detached workers own their snapshots and never access X11 or the desktop.
template<class Job>
static bool start_worker(const std::shared_ptr<Job> &job) {
    auto *owner = new std::shared_ptr<Job>(job);
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) {
        delete owner;
        return false;
    }
    pthread_t thread;
    int error = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (!error) error = pthread_create(&thread, &attr, [](void *arg) -> void * {
        std::unique_ptr<std::shared_ptr<Job>> hold(static_cast<std::shared_ptr<Job> *>(arg));
        auto &work = **hold;
        work.run();
        work.done = true;
        return nullptr;
    }, owner);
    pthread_attr_destroy(&attr);
    if (error) {
        delete owner;
        return false;
    }
    return true;
}

bool ClipboardManager::start_preference(std::optional<bool> save) try {
    auto job = std::make_shared<PreferenceJob>();
    job->profile_ = profile_;
    job->directory_ = directory_;
    job->transaction_ = transaction_;
    job->save = save;
    if (!start_worker(job)) return false;
    job_ = std::move(job);
    return true;
} catch (const std::bad_alloc &) {
    return false;
}

void ClipboardManager::accept_preference() {
    auto job = std::move(job_);
    const auto &result = job->result;
    readable_ = result.state == Preference::Ready;
    if (!readable_) {
        if (job->staged.version.filesystem) candidate_ = job->staged;
        preference_ = decision_ && result.state == Preference::ReadError ? Preference::SaveError : result.state;
        return;
    }
    if (decision_ && (!job->save || result.enabled != *decision_)) {
        // Only advance a queued toggle across our own verified publication.
        // A periodic read alone cannot acknowledge an edit or directory sync.
        const bool own_publication = job->staged.version.filesystem && !result.superseded && result.matches(job->staged);
        const bool verified_candidate = candidate_.version.filesystem && result.matches(candidate_);
        if (result.enabled != *decision_ && !result.matches(transaction_) && !own_publication && !verified_candidate) {
            readable_ = false;
            conflict_ = true;
            preference_ = Preference::SaveError;
            return;
        }
        transaction_ = result;
        candidate_ = {};
        preference_ = Preference::Saving;
        return;
    }
    transaction_ = result;
    candidate_ = {};
    conflict_ = false;
    decision_.reset();
    preference_ = result.state;
}

void ClipboardManager::poll_preference() {
    poll_pins();
    const bool was_enabled = collecting();
    const auto previous = preference_;
    const auto base = transaction_;
    if (job_) {
        if (job_->recovering_ && readable_) {
            readable_ = false;
            clear_history();
            if (on_history_changed) on_history_changed();
        }
        if (!job_->done) return;
        accept_preference();
    } else if (preference_ != Preference::Saving && (decision_ || draining_ || !window_)) {
        return;
    } else if (preference_ != Preference::Saving && poll_ticks_ && --poll_ticks_) {
        return;
    }
    if (preference_ == Preference::Saving || (!poll_ticks_ && !decision_ && !draining_ && window_)) {
        poll_ticks_ = 10;
        if (!start_preference(preference_ == Preference::Saving ? decision_ : std::nullopt)) {
            readable_ = false;
            preference_ = decision_ ? Preference::SaveError : Preference::ReadError;
        } else if (initial_) return;
    }

    // A replacement with the same bit may hide an intervening opt-out.
    const bool changed = !transaction_.matches(base);
    if (initial_ && window_ && collecting()) read_generation();
    else if (changed || was_enabled != collecting()) clear_history();
    initial_ = false;
    if ((changed || was_enabled != collecting() || previous != preference_) && on_history_changed)
        on_history_changed();
}

void ClipboardManager::drain_preference(bool retry) {
    draining_ = true;
    // Signing out is not renewed consent to retry a failed opt-in.
    if (decision_ && !job_ && (retry || !*decision_)) preference_ = Preference::Saving;
    poll_preference();
}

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
        watch_ = backend_.watch_clipboard(window_);
        if (watch_.event_type < 0) {
            // Older servers without XFixes can still report owner transitions.
            monitor_ = app_.set_interval(250, [this] {
                if (!window_ || !can_record()) return;
                Window owner = XGetSelectionOwner(display_, clipboard_);
                if (owner == watch_.owner) return;
                watch_.owner = owner;
                ++watch_.generation;
                read_generation();
            });
        }
        profile_ = clipboard_profile();
        directory_ = SzpontUI::ProfileIO::profile_directory();
        pin_uid_ = geteuid();
        edit_pins(PinAction::Reload);
        initial_ = true;
        readable_ = false;
        transaction_ = {};
        decision_.reset();
        preference_ = Preference::Saving;
        save_timer_ = app_.set_interval(100, [this] { poll_preference(); });
        poll_preference();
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
    if (!can_record() || !owner || owner == window_) return;

    // Snapshot negotiation checks the complete TARGETS for cut/file offers,
    // pins the source and bounds INCR by the backend's five-second deadline.
    reading_ = watch_.generation;
    backend_.request_snapshot(window_, owner, text_targets_, [this, owner, generation = reading_](auto formats) {
        if (reading_ != generation || watch_.generation != generation) return;
        reading_ = 0;
        auto text = formats.find(text_targets_.front());
        if (can_record() && text != formats.end() && backend_.selection_current(owner))
            remember(*text->second);
    }, &reading_);
}

void ClipboardManager::remember(const std::string &text) {
    constexpr size_t max_entries = 20, max_bytes = 1024 * 1024;
    if (text.empty() || text.size() > max_item || text.find('\0') != text.npos || !SzpontUI::Utf8::valid(text)) return;
    auto duplicate = std::find_if(history_.begin(), history_.end(),
                                  [&](const Entry &entry) { return entry.text == text; });
    if (duplicate != history_.end()) {
        if (duplicate == history_.begin()) return;
        std::rotate(history_.begin(), duplicate, duplicate + 1);
        if (on_history_changed) on_history_changed();
        return;
    }
    size_t bytes = text.size();
    for (const auto &entry : history_) bytes += entry.text.size();
    while (history_.size() >= max_entries || bytes > max_bytes) {
        bytes -= history_.back().text.size();
        history_.pop_back();
    }
    // Copy only the normalized bytes, never the transfer's spare capacity or aliases.
    history_.insert(history_.begin(), Entry{next_id_++, std::string(text.data(), text.size())});
    if (on_history_changed) on_history_changed();
}

void ClipboardManager::set_collecting(bool enabled) {
    if (!window_ || draining_ || !readable_ || enabled == collecting()) return;
    decision_ = enabled;
    // Do not import the clipboard left behind while collection was paused.
    clear_history();
    preference_ = Preference::Saving;
    // Start journaling immediately rather than waiting for the next poll.
    if (!job_ && !start_preference(decision_)) {
        readable_ = false;
        preference_ = Preference::SaveError;
    }
}

void ClipboardManager::retry_preference() {
    if (!window_ || draining_ || preference_ == Preference::Ready || preference_ == Preference::Saving) return;
    // The read-error action explicitly requests a pause. Without a trusted
    // baseline, first reload rather than overwriting a repaired profile.
    if (preference_ == Preference::ReadError && transaction_.state != Preference::ReadError)
        decision_ = false;
    preference_ = Preference::Saving;
}

void ClipboardManager::clear_history() {
    reset_history_watch();
    reset_selection();
    history_.clear();
}

const ClipboardManager::Entry *ClipboardManager::find(Id id) const {
    for (const auto &entry : history_) if (entry.id == id) return &entry;
    for (const auto &entry : pins_) if (entry.id == id) return &entry;
    return nullptr;
}

bool ClipboardManager::edit_pins(PinAction action, Id id, const std::string &name) try {
    if (!window_ || draining_ || pin_job_ || getuid() != pin_uid_ || geteuid() != pin_uid_) return false;
    if (pin_draft_ && action != PinAction::Retry && action != PinAction::Discard) return false;
    auto job = std::make_shared<ClipboardPins>();
    job->uid = pin_uid_;
    job->directory = directory_;
    if (action == PinAction::Retry) {
        if (!pin_draft_) return false;
        auto *review = pin_review();
        job->saving = true;
        job->retry = review || pin_draft_->retry;
        job->base = review ? pin_draft_->reviewed : pin_draft_->base;
        job->entries = review ? review->selected() : pin_draft_->entries;
        if (!ClipboardPins::fits(job->entries)) {
            pin_state_ = PinState::Full;
            return false;
        }
    } else if (action != PinAction::Reload && action != PinAction::Discard) {
        job->saving = true;
        job->base = pins_;
        auto &list = job->entries;
        list = pins_;
        auto it = std::find_if(list.begin(), list.end(), [id](const Entry &e) { return e.id == id; });
        if (action == PinAction::Clear) list.clear();
        else if (action == PinAction::Name) {
            auto *entry = find(id);
            if (!entry || !ClipboardPins::valid_name(name)) {
                pin_state_ = PinState::Invalid;
                return false;
            }
            if (it == list.end()) list.push_back({next_id_++, entry->text, name});
            else it->name = name;
        } else if (it == list.end()) return false;
        else if (action == PinAction::DeletePin) list.erase(it);
        else if (action == PinAction::Earlier && it != list.begin()) std::iter_swap(it, it - 1);
        else if (action == PinAction::Later && it + 1 != list.end()) std::iter_swap(it, it + 1);
        else return false;
        if (!ClipboardPins::fits(list)) {
            pin_state_ = PinState::Full;
            return false;
        }
    }
    if (!start_worker(job)) {
        pin_state_ = PinState::Failed;
        return false;
    }
    // An edit takes priority over a background read, even if it has finished.
    // The writer rechecks the displayed base under the profile lock.
    pin_probe_.reset();
    pin_state_ = PinState::Busy;
    pin_job_ = std::move(job);
    return true;
} catch (const std::bad_alloc &) {
    pin_state_ = PinState::Failed;
    return false;
}

void ClipboardManager::probe_pins() try {
    auto job = std::make_shared<ClipboardPins>();
    job->uid = pin_uid_;
    job->directory = directory_;
    job->baseline = pin_revision_;
    if (start_worker(job)) pin_probe_ = std::move(job);
} catch (const std::bad_alloc &) {
    // Keep the last committed snapshot and retry on the next interval.
}

void ClipboardManager::poll_pins() {
    if (!window_) return;
    if (getuid() != pin_uid_ || geteuid() != pin_uid_) return release_selection();
    if (!pin_job_ && !pin_probe_) {
        if (draining_ || (pin_ticks_ && --pin_ticks_)) return;
        pin_ticks_ = 10; // 100 ms preference timer, independent of history consent.
        return probe_pins();
    }
    const bool background = bool(pin_probe_);
    auto &pending = background ? pin_probe_ : pin_job_;
    if (!pending->done) return;
    auto job = std::move(pending);
    pin_ticks_ = 10;
    const auto previous = pin_state_;
    if (job->result == PinState::Ready || job->result == PinState::Unsynced) {
        if (background && job->unchanged()) {
            if (pin_draft_ || previous != PinState::Failed) return;
            pin_state_ = PinState::Ready;
        } else {
            // Preserve handles across moves and renames, but never retarget a
            // pending combined copy to different text or a same-name duplicate.
            for (auto &entry : job->entries) {
                int old = ClipboardPinMerge::position(pins_, entry.key);
                if (old >= 0 && pins_[old].text == entry.text) entry.id = pins_[old].id;
                if (!entry.id) entry.id = next_id_++;
            }
            pin_revision_ = job->revision;
            pins_ = std::move(job->entries);
            // A draft (including checked review rows) owns its original base.
            // Retry merges against the latest locked snapshot, not this probe.
            if (!background) pin_draft_.reset();
            if (!pin_draft_) pin_state_ = job->result;
        }
    } else if (background) {
        if (pin_draft_ || previous != PinState::Ready) return;
        pin_state_ = PinState::Failed;
    } else {
        pin_state_ = job->result;
        if (job->saving && (job->review_ready || !pin_draft_)) pin_draft_ = std::move(job);
    }
    if (on_history_changed) on_history_changed();
}

void ClipboardManager::remove(Id id) {
    auto it = std::find_if(history_.begin(), history_.end(), [id](const Entry &e) { return e.id == id; });
    // Leave missing IDs in the draft: never silently publish a partial selection.
    if (it != history_.end()) history_.erase(it);
}

void ClipboardManager::toggle(Id id) {
    if (!find(id)) return;
    auto it = std::find(selection_.begin(), selection_.end(), id);
    if (it != selection_.end()) selection_.erase(it);
    else if (selection_.size() < history_.size() + pins_.size()) selection_.push_back(id);
}

void ClipboardManager::move(Id id, int direction) {
    auto it = std::find(selection_.begin(), selection_.end(), id);
    if (it == selection_.end()) return;
    if (direction < 0 && it != selection_.begin()) std::iter_swap(it, it - 1);
    if (direction > 0 && it + 1 != selection_.end()) std::iter_swap(it, it + 1);
}

void ClipboardManager::next_separator() {
    switch (separator_) {
    case Separator::Line: separator_ = Separator::Space; break;
    case Separator::Space: separator_ = Separator::Comma; break;
    case Separator::Comma: separator_ = Separator::Empty; break;
    case Separator::Empty: separator_ = Separator::Line; break;
    }
}

ClipboardManager::Result ClipboardManager::compose(std::string *text) const {
    if (text) text->clear();
    if (selection_.empty()) return Result::Empty;
    std::string_view separator;
    switch (separator_) {
    case Separator::Line: separator = "\n"; break;
    case Separator::Space: separator = " "; break;
    case Separator::Comma: separator = ", "; break;
    case Separator::Empty: separator = ""; break;
    }
    size_t bytes = (selection_.size() - 1) * separator.size();
    for (Id id : selection_) {
        auto *entry = find(id);
        if (!entry) return Result::Missing;
        bytes += entry->text.size();
    }
    if (bytes > max_item) return Result::TooLarge;
    if (!text) return Result::Ready;
    text->reserve(bytes);
    for (Id id : selection_) {
        if (!text->empty()) text->append(separator);
        text->append(find(id)->text);
    }
    return Result::Ready;
}

bool ClipboardManager::publish(Id id, void *panel_handle) {
    if (!window_ || !panel_handle || draining_) return false;
    if (!can_record()) {
        auto pinned = [this](Id value) {
            auto *entry = find(value);
            return entry && !entry->name.empty();
        };
        if (id == joined ? !std::all_of(selection_.begin(), selection_.end(), pinned) : !pinned(id)) return false;
    }
    if (id == joined) {
        std::string text;
        if (compose(&text) != Result::Ready || !backend_.copy_text(panel_handle, text)) return false;
    } else {
        auto *entry = find(id);
        if (!entry || !backend_.copy_text(panel_handle, entry->text)) return false;
    }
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
    if (save_timer_) app_.cancel_timer(save_timer_);
    save_timer_ = 0;
    release_selection();
}

void ClipboardManager::release_selection() {
    if (!window_) return;
    if (monitor_) app_.cancel_timer(monitor_);
    cancel_history();
    reset_selection();
    history_.clear();
    pins_.clear();
    pin_probe_.reset();
    pin_revision_.reset();
    pin_ticks_ = 0;
    pin_job_.reset();
    pin_draft_.reset();
    cancel();
    backend_.discard_snapshot(publisher_);
    backend_.discard_snapshot(window_);
    // Destroying the owner releases only selections we still own.
    XDestroyWindow(display_, window_);
    window_ = None;
    XFlush(display_);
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
        // Losing X11 ownership must not cancel a queued preference change.
        release_selection();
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
