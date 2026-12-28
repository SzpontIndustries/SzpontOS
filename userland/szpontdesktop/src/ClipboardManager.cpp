#include "ClipboardManager.hpp"
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <X11/Xatom.h>
#include <algorithm>
#include <set>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace SzpontDesktop {

namespace {
// Decode only the pixels needed for the preview. The filtered stream has an
// exact size derived from IHDR (including the seven possible Adam7 passes).
struct PngPreview {
    struct Pass { int x, y, dx, dy; };
    static constexpr Pass passes[] = {{0,0,8,8}, {4,0,8,8}, {0,4,4,8}, {2,0,4,4},
                                      {0,2,2,4}, {1,0,2,2}, {0,1,1,2}, {0,0,1,1}};
    int w{}, h{}, depth{}, color{}, channels{}, first{}, end{};
    std::string_view palette, alpha;
    std::string compressed;

    static unsigned word(std::string_view s) {
        unsigned value = 0;
        for (unsigned char c : s) value = (value << 8) | c;
        return value;
    }

    bool parse(std::string_view data) {
        if (data.size() < 33 || data.substr(0, 8) != "\x89PNG\r\n\x1a\n") return false;
        data.remove_prefix(8);
        bool started = false, finished = false;
        while (data.size() >= 12) {
            size_t n = word(data.substr(0, 4));
            if (n > data.size() - 12 || crc32(0, reinterpret_cast<const Bytef *>(data.data() + 4), n + 4) !=
                word(data.substr(n + 8, 4))) return false;
            auto type = data.substr(4, 4), chunk = data.substr(8, n);
            data.remove_prefix(n + 12);
            for (char c : type) if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z')) return false;
            if (type[2] & 32) return false;
            if (started && type != "IDAT") finished = true;
            if (!w) {
                if (type != "IHDR" || n != 13) return false;
                w = word(chunk.substr(0, 4));
                h = word(chunk.substr(4, 4));
                depth = uint8_t(chunk[8]);
                color = uint8_t(chunk[9]);
                if (w < 1 || h < 1 || w > 8192 || h > 8192 || w * h > (8 << 20) ||
                    chunk[10] || chunk[11] || uint8_t(chunk[12]) > 1) return false;
                first = chunk[12] ? 0 : 7;
                end = chunk[12] ? 7 : 8;
                if (color == 0 || color == 3) channels = 1;
                else if (color == 2) channels = 3;
                else if (color == 4) channels = 2;
                else if (color == 6) channels = 4;
                else return false;
                if (depth != 8 && !(depth == 16 && color != 3) &&
                    !(channels == 1 && (depth == 1 || depth == 2 || depth == 4))) return false;
            } else if (type == "PLTE") {
                if (started || !palette.empty() || !alpha.empty() || !n || n % 3 || n > 768 ||
                    color == 0 || color == 4 || (color == 3 && n / 3 > (1u << depth))) return false;
                palette = chunk;
            } else if (type == "tRNS") {
                if (started || !alpha.empty() || !n || color > 3 ||
                    (color == 3 ? n > palette.size() / 3 : n != size_t(channels * 2))) return false;
                if (color != 3) for (size_t i = 0; i < n; i += 2)
                    if (word(chunk.substr(i, 2)) >= (1u << depth)) return false;
                alpha = chunk;
            } else if (type == "IDAT") {
                if (finished || (color == 3 && palette.empty())) return false;
                started = true;
                compressed.append(chunk);
            } else if (type == "IEND") return !n && data.empty() && !compressed.empty();
            else if (!(type[0] & 32)) return false; // Unknown critical chunk or repeated IHDR.
        }
        return false;
    }

    static int paeth(int a, int b, int c) {
        int da = std::abs(b - c), db = std::abs(a - c), dc = std::abs(a + b - 2 * c);
        return da <= db && da <= dc ? a : db <= dc ? b : c;
    }

    unsigned sample(const uint8_t *row, int i) const {
        if (depth == 16) return row[2*i] * 256 + row[2*i+1];
        int bit = i * depth;
        return (row[bit / 8] >> (8 - depth - bit % 8)) & ((1u << depth) - 1);
    }

    SzpontUI::Color pixel(const uint8_t *row, int x) const {
        unsigned value[4]{0, 0, 0, 255};
        if (color == 3) {
            unsigned index = sample(row, x);
            for (int i = 0; i < 3; ++i) value[i] = uint8_t(palette[3*index+i]);
            if (index < alpha.size()) value[3] = uint8_t(alpha[index]);
        } else {
            bool transparent = !alpha.empty();
            for (int i = 0; i < channels; ++i) {
                auto s = sample(row, x * channels + i);
                if (transparent && s != word(alpha.substr(i*2, 2))) transparent = false;
                value[i] = s * 255 / ((1u << depth) - 1);
            }
            if (color == 4) value[3] = value[1];
            if (color == 0 || color == 4) value[1] = value[2] = value[0];
            if (transparent) value[3] = 0;
        }
        // BitmapSurface is composited with PIXMAN_OP_OVER (premultiplied ARGB).
        for (int i = 0; i < 3; ++i) value[i] = (value[i] * value[3] + 127) / 255;
        return {uint8_t(value[0]), uint8_t(value[1]), uint8_t(value[2]), uint8_t(value[3])};
    }

    bool render(SzpontUI::BitmapSurface &thumb, const std::atomic<bool> &cancel) const {
        int bits = depth * channels, bpp = (bits + 7) / 8;
        size_t bytes = 0;
        for (int i = first; i < end; ++i) {
            auto [x,y,dx,dy] = passes[i];
            int cols = (w - x + dx - 1) / dx;
            if (cols) bytes += size_t(1 + (cols * bits + 7) / 8) * ((h - y + dy - 1) / dy);
        }
        if (cancel || bytes > (32u << 20) + 65536) return false;
        std::vector<uint8_t> raw(bytes);
        uLongf out = bytes;
        uLong in = compressed.size();
        if (uncompress2(raw.data(), &out, reinterpret_cast<const Bytef *>(compressed.data()), &in) != Z_OK ||
            out != bytes || in != compressed.size()) return false;
        int side = std::max(w, h);
        thumb.resize(std::max(1, 24*w / side), std::max(1, 24*h / side));
        auto *p = raw.data();
        for (int i = first; i < end; ++i) {
            auto [x,y,dx,dy] = passes[i];
            int cols = (w - x + dx - 1) / dx, length = (cols * bits + 7) / 8;
            if (!cols) continue;
            const uint8_t *above = nullptr;
            for (int sy = y; sy < h; sy += dy) {
                unsigned filter = *p++;
                if (cancel || filter > 4) return false;
                for (int j = 0; filter && j < length; ++j) {
                    int a = j >= bpp ? p[j-bpp] : 0, b = above ? above[j] : 0;
                    int c = above && j >= bpp ? above[j-bpp] : 0;
                    p[j] += filter == 1 ? a : filter == 2 ? b : filter == 3 ? (a+b)/2 : paeth(a,b,c);
                }
                if (color == 3) for (int j = 0; j < cols; ++j)
                    if (sample(p, j) >= palette.size()/3) return false;
                for (int ty = 0; ty < thumb.height(); ++ty) {
                    if ((2*ty+1)*h / (2*thumb.height()) != sy) continue;
                    for (int tx = 0; tx < thumb.width(); ++tx) {
                        int sx = (2*tx+1)*w / (2*thumb.width());
                        if (sx >= x && (sx-x) % dx == 0) thumb.set_pixel(tx, ty, pixel(p, (sx-x)/dx));
                    }
                }
                above = p;
                p += length;
            }
        }
        return true;
    }
};
} // namespace

void ClipboardDecode::run() try {
    PngPreview decoder;
    auto image = std::make_shared<ClipboardImage>();
    if (cancelled || !decoder.parse(*input) || !decoder.render(image->thumbnail, cancelled) || cancelled) return;
    image->width = decoder.w;
    image->height = decoder.h;
    image->png.assign(input->data(), input->size());
    result = std::move(image);
} catch (const std::bad_alloc &) {
    result.reset();
}

bool ClipboardManager::start_preference(std::optional<bool> save) {
    job_ = ClipboardPreferences::start(profile_, directory_, transaction_, save);
    return bool(job_);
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
    poll_image();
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
            history_targets_.push_back(XInternAtom(display_, name, False));
        history_targets_.push_back(XA_STRING);
        png_ = XInternAtom(display_, SzpontUI::X11Backend::png_format, False);
        history_targets_.push_back(png_);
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
        profile_ = ClipboardPreferences::clipboard_profile();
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
    queued_.reset();
    if (decode_) decode_->cancelled = true;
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
    backend_.request_snapshot(window_, owner, history_targets_, [this, owner, generation = reading_](auto formats) {
        if (reading_ != generation || watch_.generation != generation) return;
        reading_ = 0;
        if (!can_record() || !backend_.selection_current(owner)) return;
        if (auto it = formats.find(png_); it != formats.end()) {
            if (it->second->size() > max_bytes) return;
            queued_ = std::make_shared<ClipboardDecode>();
            queued_->input = std::move(it->second);
            queued_->generation = reading_ = generation;
            return poll_image();
        }
        auto it = formats.find(history_targets_.front());
        if (it == formats.end()) return;
        const auto &text = *it->second;
        if (!text.empty() && text.size() <= max_item && text.find('\0') == text.npos && SzpontUI::Utf8::valid(text))
            remember({{0, std::string(text.data(), text.size())}, {}});
    }, &reading_);
}

// At most one inflate buffer, even during a burst of ownership changes.
void ClipboardManager::poll_image() {
    if (decode_) {
        if (!decode_->done) return;
        auto job = std::move(decode_);
        if (!job->cancelled && job->generation == reading_ && reading_ == watch_.generation) {
            reading_ = 0;
            if (job->result && can_record() && backend_.selection_current(watch_.owner))
                remember({{}, std::move(job->result)});
        }
    }
    if (!queued_) return;
    if (ClipboardPreferences::start_worker(queued_)) decode_ = std::move(queued_);
    else {
        queued_.reset();
        reading_ = 0;
    }
}

void ClipboardManager::remember(HistoryEntry item) {
    constexpr size_t max_entries = 20;
    size_t bytes = item.bytes();
    if (!bytes || bytes > max_bytes) return;
    auto duplicate = std::find_if(history_.begin(), history_.end(), [&](const HistoryEntry &entry) {
        return item.image ? entry.image && entry.image->png == item.image->png : !entry.image && entry.text == item.text;
    });
    if (duplicate != history_.end()) {
        if (duplicate == history_.begin()) return;
        std::rotate(history_.begin(), duplicate, duplicate + 1);
        if (on_history_changed) on_history_changed();
        return;
    }
    for (const auto &entry : history_) bytes += entry.bytes();
    while (history_.size() >= max_entries || bytes > max_bytes) {
        bytes -= history_.back().bytes();
        discard_image(history_.back().id);
        history_.pop_back();
    }
    item.id = next_id_++;
    history_.insert(history_.begin(), std::move(item));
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
    discard_image(published_image_);
    reset_history_watch();
    reset_selection();
    history_.clear();
}

void ClipboardManager::discard_image(Id id) {
    if (!id || id != published_image_) return;
    backend_.discard_snapshot(publisher_);
    published_image_ = 0;
}

const ClipboardImage *ClipboardManager::image(Id id) const {
    for (const auto &entry : history_) if (entry.id == id) return entry.image.get();
    return nullptr;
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
            if (!entry || image(id) || !ClipboardPins::valid_name(name)) {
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
    if (!ClipboardPreferences::start_worker(job)) {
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
    if (ClipboardPreferences::start_worker(job)) pin_probe_ = std::move(job);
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
    if (it != history_.end()) {
        discard_image(id);
        history_.erase(it);
    }
}

void ClipboardManager::toggle(Id id) {
    if (!find(id) || image(id)) return;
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
        if (!entry || image(id)) return Result::Missing;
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
    } else if (auto *png = image(id)) {
        if (!backend_.copy_data(panel_handle, {{SzpontUI::X11Backend::png_format, png->png}})) return false;
    } else {
        auto *entry = find(id);
        if (!entry || !backend_.copy_text(panel_handle, entry->text)) return false;
    }
    published_image_ = image(id) ? id : 0;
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
    decode_.reset();
    published_image_ = 0;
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
