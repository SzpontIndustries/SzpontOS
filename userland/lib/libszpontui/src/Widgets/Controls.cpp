#include <SzpontUI/Widgets/Controls.hpp>
#include <SzpontUI/Widgets/FileSelection.hpp>
#include <SzpontUI/App/Application.hpp>
#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <wctype.h>
#include <SzpontUI/Gfx/Artwork.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <SzpontUI/DirectoryBookmarks.hpp>
#include "FilePickerLocale.hpp"
#include "PickerLocations.hpp"
#include "PickerTimeZone.hpp"
#include "PickerBookmarkRepair.hpp"
#include "../../../../szpontdesktop/include/LegacyText.hpp"
#include "../../../../szpontdesktop/include/DocumentLaunch.hpp"
#include "../../../../szponter/RevealSelection.hpp"
#include <sys/wait.h>
#include <X11/keysym.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <atomic>
#include <optional>
#include <utility>
#include <list>
#include <map>
#include <tuple>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include "PickerSavePreview.hpp"

namespace SzpontUI {

ListBox::ListBox() : Widget("ListBox") {
    set_focusable(true);
}

void ListBox::set_entries(std::vector<ListEntry> entries, bool preserve_view) {
    entries_ = std::move(entries);
    if (multiple_) set_selected(-1);
    if (preserve_view) {
        if (selected_ >= item_count()) selected_ = -1;
        update();
    } else {
        first_ = 0;
        set_selected(item_count() ? 0 : -1);
    }
}

void ListBox::set_grid(bool grid) {
    grid_ = grid;
    first_ = 0;
    focus_row(selected_);
}

int ListBox::columns() const { return grid_ ? std::max(1, width() / ui_px(114)) : 1; }

int ListBox::row_height() const {
    return grid_ ? ui_px(92) : ThemeManager::instance().control_height() + ui_px(4);
}
int ListBox::visible_rows() const { return std::max(1, height() / row_height()); }

void ListBox::set_multiple(bool enabled) {
    multiple_ = enabled;
    set_selected(selected_);
}

void ListBox::focus_row(int index) {
    selected_ = std::clamp(index, -1, item_count() - 1);
    if (selected_ >= 0) {
        int row = selected_ / columns();
        if (row < first_) first_ = row;
        if (row >= first_ + visible_rows()) first_ = row - visible_rows() + 1;
    }
    update();
}

void ListBox::set_selected(int index, bool notify) {
    focus_row(index);
    anchor_ = selected_;
    marks_.clear();
    if (multiple_ && selected_ >= 0 && can_mark(selected_)) marks_.insert(selected_);
    if (notify && selected_ >= 0) on_selected(selected_);
}

void ListBox::choose(int index, bool toggle, bool extend) {
    if (!multiple_ || (!toggle && !extend)) return set_selected(index, true);
    if (!item_count()) return;
    index = std::clamp(index, 0, item_count() - 1);
    if (extend) {
        if (anchor_ < 0) anchor_ = selected_ < 0 ? 0 : selected_;
        if (!toggle) marks_.clear();
        for (int i = std::min(anchor_, index); i <= std::max(anchor_, index); ++i)
            if (can_mark(i)) marks_.insert(i);
    } else {
        if (!can_mark(index)) return;
        anchor_ = index;
        if (!marks_.erase(index)) marks_.insert(index);
    }
    focus_row(index);
    on_selected(index);
}

void ListBox::move_selection(int offset) {
    if (item_count()) set_selected(std::max(0, selected_ + offset), true);
}

void ListBox::activate_selection() {
    if (selected_ >= 0 || !marks_.empty()) on_activated(selected_ >= 0 ? selected_ : *marks_.begin());
}

void ListBox::on_paint(Painter &painter) {
    auto &theme = current_theme();
    const Rect frame{0, 0, width(), height()};
    painter.fill_rounded_rect(frame, theme.corner_radius_input(), theme.control_bg());
    int line = row_height();
    int padding = ThemeManager::instance().spacing();
    int cols = columns(), cell_width = width() / cols;
    int rows = (item_count() + cols - 1) / cols;
    first_ = std::clamp(first_, 0, std::max(0, rows - visible_rows()));
    for (int i = first_ * cols; i < item_count(); ++i) {
        int y = (i / cols - first_) * line, cell_x = (i % cols) * cell_width;
        if (y + line > height() && y > 0) break;
        const auto &entry = item_at(i);
        Rect row{cell_x + 2, y + 2, cell_width - 4, line - 4};
        if (multiple_ ? marks_.count(i) || (i == selected_ && !can_mark(i) && marks_.empty()) : i == selected_)
            painter.fill_rounded_rect(row, theme.corner_radius_input(), theme.surface_active());
        if (multiple_ && i == selected_ && is_focused())
            painter.draw_rounded_rect(row, theme.corner_radius_input(), theme.accent(), 1);
        if (grid_) {
            int side = ui_px(32), ix = cell_x + (cell_width - side) / 2;
            if (entry.icon == ":folder" || entry.icon == ":file")
                draw_symbol(painter, entry.icon == ":folder" ? Symbol::Folder : Symbol::File,
                            {ix, y + ui_px(12), side, side}, theme.accent());
            else
                painter.draw_bitmap({ix, y + ui_px(10)}, app_icon(entry.icon, entry.icon, side));
            painter.push_clip(row);
            painter.draw_text({row.x + 3, y + ui_px(50), row.width - 6, ui_px(20)}, entry.title,
                              theme.caption_font(), theme.text_primary(), TextAlignment::Center);
            painter.draw_text({row.x + 3, y + ui_px(70), row.width - 6, ui_px(16)}, entry.detail,
                              theme.caption_font(), theme.text_secondary(), TextAlignment::Center);
            painter.pop_clip();
            continue;
        }
        int x = padding + 2;
        if (entry.icon == ":folder" || entry.icon == ":file") {
            draw_symbol(painter, entry.icon == ":folder" ? Symbol::Folder : Symbol::File,
                        {x, y + (line - ui_px(20)) / 2, ui_px(20), ui_px(20)}, theme.accent());
            x += ui_px(28);
        } else if (!entry.icon.empty()) {
            int side = ui_px(24);
            painter.draw_bitmap({x, y + (line - side) / 2}, app_icon(entry.icon, entry.icon, side));
            x += side + padding;
        }
        int text_height = entry.detail.empty() ? line : line / 2 + 3;
        painter.draw_text({x, y, width() - x - padding, text_height}, entry.title,
                          theme.default_font(), theme.text_primary());
        if (!entry.detail.empty())
            painter.draw_text({x, y + line / 2, width() - x - padding, line / 2}, entry.detail,
                              theme.caption_font(), theme.text_secondary());
    }
    if (rows > visible_rows()) {
        int length = std::max(ui_px(12), height() * visible_rows() / rows);
        int offset = (height() - length) * first_ / std::max(1, rows - visible_rows());
        painter.fill_rounded_rect({width() - ui_px(5), offset + 2, ui_px(3), length - 4},
                                  ui_px(2), theme.control_border());
    }
    painter.draw_rounded_rect(frame, theme.corner_radius_input(),
                              is_focused() ? theme.accent() : theme.control_border(), is_focused() ? 2 : 1);
}

void ListBox::on_key_down(KeyEvent &event) {
    auto mods = event.modifiers();
    auto move = [&](int index) {
        if (multiple_ && mods.ctrl && !mods.shift) focus_row(std::max(0, index));
        else choose(std::max(0, index), mods.ctrl, mods.shift);
    };
    switch (event.keysym()) {
        case XK_Left: if (!grid_) return; move(selected_ - 1); break;
        case XK_Right: if (!grid_) return; move(selected_ + 1); break;
        case XK_Up: move(selected_ - columns()); break;
        case XK_Down: move(selected_ + columns()); break;
        case XK_Page_Up: move(selected_ - visible_rows() * columns()); break;
        case XK_Page_Down: move(selected_ + visible_rows() * columns()); break;
        case XK_Home: move(0); break;
        case XK_End: move(item_count() - 1); break;
        case XK_a: case XK_A:
            if (!multiple_ || !mods.ctrl) return;
            marks_.clear();
            for (int i = 0; i < item_count(); ++i) if (can_mark(i)) marks_.insert(marks_.end(), i);
            if (!marks_.empty()) {
                anchor_ = *marks_.begin();
                focus_row(marks_.count(selected_) ? selected_ : anchor_);
                on_selected(selected_);
            }
            break;
        case XK_Return:
        case XK_KP_Enter: activate_selection(); break;
        case XK_space:
            if (multiple_) choose(selected_, !mods.shift || mods.ctrl, mods.shift);
            else activate_selection();
            break;
        default: return;
    }
    event.accept();
}

void ListBox::on_mouse_down(MouseEvent &event) {
    if (event.button() != MouseButton::Left) return;
    int cols = columns(), cell = std::max(1, width() / cols);
    int index = (first_ + event.y() / row_height()) * cols + std::clamp(event.x() / cell, 0, cols - 1);
    if (index >= item_count()) return;
    auto mods = event.modifiers();
    if (multiple_ && (mods.ctrl || mods.shift)) choose(index, mods.ctrl, mods.shift);
    else if (index == selected_ && (!multiple_ || (marks_.size() == 1 && marks_.count(index)) ||
                                    (!can_mark(index) && marks_.empty())))
        activate_selection();
    else set_selected(index, true);
}

void ListBox::on_mouse_wheel(MouseEvent &event) {
    int cols = columns();
    int rows = (item_count() + cols - 1) / cols;
    first_ = std::clamp(first_ + event.wheel() * 2, 0, std::max(0, rows - visible_rows()));
    event.accept();
    update();
}

// Wrap by rendered advances, keeping a long unbroken filename on grapheme
// boundaries. The last row is bounded so it never covers the action buttons.
static void draw_message(Painter &p, Rect area, std::string_view text, const Font &font, Color color, int rows) {
    if (area.width <= 0 || area.height <= 0 || text.empty()) return;
    p.push_clip(area);
    area.height /= rows;
    for (; rows && !text.empty(); --rows, area.y += area.height) {
        auto line = text.substr(0, text.find('\n'));
        bool last = rows == 1 && line.size() < text.size();
        if (last || p.measure_text(line, font).width > area.width) {
            int width = area.width - (rows == 1 ? p.measure_text("…", font).width : 0);
            size_t lo = 0, hi = line.size();
            while (lo < hi) {
                size_t mid = (lo + hi + 1) / 2;
                size_t end = Utf8::grapheme_ceil(line, mid);
                if (p.measure_text(line.substr(0, end), font).width <= width) lo = end;
                else hi = mid - 1;
            }
            if (rows == 1) {
                p.draw_text(area, std::string(line.substr(0, lo)) + "…", font, color);
                break;
            }
            auto space = line.rfind(' ', lo);
            line = line.substr(0, space && space != line.npos ? space : lo);
        }
        p.draw_text(area, line, font, color);
        text.remove_prefix(line.size());
        if (!text.empty() && (text.front() == ' ' || text.front() == '\n')) text.remove_prefix(1);
    }
    p.pop_clip();
}

DialogPanel::DialogPanel() : Widget("DialogPanel"),
    alternative_(std::make_shared<Button>()),
    cancel_(std::make_shared<Button>(picker_text("Cancel"))), confirm_(std::make_shared<Button>()) {
    add_child(cancel_);
    add_child(alternative_);
    alternative_->set_visible(false);
    alternative_->on_click.connect([this]() {
        auto callback = std::move(alternate_callback_);
        dismiss();
        if (callback) callback();
    });
    add_child(confirm_);
    cancel_->on_click.connect([this]() { dismiss(); });
    confirm_->set_style(ButtonStyle::Primary);
    confirm_->on_click.connect([this]() {
        auto callback = std::move(callback_);
        dismiss();
        if (callback) callback();
    });
    set_visible(false);
}

void DialogPanel::present(std::string title, std::string message, std::string action,
                          std::function<void()> callback, std::string alternative,
                          std::function<void()> alternate_callback) {
    title_ = std::move(title);
    message_ = std::move(message);
    callback_ = std::move(callback);
    alternate_callback_ = std::move(alternate_callback);
    alternative_->set_text(std::move(alternative));
    alternative_->set_visible(bool(alternate_callback_));
    confirm_->set_text(std::move(action));
    set_visible(true);
    arrange(bounds());
    if (auto *win = window()) win->set_focus_scope(this);
    cancel_->set_focus();
    update();
}

void DialogPanel::dismiss() {
    if (!is_visible()) return;
    update();
    set_visible(false);
    if (auto *win = window()) {
        win->set_focus_scope(nullptr);
        win->set_focused_widget(nullptr);
    }
    callback_ = {};
    alternate_callback_ = {};
    on_dismissed();
}

void DialogPanel::arrange(Rect bounds) {
    Widget::arrange(bounds);
    int width = std::min(bounds.width - ui_px(24), ui_px(600));
    int height = std::min(bounds.height, ui_px(222));
    card_ = {(bounds.width - width) / 2, (bounds.height - height) / 2, width, height};
    int button_height = ThemeManager::instance().control_height();
    int x = card_.x + ui_px(20);
    int y = card_.bottom() - button_height - ui_px(16);
    int count = alternate_callback_ ? 3 : 2;
    int button_width = (card_.width - ui_px(40) - (count - 1) * ui_px(8)) / count;
    cancel_->set_bounds({x, y, button_width, button_height});
    if (alternate_callback_) {
        x += button_width + ui_px(8);
        alternative_->set_bounds({x, y, button_width, button_height});
    }
    confirm_->set_bounds({x + button_width + ui_px(8), y, button_width, button_height});
}

void DialogPanel::on_paint(Painter &painter) {
    const auto &theme = current_theme();
    painter.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
    painter.fill_rounded_rect(card_, theme.corner_radius_card(), theme.surface());
    painter.draw_rounded_rect(card_, theme.corner_radius_card(), theme.surface_border());
    painter.draw_text({card_.x + ui_px(20), card_.y + ui_px(13), card_.width - ui_px(40), ui_px(38)},
                      title_, theme.title_font(), theme.text_primary());
    draw_message(painter, {card_.x + ui_px(20), card_.y + ui_px(53), card_.width - ui_px(40),
                 cancel_->bounds().y - card_.y - ui_px(60)}, message_, theme.default_font(), theme.text_secondary(), 4);
}

void DialogPanel::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_Escape) { dismiss(); event.accept(); }
}

namespace {

std::string parent_dir(const std::string &value) {
    auto slash = value.find_last_of('/');
    return slash == 0 || slash == std::string::npos ? "/" : value.substr(0, slash);
}

std::string join_path(const std::string &dir, const std::string &name) {
    return dir == "/" ? dir + name : dir + "/" + name;
}

using DirectoryBookmarks::Bookmarks;
using DirectoryBookmarks::valid_bookmark;

// One worker per dialog. Only the mailbox and cancellation counter cross
// threads; in particular the worker never owns a Window or an Application.
std::string picker_key(std::string_view name) {
    std::string key;
    key.reserve(name.size());
    for (size_t i = 0; i < name.size();) {
        auto cp = towlower(StringUtils::decode_utf8(name, i));
        if (cp < 128) key += static_cast<char>(cp);
        else key += Utf8::encode(cp);
    }
    return key;
}

struct PickerIdentity {
    file_version_t object{}, link{};
    mode_t type{};
    bool multiple{};
    // Filesystems without a version counter still expose these via stat.
    off_t size{};
    timespec modified{}, changed{};

    static bool same(const file_version_t &a, const file_version_t &b) {
        return a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
    }
    bool operator==(const PickerIdentity &other) const {
        // Content edits don't change identity. A different link to the same
        // object, or the same link resolving to a replacement, does.
        return type == other.type && same(object, other.object) && same(link, other.link);
    }

    bool same_revision(const PickerIdentity &other) const {
        return *this == other && object.changes == other.object.changes && link.changes == other.link.changes &&
                (object.filesystem || (size == other.size && modified.tv_sec == other.modified.tv_sec &&
                modified.tv_nsec == other.modified.tv_nsec && changed.tv_sec == other.changed.tv_sec &&
                changed.tv_nsec == other.changed.tv_nsec));
    }

    static int version(const char *path, int fd, const struct stat &st, file_version_t &out) {
        int rc;
        do { rc = fd < 0 ? szpont_lversion(path, &out) : fversion(fd, &out); } while (rc && errno == EINTR);
        if (!rc) return out.inode == st.st_ino ? 0 : EAGAIN;
        if (errno != ENOTSUP && errno != ENOSYS) return errno;
        out = {0, st.st_ino, st.st_dev, 0};
        return 0;
    }

    int read(const std::string &name, int directory_fd = -1, bool follow_link = true,
             struct stat *metadata = nullptr) {
        if (name.size() >= 256) return ENAMETOOLONG;
        const char *path = name.c_str();
        struct stat st{};
        int rc;
        do { rc = lstat(path, &st); } while (rc && errno == EINTR);
        if (rc) return errno;
        multiple = !S_ISDIR(st.st_mode) && st.st_nlink > 1;
        bool symlink = S_ISLNK(st.st_mode);
        if (symlink) {
            if (!follow_link) return ELOOP;
            if (int error = version(path, -1, st, link)) return error;
            do { rc = stat(path, &st); } while (rc && errno == EINTR);
            if (rc) return errno;
        }
        type = st.st_mode & S_IFMT;
        if (!S_ISDIR(type) && !S_ISREG(type)) return EINVAL;
        size = st.st_size;
        modified = st.st_mtim;
        changed = st.st_ctim;
        if (metadata) *metadata = st;
        if (directory_fd >= 0 || !symlink) return version(path, directory_fd, st, object);
        int fd;
        do { fd = open(path, O_PATH | O_NONBLOCK | O_CLOEXEC); } while (fd < 0 && errno == EINTR);
        if (fd < 0) return errno;
        int error = version(path, fd, st, object);
        ::close(fd);
        return error;
    }
};

struct BookmarkJob : DirectoryBookmarks::Job {
    std::optional<file_version_t> history_version;
    std::optional<PickerBookmarkRepair::Repair> repair;
    PickerBookmarkRepair::Labels labels;
    PickerLocations::Places locations, original;
    PickerLocations::Watch watch;
    std::string folder, suggestion;
    file_version_t suggested_identity{};
    PickerIdentity expected;
    uint64_t visit{};
    bool changed{};
};

struct PickerViewProfile {
    using Fields = ProfileIO::Entries;
    const uid_t account = geteuid();
    std::string directory = ProfileIO::profile_directory();
    std::string name;
    const std::string location_key;
    // Only advance fields written by this dialog. Reading another writer's
    // location during a sort edit doesn't mean we visited that location.
    Fields base, dirty;
    std::map<std::string, std::optional<std::string>> conflicts;
    bool legacy{};
    mutable file_version_t pinned{};
    bool recovery_failed{};
    bool needs_sync{};

    bool pending() const { return !dirty.empty() || recovery_failed || needs_sync; }

    PickerViewProfile(bool save, const std::string &app)
        : name(save ? "file-picker-save" : "file-picker-open"),
          location_key(PickerLocations::location_key(account, app)) {}

    bool attached() const {
        if (account != geteuid() || account != getuid() || directory.empty() ||
            directory != ProfileIO::profile_directory()) return false;
        struct stat st{};
        if (lstat(directory.c_str(), &st)) return !pinned.filesystem && errno == ENOENT;
        file_version_t now{};
        if (!S_ISDIR(st.st_mode) || st.st_uid != account || (st.st_mode & 0022) ||
            szpont_lversion(directory.c_str(), &now) || !now.filesystem || now.inode != st.st_ino) return false;
        if (!pinned.filesystem) pinned = now;
        return PickerIdentity::same(now, pinned);
    }
};

// Encode the normalized suffix sets, not translated labels or positions. Hex
// keeps arbitrary extensions distinct from the INI and set delimiters.
std::string picker_filter_id(const FilePicker::Filter &filter) {
    auto extensions = filter.extensions;
    std::sort(extensions.begin(), extensions.end());
    extensions.erase(std::unique(extensions.begin(), extensions.end()), extensions.end());
    std::string id = "set";
    for (const auto &ext : extensions) {
        if (ext.empty()) continue;
        id += '.';
        for (unsigned char c : ext) {
            id += "0123456789abcdef"[c >> 4];
            id += "0123456789abcdef"[c & 15];
        }
    }
    return id;
}

bool read_picker_fields(int fd, ProfileIO::Entries &fields) {
    return ProfileIO::read_ini(fd, fields);
}

ProfileRead read_picker_view(PickerViewProfile &profile);

ProfileRead load_picker_view_profile(PickerViewProfile &profile) {
    auto state = read_picker_view(profile);
    profile.recovery_failed = state != ProfileRead::Loaded && state != ProfileRead::Missing;
    if (state != ProfileRead::Missing) return state;
    profile.legacy = true;

    // A legacy filter index has no associated collection of extensions.
    auto legacy = ProfileIO::read_profile<ProfileIO::Entries>("file-picker-view", {}, read_picker_fields);
    auto inherit = [&](const char *key, int maximum) {
        int value;
        profile.base[key] = ProfileIO::integer(legacy[key], 0, maximum, value) ? std::to_string(value) : "0";
    };
    inherit("sort", 3);
    inherit("descending", 1);
    inherit("hidden", 1);
    if (profile.name == "file-picker-open") inherit("recursive", 1);
    return state;
}

struct PickerSaveResult {
    ProfileSave state;
    int error{};
    bool recovery{};
};

PickerSaveResult picker_read_error(ProfileRead state) {
    if (state == ProfileRead::Conflict) return {ProfileSave::Conflict, 0, true};
    return {ProfileSave::Failed, errno == EACCES || errno == ENOSPC ? errno : EIO, true};
}

bool picker_revision(const file_version_t &a, const file_version_t &b) {
    return PickerIdentity::same(a, b) && a.changes == b.changes;
}

void advance_picker_fields(PickerViewProfile &profile, ProfileIO::Entries &fields) {
    for (const auto &entry : fields) profile.base.erase(entry.first);
    profile.base.merge(fields);
    profile.legacy = false;
}

// Confirm the exact publication under the writer lock, on both sides of fsync.
PickerSaveResult sync_picker(const PickerViewProfile &profile, const std::string &name,
                             const file_version_t &parent, const file_version_t &version) {
    auto path = profile.directory + "/" + name + ".conf";
    int fd = open(profile.directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return {ProfileSave::PublishedUnsynced, errno};
    auto verify = [&]() {
        file_version_t opened{}, named{}, target{};
        if (fversion(fd, &opened) || szpont_lversion(profile.directory.c_str(), &named) ||
            szpont_lversion(path.c_str(), &target)) return errno;
        return PickerIdentity::same(opened, parent) && PickerIdentity::same(named, parent) &&
               picker_revision(target, version) && profile.account == geteuid() ? 0 : EAGAIN;
    };
    int error = verify();
    if (!error && fsync(fd)) error = errno;
    if (!error) error = verify();
    if (close(fd) && !error) error = errno;
    if (error) return {error == EAGAIN ? ProfileSave::Conflict : ProfileSave::PublishedUnsynced, error};
    return {ProfileSave::Saved};
}

#include "PickerHistoryJournal.hpp"

ProfileRead open_picker_view(PickerJournal &journal, ProfileIO::Entries &fields) {
    return journal.open([&](int fd) {
        fields.clear();
        return read_picker_fields(fd, fields);
    }, [](const PickerJournal::Record &, int fd) {
        ProfileIO::Entries staged;
        return fd < 0 || read_picker_fields(fd, staged);
    });
}

ProfileRead read_picker_view(PickerViewProfile &profile) {
    PickerJournal journal(profile, profile.name);
    ProfileIO::Entries fields;
    auto result = open_picker_view(journal, fields);
    if (result == ProfileRead::Loaded) profile.base.swap(fields);
    return result;
}

PickerSaveResult save_picker_view_profile(PickerViewProfile &profile, bool retry) {
    PickerJournal journal(profile, profile.name);
    ProfileIO::Entries current;
    auto state = open_picker_view(journal, current);
    profile.recovery_failed = state != ProfileRead::Loaded && state != ProfileRead::Missing;
    if (profile.recovery_failed) return picker_read_error(state);
    // The last directory sync can fail *after* the intent was unlinked.
    // A clean journal alone is not proof that this publication is durable.
    if (profile.needs_sync) {
        if (state != ProfileRead::Loaded) return {ProfileSave::Conflict};
        auto result = sync_picker(profile, profile.name, profile.pinned, journal.version);
        if (result.state != ProfileSave::Saved) return result;
        profile.needs_sync = false;
    }

    bool conflict = false;
    ProfileIO::Entries edits;
    for (auto it = profile.dirty.begin(); it != profile.dirty.end();) {
        const auto &[key, value] = *it;
        auto old = profile.base.find(key), now = current.find(key);
        bool position = !key.compare(0, 9, "location.") && key.find(".filter:") == key.npos;
        bool changed = now == current.end() ? old != profile.base.end() && !profile.legacy :
                       old == profile.base.end() || now->second != old->second;
        if (now != current.end() && now->second == value) {
            profile.base[key] = value;
            profile.conflicts.erase(key);
            it = profile.dirty.erase(it);
            continue;
        }
        if (changed) {
            // F5 only resolves a conflict the user has already seen. A
            // further change since that notification needs another review.
            std::optional<std::string> observed;
            if (now != current.end()) observed = now->second;
            auto prior = profile.conflicts.find(key);
            if (!retry || prior == profile.conflicts.end() || prior->second != observed) {
                profile.conflicts[key] = std::move(observed);
                conflict = true;
                ++it;
                continue;
            }
            if (position) {
                // Acknowledge the newer visit only after an explicit retry.
                if (observed) profile.base[key] = *observed;
                else profile.base.erase(key);
                profile.conflicts.erase(key);
                it = profile.dirty.erase(it);
                continue;
            }
        }
        edits.insert(*it++);
    }
    if (edits.empty()) return {conflict ? ProfileSave::Conflict : ProfileSave::Saved};
    if (state == ProfileRead::Missing && profile.legacy) current = profile.base;
    for (const auto &[key, value] : edits) current[key] = value;
    bool handed_off = false;
    auto kind = profile.name == "file-picker-open" ? PickerJournal::OpenView : PickerJournal::SaveView;
    auto result = journal.publish(kind, 0, [&](FILE *stream) {
        size_t bytes = 0;
        for (const auto &[key, value] : current) {
            size_t length = key.size() + value.size() + 2;
            bytes += length;
            if (length > 2047 || bytes > 32768 ||
                fprintf(stream, "%s=%s\n", key.c_str(), value.c_str()) < 0) return false;
        }
        return true;
    }, [&](int fd) {
        ProfileIO::Entries actual;
        return read_picker_fields(fd, actual) && actual == current;
    }, handed_off);
    if (handed_off) {
        for (const auto &entry : edits) {
            profile.dirty.erase(entry.first);
            profile.conflicts.erase(entry.first);
        }
        advance_picker_fields(profile, edits);
        profile.recovery_failed = result.state != ProfileSave::Saved;
        profile.needs_sync = profile.recovery_failed;
    }
    if (conflict && result.state == ProfileSave::Saved) return {ProfileSave::Conflict};
    return result;
}

struct RecentDocument {
    std::string path;
    file_version_t file{}, parent{}, link{}, parent_link{};

    static RecentDocument capture(const std::string &path, const PickerIdentity &id, const PickerIdentity &folder) {
        return {path, id.object, folder.object, id.link, folder.link};
    }

    bool recordable() const {
        return valid_bookmark(path) && path.back() != '/' && file.filesystem && parent.filesystem &&
               (!link.inode || link.filesystem) && (!parent_link.inode || parent_link.filesystem);
    }

    bool same_file(const RecentDocument &other) const { return PickerIdentity::same(file, other.file); }
    bool revalidate() const;

    bool operator==(const RecentDocument &other) const {
        return path == other.path && picker_revision(file, other.file) && picker_revision(parent, other.parent) &&
               picker_revision(link, other.link) && picker_revision(parent_link, other.parent_link);
    }

    bool matches(const PickerIdentity &id, const PickerIdentity &folder) const {
        return PickerIdentity::same(file, id.object) && PickerIdentity::same(parent, folder.object) &&
               PickerIdentity::same(link, id.link) && PickerIdentity::same(parent_link, folder.link);
    }
};

struct RecentProfile {
    bool enabled{true};
    uint64_t epoch{};
    std::vector<RecentDocument> entries;

    // Fixed-width LP64 tokens followed by a length-prefixed path. Reject a
    // partial snapshot rather than accidentally resetting an opt-out.
    static bool load(int fd, RecentProfile &out) {
        struct stat st{};
        if (fstat(fd, &st) || st.st_uid != geteuid() || (st.st_mode & 077) || st.st_nlink != 1 ||
            st.st_size < 6 || st.st_size > 16384) return false;
        std::string bytes(st.st_size, '\0');
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = read(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        bool legacy = !bytes.compare(0, 4, "SZR1");
        if ((!legacy && bytes.compare(0, 4, "SZR2")) || (bytes[4] != '0' && bytes[4] != '1')) return false;
        out.enabled = bytes[4] == '1';
        size_t count = static_cast<unsigned char>(bytes[5]), pos = 6;
        if (!legacy) {
            if (bytes.size() - pos < sizeof(out.epoch)) return false;
            memcpy(&out.epoch, bytes.data() + pos, sizeof(out.epoch));
            pos += sizeof(out.epoch);
        }
        if (count > FilePicker::recent_limit || (!out.enabled && count)) return false;
        std::set<std::string> seen;
        while (count--) {
            file_version_t tokens[4];
            if (bytes.size() - pos < sizeof(tokens) + 1) return false;
            memcpy(tokens, bytes.data() + pos, sizeof(tokens));
            pos += sizeof(tokens);
            size_t len = static_cast<unsigned char>(bytes[pos++]);
            if (bytes.size() - pos < len) return false;
            auto path = bytes.substr(pos, len);
            if (!valid_bookmark(path) || path.back() == '/' || !seen.insert(path).second ||
                !tokens[0].filesystem || !tokens[1].filesystem) return false;
            out.entries.push_back({std::move(path), tokens[0], tokens[1], tokens[2], tokens[3]});
            pos += len;
        }
        return pos == bytes.size();
    }

    bool write(FILE *stream) const {
        if (fprintf(stream, "SZR2%d", int(enabled)) != 5 || fputc(int(entries.size()), stream) == EOF ||
            fwrite(&epoch, sizeof(epoch), 1, stream) != 1) return false;
        for (const auto &item : entries) {
            file_version_t tokens[]{item.file, item.parent, item.link, item.parent_link};
            if (fwrite(tokens, sizeof(tokens), 1, stream) != 1 || fputc(int(item.path.size()), stream) == EOF ||
                fwrite(item.path.data(), item.path.size(), 1, stream) != 1) return false;
        }
        return true;
    }
};

ProfileRead open_recent(PickerJournal &journal, RecentProfile &current) {
    return journal.open([&](int fd) {
        current = {};
        return RecentProfile::load(fd, current);
    }, [&](const PickerJournal::Record &record, int fd) {
        RecentProfile staged;
        const auto kind = record.operation;
        bool policy = kind == PickerJournal::Clear || kind == PickerJournal::Disable || kind == PickerJournal::Enable;
        if (policy && record.epoch == UINT64_MAX) return false;
        auto expected = record.epoch + policy;
        if (fd >= 0) {
            if (current.epoch != record.epoch || !RecentProfile::load(fd, staged)) return false;
            if ((!policy && !current.enabled) || (kind == PickerJournal::Enable && current.enabled)) return false;
            if (kind == PickerJournal::Clear && staged.enabled != current.enabled) return false;
        } else if (!picker_revision(journal.version, record.staged)) {
            return current.epoch >= expected;
        }
        const auto &next = fd >= 0 ? staged : current;
        return next.epoch == expected && (!policy || next.entries.empty()) &&
               (kind == PickerJournal::Clear || next.enabled == (kind != PickerJournal::Disable));
    });
}

struct RecentRelocation;
bool merge_recent(RecentProfile &, const RecentRelocation &, bool);

struct RecentEdit {
    using Kind = PickerJournal::Kind;
    static constexpr Kind Add = PickerJournal::Add, Remove = PickerJournal::Remove, Clear = PickerJournal::Clear,
                          Enable = PickerJournal::Enable, Disable = PickerJournal::Disable;
    Kind kind;
    std::vector<RecentDocument> items;
    uint64_t epoch{};
    bool handed_off{};
    bool started{};
    // A repair publishes an ordinary Add snapshot, but only in place of
    // the exact entry observed before the location picker was opened.
    std::shared_ptr<const RecentDocument> original{};
    bool confirmed{};
    std::shared_ptr<const RecentRelocation> batch{};

    bool barrier() const { return kind == Clear || kind == Disable; }

    PickerSaveResult apply(const PickerViewProfile &profile, const std::string &name) {
        PickerJournal journal(profile, name);
        RecentProfile current;
        auto read = open_recent(journal, current);
        if (read == ProfileRead::Conflict || read == ProfileRead::Unreadable) return picker_read_error(read);
        // A new opt-out covers everything visible at its first locked edit.
        // A delayed retry must not cross another user's policy boundary.
        if (!started && barrier()) epoch = current.epoch;
        started = true;
        if (handed_off) {
            if (read != ProfileRead::Loaded) return {ProfileSave::Conflict};
            return sync_picker(profile, name, profile.pinned, journal.version);
        }
        if (current.epoch != epoch || ((kind == Add || kind == Remove) && !current.enabled))
            return {ProfileSave::Saved};
        if ((barrier() || kind == Enable) && epoch == UINT64_MAX) return {ProfileSave::Failed, EOVERFLOW};
        if (barrier()) {
            current.entries.clear();
            if (kind == Disable) current.enabled = false;
            ++current.epoch;
        } else if (kind == Enable) {
            if (current.enabled) return {ProfileSave::Saved};
            current.enabled = true;
            ++current.epoch;
        } else if (batch) {
            if (!merge_recent(current, *batch, kind == Remove)) return {ProfileSave::Saved};
        } else if (original) {
            auto &entries = current.entries;
            auto slot = std::find(entries.begin(), entries.end(), *original);
            if (slot == entries.end() || items.size() != 1) return {ProfileSave::Saved};
            const auto &next = items.front();
            if ((!confirmed && !original->same_file(next)) || !next.revalidate()) return {ProfileSave::Saved};
            *slot = next;
            // Remove an existing destination without promoting the repaired entry.
            auto duplicate = std::find_if(entries.begin(), entries.end(), [&](const RecentDocument &item) {
                return &item != &*slot && item.path == next.path;
            });
            if (duplicate != entries.end()) entries.erase(duplicate);
        } else {
            auto &entries = current.entries;
            auto end = std::remove_if(entries.begin(), entries.end(), [&](const RecentDocument &old) {
                return std::any_of(items.begin(), items.end(), [&](const RecentDocument &item) {
                    return kind == Add ? item.path == old.path : item == old;
                });
            });
            if (kind == Remove && end == entries.end()) return {ProfileSave::Saved};
            entries.erase(end, entries.end());
            if (kind == Add) entries.insert(entries.begin(), items.begin(), items.end());
            if (entries.size() > FilePicker::recent_limit) entries.resize(FilePicker::recent_limit);
        }
        return journal.publish(kind, epoch, [&](FILE *stream) { return current.write(stream); }, [&](int fd) {
            RecentProfile actual;
            return RecentProfile::load(fd, actual) && actual.enabled == current.enabled &&
                   actual.epoch == current.epoch && actual.entries == current.entries;
        }, handed_off);
    }
};

struct PickerSnapshot {
    struct Location {
        std::string path;
        PickerIdentity parent;
    };
    struct Row {
        ListEntry entry;
        std::string key;
        PickerIdentity identity;
        std::shared_ptr<const Location> location{};
        off_t size{};
        timespec modified{};
        std::string document_type{};
        std::shared_ptr<const RecentDocument> recent{};
        std::string preview{};
        bool changed{};
        // Offsets describe only generated metadata, never the filename,
        // search excerpt or relative path in the immutable scanner result.
        const char *detail_key{};
        size_t detail_offset{};
        enum class Date { Hidden, Metadata, BeforeText } date_style{};

        static Row scanned(std::string name, std::string key, PickerIdentity id, const struct stat &st,
                           std::shared_ptr<const Location> location = {}, std::string relative = {}) {
            bool folder = S_ISDIR(id.type);
            auto dot = key.rfind('.');
            std::string type;
            if (!folder && dot != std::string::npos && dot && dot + 1 < key.size()) type = key.substr(dot);

            // Scans can outlive a presentation revision. Keep only the suffix.
            std::string detail;
            if (!folder) {
                detail += " · " + std::to_string(st.st_size) + " B · ";
                detail += type;
            }
            auto offset = detail.size();
            if (!relative.empty()) detail += " · " + relative;
            Row row{{std::move(name), std::move(detail), folder ? ":folder" : ":file"},
                    std::move(key), id, std::move(location), st.st_size, st.st_mtim, std::move(type)};
            row.detail_offset = offset;
            row.detail_key = folder ? " · Folder" : row.document_type.empty() ? "File" : nullptr;
            row.date_style = Date::Metadata;
            return row;
        }
    };
    using Rows = std::vector<Row>;
    using Choice = std::shared_ptr<const Row>;
    PickerIdentity folder;
    std::shared_ptr<const Rows> rows;
    std::vector<size_t> visible;
    // Keep the local listing available when leaving recursive search.
    std::vector<std::shared_ptr<const Row>> results;
};

// A single INI field keeps the directory and both cursors together when
// concurrent dialogs merge edits. Basenames cannot contain the separator.
struct PickerPosition {
    std::string directory;
    PickerIdentity folder;
    std::string top, focus;

    static std::string token(const PickerIdentity &id) {
        const auto &v = id.object;
        return std::to_string(v.filesystem) + "." + std::to_string(v.inode) + "." + std::to_string(v.generation);
    }

    static std::string cursor(const PickerIdentity &id, const std::string &name) {
        if (name.find_first_of("\r\n") != std::string::npos) return {};
        return token(id) + ":" + name;
    }

    static std::string cursor(const PickerSnapshot::Choice &row) {
        return row && !row->location ? cursor(row->identity, row->entry.title) : std::string{};
    }

    std::string encode() const {
        return token(folder) + "/" + top + "/" + focus + "/" + directory + "/";
    }

    bool decode(const std::string &value) {
        auto a = value.find('/');
        if (a == value.npos) return false;
        auto b = value.find('/', a + 1);
        if (b == value.npos) return false;
        auto c = value.find('/', b + 1);
        if (c == value.npos || c + 2 >= value.size() || value.back() != '/') return false;
        directory = PickerLocations::directory(value.substr(c + 1, value.size() - c - 2));
        if (directory.empty() || folder.read(directory) || token(folder) != value.substr(0, a)) return false;
        top = value.substr(a + 1, b - a - 1);
        focus = value.substr(b + 1, c - b - 1);
        return true;
    }
};

struct DocumentVersion {
    PickerIdentity file, parent;

    bool same_parent(const DocumentVersion &other) const {
        // Adding an unrelated sibling must not invalidate an approved file.
        return parent == other.parent && parent.link.changes == other.parent.link.changes;
    }
};

struct CollectionIssue {
    const char *reason{};
    std::optional<DocumentVersion> observed; // Exactly the revision offered for review.
};

#include "PickerCollections.hpp"
#include "PickerReveal.hpp"
#include "PickerClipboard.hpp"
#include "PickerClipboardExport.hpp"
#include "PickerDraftRecovery.hpp"
#include "PickerDestination.hpp"
#include "PickerCollectionExport.hpp"
#include "PickerWorkingCopy.hpp"
#include "PickerProjectScan.hpp"
#include "PickerCollectionMerge.hpp"
#include "PickerSetAppend.hpp"
#include "RecentRelocation.hpp"

struct DocumentPreview {
    struct Match {
        size_t line, column; // One-based scalar coordinates, independent of file encoding.
        std::string before, text, after;
    };
    enum class Encoding { Auto, Windows, Latin2 };
    std::string format;
    std::vector<std::string> lines;
    Encoding alternative{Encoding::Auto};
    std::vector<Match> matches{};
    bool truncated{};
    std::shared_ptr<BitmapSurface> thumbnail{};

    static const char *name(Encoding encoding) {
        return encoding == Encoding::Windows ? "Windows-1250" : "ISO-8859-2";
    }

    static DocumentPreview identify(std::string_view bytes) {
        auto starts = [&](std::string_view magic) { return bytes.substr(0, magic.size()) == magic; };
        if (bytes.empty()) return {picker_text("Empty file"), {}};
        if (starts("\x89PNG\r\n\x1a\n")) {
            auto dimension = [&](size_t offset) {
                unsigned value = 0;
                for (auto c : bytes.substr(offset, 4)) value = value * 256 + static_cast<unsigned char>(c);
                return std::to_string(value);
            };
            if (bytes.size() >= 24 && bytes.substr(12, 4) == "IHDR")
                return {"PNG", {dimension(16) + " × " + dimension(20) + " px"}};
            return {"PNG", {}};
        }
        if (starts("\xff\xd8\xff")) return {"JPEG", {}};
        if (starts("GIF87a") || starts("GIF89a")) return {"GIF", {}};
        if (bytes.size() >= 12 && starts("RIFF") && bytes.substr(8, 4) == "WEBP") return {"WebP", {}};
        if (starts("%PDF-")) return {"PDF", {}};
        if (starts("PK\003\004") || starts("PK\005\006")) return {"ZIP", {}};
        if (starts("\x1f\x8b")) return {"gzip", {}};
        if (starts("\177ELF")) return {"ELF", {}};

        return {};
    }

    struct LegacyProbe {
        bool windows = true, latin2 = true;
        int preference = 0;

        void feed(std::string_view bytes) {
            namespace Legacy = SzpontDesktop::LegacyText;
            constexpr std::u32string_view polish = U"ĄĆĘŁŃÓŚŹŻąćęłńóśźż";
            for (unsigned char byte : bytes) {
                auto w = Legacy::windows1250.decode(byte), l = Legacy::iso88592.decode(byte);
                windows &= w != 0;
                latin2 &= l != 0;
                if (!windows && !latin2) break;
                if (w != l) preference += (polish.find(w) != polish.npos) - (polish.find(l) != polish.npos);
            }
        }

        Encoding choose(Encoding choice = Encoding::Auto) const {
            if (!windows) return latin2 ? Encoding::Latin2 : Encoding::Auto;
            if (!latin2) return Encoding::Windows;
            if (choice != Encoding::Auto) return choice;
            return preference < 0 ? Encoding::Latin2 : Encoding::Windows;
        }
    };

    static std::string_view utf8_prefix(std::string_view bytes) {
        // Only a sample boundary may split a scalar. Validate the entire
        // sample, even past the visible lines, before exposing any text.
        if (!bytes.empty()) {
            size_t last = Utf8::previous(bytes, bytes.size());
            unsigned char c = bytes[last];
            size_t need = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc2 ? 2 : 1;
            if (c <= 0xf4 && bytes.size() - last < need) {
                // A continuation already outside the scalar's legal range
                // isn't a valid UTF-8 prefix, even at the sample boundary.
                unsigned char next = last + 1 < bytes.size() ? bytes[last + 1] : 0;
                if (!next || !((c == 0xe0 && next < 0xa0) || (c == 0xed && next >= 0xa0) ||
                               (c == 0xf0 && next < 0x90) || (c == 0xf4 && next >= 0x90)))
                    bytes = bytes.substr(0, last);
            }
        }
        return bytes;
    }

    // Return the number of complete bytes consumed. Only a non-final block
    // may leave a trailing partial scalar for the next read.
    template<class Emit>
    static size_t scalars(std::string_view bytes, bool partial, bool wide, bool le, Encoding choice, Emit emit) {
        namespace Legacy = SzpontDesktop::LegacyText;
        const Legacy::CodePage *page = nullptr;
        if (choice != Encoding::Auto)
            page = choice == Encoding::Windows ? &Legacy::windows1250 : &Legacy::iso88592;
        auto unit = [&](size_t i) -> unsigned {
            unsigned char a = bytes[i], b = bytes[i + 1];
            return le ? a + 256u * b : b + 256u * a;
        };
        for (size_t i = 0; i < bytes.size();) {
            unsigned cp;
            if (page) cp = page->decode(bytes[i++]);
            else if (!wide) cp = StringUtils::decode_utf8(bytes, i);
            else {
                if (i + 2 > bytes.size()) {
                    return partial ? i : bytes.npos;
                }
                cp = unit(i);
                i += 2;
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    if (partial && i + 2 > bytes.size()) return i - 2;
                    if (i + 2 > bytes.size() || unit(i) < 0xdc00 || unit(i) > 0xdfff) return bytes.npos;
                    cp = 0x10000 + ((cp - 0xd800) << 10) + unit(i) - 0xdc00;
                    i += 2;
                } else if (cp >= 0xdc00 && cp <= 0xdfff) return bytes.npos;
            }
            if (cp == '\f') cp = '\n';
            if ((cp < 32 && cp != '\r' && cp != '\n' && cp != '\t') || (cp >= 127 && cp < 160)) return bytes.npos;
            emit(cp);
        }
        return bytes.size();
    }

    static DocumentPreview decode(std::string_view bytes, bool partial, Encoding choice = Encoding::Auto) {
        auto result = identify(bytes);
        if (!result.format.empty()) return result;
        bool le = bytes.substr(0, 2) == "\xff\xfe", wide = le || bytes.substr(0, 2) == "\xfe\xff";
        bool bom = bytes.substr(0, 3) == "\xef\xbb\xbf";
        result.format = wide ? (le ? "UTF-16 LE" : "UTF-16 BE") : "UTF-8";
        result.lines.emplace_back();
        bytes.remove_prefix(wide ? 2 : bom ? 3 : 0);
        const auto sample = bytes;
        if (!wide && partial) bytes = utf8_prefix(bytes);
        auto binary = [] { return DocumentPreview{picker_text("Binary data"), {}}; };
        if (!wide && !Utf8::valid(bytes)) {
            if (bom) return binary();
            bytes = sample;
            LegacyProbe probe;
            probe.feed(bytes);
            choice = probe.choose(choice);
            if (choice == Encoding::Auto) return binary();
            if (probe.windows && probe.latin2)
                result.alternative = choice == Encoding::Windows ? Encoding::Latin2 : Encoding::Windows;
            result.format = name(choice);
            if (result.alternative != Encoding::Auto) result.format += " ?";
        } else choice = Encoding::Auto;
        bool cr = false, clipped = partial;
        bool lf = false, crlf = false, lone_cr = false;
        size_t line = 0;
        auto used = scalars(bytes, partial, wide, le, choice, [&](unsigned cp) {
            if (cr && cp != '\n') lone_cr = true;
            if (cp == '\n') (cr ? crlf : lf) = true;
            if (cp == '\r' || cp == '\n') {
                if (!(cr && cp == '\n') && ++line < 12) result.lines.emplace_back();
                cr = cp == '\r';
                return;
            }
            cr = false;
            if (cp == '\t') cp = ' ';
            // Keep one scalar of lookahead to detect a cluster spanning the limit.
            if (line >= 12 || result.lines.back().size() > 256) clipped = true;
            else result.lines.back() += Utf8::encode(cp);
        });
        if (used == bytes.npos) return binary();
        if (cr && !partial) lone_cr = true;
        if (lf) result.format += " · LF";
        if (crlf) result.format += " · CRLF";
        if (lone_cr) result.format += " · CR";
        for (auto &text : result.lines) {
            if (text.size() > 256) {
                size_t end = 256;
                while (end && !Utf8::grapheme_boundary(text, end)) --end;
                text.resize(end);
                clipped = true;
            } else if (partial && choice == Encoding::Auto && line < 12 && &text == &result.lines.back() && !text.empty()) {
                // The unread suffix could extend the last Unicode cluster.
                text.resize(Utf8::previous_grapheme(text, text.size()));
            }
        }
        if (clipped) result.format += " …";
        return result;
    }
};

#include "PickerPositions.hpp"
#include "PickerCloseState.hpp"
#include "PickerDirectoryTree.hpp"
#include "PickerRenameJournal.hpp"

struct PickerIO {
    using Rename = PickerRenameJournal;
    enum class Action { Initial, Browse, Open, Save, Refresh, Create, Rename, Filter, Search, SortSearch, Recent,
                        Collect, VerifyCollection, Preview, Paste, InspectDestination, CheckDirectory, WorkingCopy };
    enum class DropMode { Open, Save, Directory };
    enum class Publication { Unpublished, Uncertain, Published, SyncFailed };
    using Tree = PickerDirectoryTree;
    enum class Sort { Name, Modified, Size, Type };
    enum class SaveChoice { Inspect, Replace, KeepBoth, Recheck };
    struct Job {
        Action action;
        Sort sort{Sort::Name};
        bool descending{};
        uint64_t generation;
        std::string target, initial_name, folder_name;
        std::string filter_key;
        std::vector<std::string> filter_ids;
        std::optional<PickerPosition> position;
        std::string save_extension;
        PickerDestination destination;
        PickerIdentity parent;
        std::optional<PickerIdentity> checked, rescan;
        std::optional<file_version_t> bookmark;
        PickerLocations::Places places;
        std::string relocation_hint;
        bool hidden{};
        Tree tree;
        Tree::Operation tree_operation{Tree::Operation::Review};
        Publication publication{Publication::Unpublished};
        Rename::Request rename_request{Rename::Request::Start};
        std::optional<Rename::Intent> pending_rename;
        int watch{-1};
        ~Job() { if (watch >= 0) ::close(watch); }
        PickerSnapshot snapshot;
        std::optional<PickerSnapshot::Row> expected, restore;
        std::vector<CollectedDocument> documents;
        std::optional<X11Backend::SelectionData> clipboard;
        std::optional<PickerClipboardExport> clipboard_export;
        std::vector<std::string> dropped;
        DropMode drop_mode{DropMode::Open};
        bool verified_open{}; // revalidate a single approval at the close fence
        std::optional<PickerProjectScan> project;
        std::vector<ListEntry> skipped_files;
        bool cut{};
        size_t duplicates{};
        bool track_renames{};
        std::map<std::string_view, int> by_name;
        std::map<std::pair<unsigned long, unsigned long>, int> unique_files;
        std::vector<FilePicker::OpenFile> paths;
        std::vector<CollectionIssue> issues;
        std::optional<PickerExportPlan> export_plan;
        std::optional<PickerExportPlan> working_copy;
        std::shared_ptr<std::atomic<bool>> copy_cancel;
        bool pending_copy{};
        bool pending_export{};
        std::optional<file_version_t> append_catalogue;
        std::optional<size_t> filter_from;
        std::optional<CollectionRelocation> relocation;
        std::string failure;
        uint64_t revision{};
        std::string filter_query;
        bool by_content{}, match_case{}, subfolders{};
        std::optional<FilePicker::Filter> filter;
        int selected{-1}, matched{-1}, folders{};
        bool conflict{}, lost_selection{}, preserve_view{};
        bool partial{}, limited{}, skipped{}, recursive{};
        std::unique_ptr<Job> next_retired;
        int error{};
        bool accepted{};
        bool remember{};
        std::optional<uint64_t> recent_epoch;
        uint64_t displayed_epoch{};
        std::optional<RecentDocument> repaired;
        std::optional<RecentRelocation> history_review;
        std::shared_ptr<const RecentRelocation> submitted_history;
        bool pruning{};
        file_version_t history_version{};
        bool review_only{};
        bool open_after_collect{};
        SaveChoice save_choice{SaveChoice::Inspect};
        bool save_preview{};
        Size thumbnail_box{};
        std::string save_input;
        DocumentPreview preview;
        DocumentPreview::Encoding encoding{DocumentPreview::Encoding::Auto};

        bool precedes(const PickerSnapshot::Row &a, const PickerSnapshot::Row &b) const {
            if (S_ISDIR(a.identity.type) != S_ISDIR(b.identity.type)) return S_ISDIR(a.identity.type);
            const auto &left = descending ? b : a;
            const auto &right = descending ? a : b;
            if (sort == Sort::Size && !S_ISDIR(left.identity.type) && left.size != right.size)
                return left.size < right.size;
            if (sort == Sort::Modified) {
                if (left.modified.tv_sec != right.modified.tv_sec)
                    return left.modified.tv_sec < right.modified.tv_sec;
                if (left.modified.tv_nsec != right.modified.tv_nsec)
                    return left.modified.tv_nsec < right.modified.tv_nsec;
            }
            if (sort == Sort::Type && left.document_type != right.document_type)
                return left.document_type < right.document_type;
            if (left.key != right.key) return left.key < right.key;
            if (left.entry.title != right.entry.title) return left.entry.title < right.entry.title;
            if (left.location && right.location && left.location->path != right.location->path)
                return left.location->path < right.location->path;
            if (left.identity.object.filesystem != right.identity.object.filesystem)
                return left.identity.object.filesystem < right.identity.object.filesystem;
            return left.identity.object.inode < right.identity.object.inode;
        }

        void sort_results() {
            std::sort(snapshot.results.begin(), snapshot.results.end(), [this](const auto &a, const auto &b) {
                return precedes(*a, *b);
            });
        }
    };

    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
    std::atomic<uint64_t> generation{0};
    std::unique_ptr<Job> pending, ready, retired;
    std::unique_ptr<BookmarkJob> bookmark_pending, bookmark_ready;
    std::unique_ptr<CollectionEdit> sets_pending, sets_ready;
    PickerViewProfile profile;
    PickerDraftStore drafts;
    std::unique_ptr<PickerDraft> draft_pending, draft_ready;
    const uid_t account = profile.account;
    const bool temporary = profile.directory.empty();
    const std::string home;
    const std::string recent_name = "file-picker-recent-" + std::to_string(account);
    std::list<RecentEdit> recent_pending;
    std::optional<uint64_t> recent_epoch;
    std::optional<PickerSaveResult> recent_result;
    bool recent_retry{};
    ProfileIO::Entries view_pending, view_ready;
    std::optional<PickerSaveResult> view_result;
    ThemeManager::Region zone_pending;
    struct Presentation {
        uint64_t revision{};
        std::shared_ptr<const PickerTimeZone> zone;
    } zone_ready;
    bool view_retry{};
    std::map<std::string, PickerPosition> positions;
    PickerSnapshot discarded;
    bool stopping{};
    std::shared_ptr<PickerReveal::Batch> reveal_pending;
    std::atomic<bool> stop_reveal{};

    void queue_reveal(const std::shared_ptr<PickerReveal::Batch> &batch) {
        pthread_mutex_lock(&mutex);
        reveal_pending = batch;
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }
    bool finish_pending{}, finish_ready{}, abandon{}, withdraw_open{};

    PickerIO(bool save, const std::string &app, const std::string &home_path, const std::string &purpose)
        : profile(save, app), drafts(app, purpose), home(home_path) {}

    ~PickerIO() {
        if (fd >= 0) ::close(fd);
        pthread_cond_destroy(&wake);
        pthread_mutex_destroy(&mutex);
    }

    static int start(const std::shared_ptr<PickerIO> &io) {
        if (io->fd < 0) return errno;
        pthread_attr_t attr;
        int error = pthread_attr_init(&attr);
        if (error) return error;
        error = pthread_attr_setstacksize(&attr, 512 * 1024);
        if (!error) error = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (!error) {
            pthread_t thread;
            auto *owner = new std::shared_ptr<PickerIO>(io);
            pthread_mutex_lock(&drain_lock);
            if (drain_pid != getpid()) {
                workers = nullptr;
                if (std::atexit(finish_drains)) error = ENOMEM;
                else drain_pid = getpid();
            }
            if (!error) error = pthread_create(&thread, &attr, [](void *arg) -> void * {
                std::unique_ptr<std::shared_ptr<PickerIO>> owner(static_cast<std::shared_ptr<PickerIO> *>(arg));
                (*owner)->run();
                pthread_mutex_lock(&drain_lock);
                auto **link = &workers;
                while (*link != owner->get()) link = &(*link)->next_worker;
                *link = (*owner)->next_worker;
                owner.reset();
                if (!workers) pthread_cond_signal(&drained);
                pthread_mutex_unlock(&drain_lock);
                return nullptr;
            }, owner);
            if (!error) {
                io->next_worker = workers;
                workers = io.get();
            }
            pthread_mutex_unlock(&drain_lock);
            if (error) delete owner;
        }
        pthread_attr_destroy(&attr);
        return error;
    }

    // Closing a picker must not block X11 on a filesystem lock. Only normal
    // process exit stops and waits for all workers, including still-open pickers.
    inline static pthread_mutex_t drain_lock = PTHREAD_MUTEX_INITIALIZER;
    inline static pthread_cond_t drained = PTHREAD_COND_INITIALIZER;
    inline static PickerIO *workers{};
    PickerIO *next_worker{};
    inline static pid_t drain_pid{};

    static void finish_drains() {
        if (drain_pid != getpid()) return;
        pthread_mutex_lock(&drain_lock);
        for (auto *worker = workers; worker; worker = worker->next_worker) worker->stop();
        while (workers) pthread_cond_wait(&drained, &drain_lock);
        pthread_mutex_unlock(&drain_lock);
    }

    void stop(bool resolved = false) {
        stop_reveal = true;
        ++generation;
        pthread_mutex_lock(&mutex);
        stopping = true;
        abandon |= resolved;
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    // The UI freezes producers first. Cancelling a scan does not stop the
    // writer: this fence follows the current batch and every queued edit.
    void finish(bool retry_view = false, bool retry_history = false, std::optional<RecentEdit> selection = {}) {
        std::list<RecentEdit> batch;
        if (selection && !temporary) batch.push_back(std::move(*selection));
        ++generation;
        pthread_mutex_lock(&mutex);
        recent_pending.splice(recent_pending.end(), batch);
        finish_pending = true;
        view_retry |= retry_view;
        recent_retry |= retry_history;
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    void withdraw_selection() {
        pthread_mutex_lock(&mutex);
        withdraw_open = true;
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    void request(std::unique_ptr<Job> job) {
        job->generation = ++generation;
        pthread_mutex_lock(&mutex);
        pending = std::move(job);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    // Changing presentation must not supersede a scan or save validation.
    void request_zone(ThemeManager::Region region) {
        pthread_mutex_lock(&mutex);
        zone_pending = std::move(region);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    // Bookmark edits survive navigation cancellation. The UI submits at most
    // one at a time, independently of the replaceable scan mailbox.
    void bookmarks(std::unique_ptr<BookmarkJob> job) {
        pthread_mutex_lock(&mutex);
        bookmark_pending = std::move(job);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    void queue_draft(std::unique_ptr<PickerDraft> next) {
        pthread_mutex_lock(&mutex);
        // Coalesce rapid reorders without dropping the first recovery lease.
        if (draft_pending && !next->lease && !next->scan) next->lease = std::move(draft_pending->lease);
        draft_pending.swap(next);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    void edit_sets(std::unique_ptr<CollectionEdit> edit) {
        pthread_mutex_lock(&mutex);
        sets_pending = std::move(edit);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    void change_view(const std::string &key, const std::string &value) {
        if (temporary) return;
        ProfileIO::Entries edit{{key, value}};
        pthread_mutex_lock(&mutex);
        view_pending.erase(key);
        view_pending.merge(edit);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    void remember_position(const std::string &filter, PickerPosition position) {
        if (temporary || profile.location_key.empty() || !valid_bookmark(position.directory)) return;
        std::map<std::string, PickerPosition> edit;
        auto key = profile.location_key + "." + filter;
        edit.emplace(key, std::move(position));
        pthread_mutex_lock(&mutex);
        positions.erase(key);
        positions.merge(edit);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    void edit_recent(RecentEdit edit) {
        if (temporary) return;
        std::list<RecentEdit> queued;
        queued.push_back(std::move(edit));
        pthread_mutex_lock(&mutex);
        recent_pending.splice(recent_pending.end(), queued);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    void retry_profiles(bool view, bool recent) {
        pthread_mutex_lock(&mutex);
        view_retry |= view;
        recent_retry |= recent;
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    std::unique_ptr<Job> take(std::unique_ptr<BookmarkJob> &bookmarks, std::unique_ptr<CollectionEdit> &sets,
                              std::unique_ptr<PickerDraft> &draft, ProfileIO::Entries &view, bool &finished,
                              std::optional<PickerSaveResult> &result, std::optional<PickerSaveResult> &history,
                              Presentation &presentation) {
        eventfd_t count;
        while (eventfd_read(fd, &count) < 0 && errno == EINTR) {}
        pthread_mutex_lock(&mutex);
        auto job = std::move(ready);
        presentation = std::move(zone_ready);
        bookmarks = std::move(bookmark_ready);
        sets = std::move(sets_ready);
        draft = std::move(draft_ready);
        view.swap(view_ready);
        result.swap(view_result);
        history.swap(recent_result);
        finished = finish_ready;
        finish_ready = false;
        pthread_mutex_unlock(&mutex);
        return job;
    }

    // Free the old list (or a partial scan) outside the event loop.
    void retire(std::unique_ptr<Job> job) {
        pthread_mutex_lock(&mutex);
        job->next_retired = std::move(retired);
        retired = std::move(job);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    bool read_recent(RecentProfile &data, file_version_t *version = nullptr) {
        recent_epoch.reset();
        if (temporary) {
            data.enabled = false;
            return true;
        }
        bool ok = false;
        PickerSaveResult result{ProfileSave::Failed, ENOMEM, true};
        try {
            PickerJournal journal(profile, recent_name);
            auto state = open_recent(journal, data);
            if (version) *version = journal.version;
            ok = state == ProfileRead::Loaded || state == ProfileRead::Missing;
            result = ok ? PickerSaveResult{ProfileSave::Saved} : picker_read_error(state);
            if (ok && data.enabled) recent_epoch = data.epoch;
        } catch (const std::bad_alloc &) {}
        pthread_mutex_lock(&mutex);
        recent_result = result;
        pthread_mutex_unlock(&mutex);
        while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
        return ok;
    }

    void drain_recent(std::list<RecentEdit> &edits, bool done) {
        PickerSaveResult result{ProfileSave::Saved};
        while (!edits.empty()) {
            auto &edit = edits.front();
            for (int attempt = 0; attempt < 4; ++attempt) {
                try { result = edit.apply(profile, recent_name); }
                catch (const std::bad_alloc &) { result = {ProfileSave::Failed, ENOMEM}; }
                if (result.state == ProfileSave::Saved || result.error == EACCES ||
                    (!done && result.state != ProfileSave::Conflict)) break;
            }
            if (result.state != ProfileSave::Saved) break;
            edits.pop_front();
        }
        if (done) return;
        pthread_mutex_lock(&mutex);
        recent_result = result;
        pthread_mutex_unlock(&mutex);
        while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
    }

    void run() {
        // Deliver preferences before any listing. The worker owns the base
        // snapshot and survives the widget until the final edits are drained.
        try {
            auto state = temporary ? ProfileRead::Missing : load_picker_view_profile(profile);
            auto error = picker_read_error(state);
            auto initial = profile.base;
            pthread_mutex_lock(&mutex);
            view_ready.swap(initial);
            if (profile.recovery_failed) view_result = error;
            pthread_mutex_unlock(&mutex);
            while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
            // Bind additions to the policy observed before this picker starts
            // accepting documents, not the policy at delayed close time.
            RecentProfile data;
            read_recent(data);
            if (!temporary) PickerCollectionJournal::recover(profile);
        } catch (const std::bad_alloc &) {
            profile.recovery_failed = true;
            pthread_mutex_lock(&mutex);
            view_result = PickerSaveResult{ProfileSave::Failed, ENOMEM, true};
            pthread_mutex_unlock(&mutex);
            while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
        }
        // Failed heads stay here until F5, a new edit or final drain. They
        // must neither spin the worker nor be overtaken by later requests.
        std::list<RecentEdit> edits;
        std::map<std::string, PickerPosition> visits;
        for (;;) {
            ProfileIO::Entries changes;
            pthread_mutex_lock(&mutex);
            while (!pending && !reveal_pending && !zone_pending && !bookmark_pending && !sets_pending && !draft_pending && recent_pending.empty() && !retired && view_pending.empty() &&
                   positions.empty() && !view_retry && !recent_retry && !finish_pending && !withdraw_open && !stopping)
                pthread_cond_wait(&wake, &mutex);
            bool done = stopping;
            bool resolved = abandon;
            bool finishing = finish_pending;
            finish_pending = false;
            bool withdraw = withdraw_open;
            withdraw_open = false;
            bool retry = view_retry;
            view_retry = false;
            changes.swap(view_pending);
            auto locations = std::move(positions);
            auto old = std::move(retired);
            auto bookmarks = std::move(bookmark_pending);
            auto sets = std::move(sets_pending);
            auto draft = std::move(draft_pending);
            bool retry_history = recent_retry;
            bool process_recent = retry_history || done || !recent_pending.empty();
            recent_retry = false;
            std::list<RecentEdit> incoming;
            incoming.splice(incoming.end(), recent_pending);
            auto job = std::move(pending);
            auto region = std::move(zone_pending);
            auto reveal = std::move(reveal_pending);
            pthread_mutex_unlock(&mutex);
            if (resolved) return;
            if (reveal && !done) {
                reveal->run(stop_reveal);
                while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
            }
            if (region && !done) {
                try {
                    if (auto zone = PickerTimeZone::load(region->timezone)) {
                        pthread_mutex_lock(&mutex);
                        zone_ready = {region->revision, std::move(zone)};
                        pthread_mutex_unlock(&mutex);
                        while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
                    }
                } catch (const std::bad_alloc &) { /* Keep the last valid presentation. */ }
            }
            if (draft) {
                try {
                    draft->error = drafts.execute(profile, *draft);
                    if (draft->scan && draft->lease) {
                        Rename journal(profile);
                        Rename::Intent item;
                        bool installed = journal.load(item) == ProfileRead::Loaded &&
                                         item.inspect() == Rename::State::Installed;
                        for (size_t i = 0; i < draft->documents.size(); ++i) {
                            auto &doc = draft->documents[i];
                            DocumentVersion now;
                            if (installed) {
                                auto next = item.destination(doc);
                                if (!next.empty() && !read_document(next, now) && doc.approved.same_parent(now) &&
                                    doc.approved.file.same_revision(now.file) &&
                                    std::none_of(draft->documents.begin(), draft->documents.end(),
                                        [&](const auto &other) { return other.path == next; })) doc.path = std::move(next);
                                now = {};
                            }
                            int error = read_document(doc.path, now);
                            draft->notes.emplace_back(error ? document_error(error) :
                                !doc.approved.same_parent(now) ? picker_text("Folder replaced") :
                                !doc.approved.file.same_revision(now.file) ? picker_text("File changed") :
                                draft->pending[i] ? picker_text("Review again") : picker_text("Current"));
                        }
                    }
                } catch (const std::bad_alloc &) { draft->error = ENOMEM; }
                pthread_mutex_lock(&mutex);
                draft_ready.swap(draft);
                pthread_mutex_unlock(&mutex);
                while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
            }
            if (withdraw && !edits.empty() && !edits.back().handed_off &&
                edits.back().kind == RecentEdit::Add && !edits.back().original && !edits.back().batch) {
                edits.pop_back();
                // The cancelled open no longer needs a retry. Refresh the policy
                // instead of leaving its error attached to the next selection.
                if (edits.empty() && incoming.empty()) retry_history = true;
            }
            edits.splice(edits.end(), incoming);
            if (process_recent && !edits.empty()) {
                // The next edit resolves any handed-off head under the same lock.
                auto last = std::find_if(edits.rbegin(), edits.rend(), [](const RecentEdit &e) { return e.barrier(); });
                if (last != edits.rend()) {
                    for (auto it = edits.begin(); it != last.base();) {
                        if (it->kind == RecentEdit::Add) it = edits.erase(it);
                        else ++it;
                    }
                }
                drain_recent(edits, done);
            } else if (retry_history && !done) {
                RecentProfile data;
                read_recent(data);
            }
            if (!locations.empty() || !changes.empty() || retry || (done && (profile.pending() || !visits.empty()))) {
                PickerSaveResult result{ProfileSave::Saved};
                try {
                    for (const auto &entry : changes) profile.dirty.erase(entry.first);
                    profile.dirty.merge(changes);
                    for (const auto &entry : locations) visits.erase(entry.first);
                    visits.merge(locations);
                    int visit_error = 0;
                    for (auto it = visits.begin(); it != visits.end();) {
                        auto &[key, pos] = *it;
                        profile.dirty.erase(key);
                        int error = profile.attached() ? check_folder(pos.directory, pos.folder) : EACCES;
                        auto path = error ? std::string{} : PickerLocations::directory(pos.directory);
                        if (path.empty()) {
                            visit_error = error ? error : (errno ? errno : EIO);
                            ++it;
                            continue;
                        }
                        auto canonical = pos;
                        canonical.directory = std::move(path);
                        auto value = canonical.encode();
                        if (key.size() + value.size() + 2 > 2047) {
                            visit_error = EOVERFLOW;
                            ++it;
                            continue;
                        }
                        profile.dirty[key] = std::move(value);
                        it = visits.erase(it);
                    }
                    // A final visit can arrive in the stop batch itself. Give
                    // transient failures a bounded retry even in that case.
                    for (int attempt = 0; profile.pending(); ++attempt) {
                        result = save_picker_view_profile(profile, retry);
                        if (!done || attempt == 2 || result.error == EACCES) break;
                    }
                    if (visit_error && result.state == ProfileSave::Saved) result = {ProfileSave::Failed, visit_error};
                } catch (const std::bad_alloc &) { result = {ProfileSave::Failed, ENOMEM}; }
                pthread_mutex_lock(&mutex);
                view_result = result;
                pthread_mutex_unlock(&mutex);
                while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
            }
            if (bookmarks && (!done || bookmarks->operation != BookmarkJob::Operation::Load)) {
                try {
                    if (profile.attached()) {
                        file_version_t version{};
                        if (!szpont_lversion((profile.directory + "/" + recent_name + ".conf").c_str(), &version) || errno == ENOENT)
                            bookmarks->history_version = version;
                        bookmarks->locations = PickerLocations::load(parent_dir(profile.directory), home, bookmarks->watch);
                        if (bookmarks->repair)
                            bookmarks->repair->apply(*bookmarks, [&] { return profile.attached(); });
                        else bookmarks->execute();
                        if (bookmarks->loaded)
                            bookmarks->labels = ProfileIO::read_profile<PickerBookmarkRepair::Labels>(
                                PickerBookmarkRepair::profile(bookmarks->account), {}, PickerBookmarkRepair::read_labels);
                    } else bookmarks->error = picker_text("Bookmark profile unavailable.");
                    if (!bookmarks->folder.empty() && check_folder(bookmarks->folder, bookmarks->expected)) {
                        bookmarks->changed = true;
                        bookmarks->suggestion = PickerLocations::relocated(bookmarks->folder, bookmarks->displayed,
                                                                           bookmarks->original, bookmarks->locations);
                        if (!bookmarks->suggestion.empty()) bookmarks->suggested_identity = bookmarks->displayed;
                        else {
                            // A replacement is a distinct choice, never a relocation.
                            PickerIdentity replacement;
                            if (PickerLocations::directory(bookmarks->folder) == bookmarks->folder &&
                                !replacement.read(bookmarks->folder, -1, false) && S_ISDIR(replacement.type) &&
                                replacement.object.filesystem && replacement.object.generation &&
                                !(replacement == bookmarks->expected)) {
                                bookmarks->suggestion = bookmarks->folder;
                                bookmarks->suggested_identity = replacement.object;
                            }
                        }
                    }
                }
                catch (const std::bad_alloc &) { bookmarks->loaded = false; bookmarks->error = picker_text("Out of memory"); }
                pthread_mutex_lock(&mutex);
                bookmark_ready = std::move(bookmarks);
                pthread_mutex_unlock(&mutex);
                while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
            }
            // Explicit edits survive navigation, scan cancellation and dialog close.
            if (sets && (!done || sets->operation != CollectionEdit::Read)) {
                try { sets->execute(profile, read_document); }
                catch (const std::bad_alloc &) { sets->state = ProfileSave::Failed; }
                pthread_mutex_lock(&mutex);
                sets_ready = std::move(sets);
                pthread_mutex_unlock(&mutex);
                while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
            }
            if (done || finishing) {
                try { if (!temporary) PickerCollectionJournal::recover(profile); }
                catch (const std::bad_alloc &) { /* Leave the intent for the next picker. */ }
                if (done) return;
                pthread_mutex_lock(&mutex);
                finish_ready = true;
                pthread_mutex_unlock(&mutex);
                while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
                continue;
            }
            old.reset();
            if (!job || job->generation != generation) continue;
            try {
                if (job->action == Action::Recent && !edits.empty()) {
                    // Never redisplay entries covered by a pending privacy edit.
                    job->remember = true;
                    for (const auto &edit : edits) {
                        if (edit.barrier() || edit.kind == RecentEdit::Enable) recent_epoch.reset();
                        if (edit.kind == RecentEdit::Disable) job->remember = false;
                        if (edit.kind == RecentEdit::Enable) job->remember = true;
                    }
                    job->error = EAGAIN;
                } else {
                    job->error = execute(*job);
                    if (job->bookmark && job->error) {
                        job->relocation_hint = PickerLocations::relocated(job->target, *job->bookmark, {}, job->places);
                        if (job->relocation_hint.empty())
                            job->relocation_hint = PickerLocations::directory(parent_dir(job->target));
                        if (job->relocation_hint.empty()) job->relocation_hint = PickerLocations::directory(home);
                        if (job->relocation_hint.empty()) job->relocation_hint = "/";
                    }
                    // A failed removal or repair must not suppress an unrelated
                    // open. The close fence drains it first, and Add rechecks
                    // the original epoch under lock before publishing.
                    job->recent_epoch = recent_epoch;
                }
            }
            catch (const std::bad_alloc &) { job->error = ENOMEM; }
            publish(std::move(job));
        }
    }

    void publish(std::unique_ptr<Job> job) {
        pthread_mutex_lock(&mutex);
        bool current = job->generation == generation;
        if (current) ready.swap(job);
        pthread_mutex_unlock(&mutex);
        if (current) while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
    }

    static int open_folder(const std::string &target) {
        int fd;
        do { fd = open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); }
        while (fd < 0 && errno == EINTR);
        return fd;
    }

    static int check_folder(const std::string &path, const PickerIdentity &expected, bool unchanged = false) {
        PickerIdentity current;
        if (int error = current.read(path)) return error;
        if (!(current == expected) || current.link.changes != expected.link.changes ||
            (unchanged && current.object.changes != expected.object.changes))
            return EAGAIN;
        return 0;
    }

    static int validate_name(const Job &job) {
        const auto &name = job.folder_name;
        if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
            std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; }))
            return EINVAL;
        if (name.size() >= 128 || join_path(job.target, name).size() >= 256) return ENAMETOOLONG;
        return 0;
    }

    int rename_entry(Job &job) {
        using Request = Rename::Request;
        using State = Rename::State;
        const auto request = job.rename_request;
        const bool start = request == Request::Start;
        Rename journal(profile);
        Rename::Intent item;
        auto loaded = journal.load(item, start);
        if (loaded == ProfileRead::Missing) {
            job.pending_rename.reset();
            if (!start) return ENOENT;
            if (int error = validate_name(job)) return error;
            item = {job.target, job.expected->entry.title, job.folder_name, job.parent, job.expected->identity};
            if (!Rename::valid(item)) return ENOTSUP;
            if (item.inspect() != State::Original) {
                struct stat st{};
                return !lstat(join_path(item.directory, item.to).c_str(), &st) ? EEXIST : EAGAIN;
            }
            if (!journal.store(item)) {
                if (item.ticket.filesystem) job.pending_rename = item;
                return EIO;
            }
        } else if (loaded == ProfileRead::Loaded) {
            bool authorized = job.pending_rename && picker_revision(job.pending_rename->ticket, item.ticket);
            item.state = item.inspect();
            job.pending_rename = item;
            if (!authorized || start || request == Request::Inspect) return EBUSY;
            if (request == Request::Forget) {
                if (!journal.retire()) return EIO;
                job.pending_rename.reset();
                return 0;
            }
            if (request == Request::Retry && (item.state != State::Original || !journal.flush())) return EAGAIN;
            if (request == Request::Sync && item.state != State::Installed) return EAGAIN;
            job.target = item.directory;
            job.parent = item.parent;
            job.folder_name = item.to;
            job.expected = PickerSnapshot::Row{{item.from, {}, S_ISDIR(item.source.type) ? ":folder" : ":file"},
                                                {}, item.source};
        } else return EACCES;

        job.pending_rename = item;
        auto &pending = *job.pending_rename;
        job.publication = Publication::Uncertain;
        const auto from = join_path(item.directory, item.from), to = join_path(item.directory, item.to);
        int fd = open_folder(item.directory);
        if (fd < 0) return errno;
        PickerCollectionJournal::Stage folder{fd};
        file_version_t opened{};
        if (fversion(fd, &opened) || !PickerIdentity::same(opened, item.parent.object)) return EAGAIN;
        if (request != Request::Sync) {
            auto epoch = szpont_tree_epoch();
            pending.state = pending.inspect();
            if (pending.state != State::Original || !journal.pinned() || generation != job.generation) return EAGAIN;
            int rc = szpont_publish_tree(from.c_str(), to.c_str(), &item.source.object, &item.parent.object, epoch);
            int error = rc ? errno : 0;
            pending.sync_only = !rc;
            pending.state = pending.inspect();
            if (pending.state != State::Installed) {
                if (!rc) journal.mark_installed(pending);
                if (pending.state == State::Original && error != EIO && error != EINTR && journal.retire()) {
                    job.pending_rename.reset();
                    job.publication = Publication::Unpublished;
                }
                return error ? error : EAGAIN;
            }
        }
        // Once installed, no path from this branch can invoke publish_tree.
        pending.sync_only = true;
        if (!journal.pinned() || (pending.state = pending.inspect()) != State::Installed) {
            journal.mark_installed(pending);
            return EAGAIN;
        }
        int rc;
        do { rc = fsync(fd); } while (rc && errno == EINTR);
        bool synced = folder.finish() && !rc;
        if ((pending.state = pending.inspect()) != State::Installed) {
            journal.mark_installed(pending);
            return EAGAIN;
        }
        job.publication = Publication::Published;
        if (!synced) {
            job.publication = Publication::SyncFailed;
            journal.mark_installed(pending);
            return EIO;
        }
        if (!journal.retire()) return EIO;
        job.pending_rename.reset();
        return 0;
    }

    int create(Job &job) {
        auto &tree = job.tree;
        if (job.tree_operation == Tree::Operation::Review) {
            if (int error = tree.prepare(job.target, job.parent)) return error;
        }
        Tree::Directory opened;
        auto cancelled = [&] { return generation != job.generation; };
        if (int error = tree.walk(job.tree_operation, opened, cancelled)) return error;
        if (job.tree_operation != Tree::Operation::Apply) return 0;
        if (cancelled()) return ECANCELED;
        job.target = tree.nodes.back().path;
        job.rescan = tree.nodes.back().identity;
        if (int error = scan(job, opened.fd)) return error;
        return tree.verify(tree.known);
    }

    int scan(Job &job, int pinned = -1) {
        auto &target = job.target;
        while (target.size() > 1 && target.back() == '/') target.pop_back();
        if (access(target.c_str(), R_OK | X_OK)) return errno;
        int fd = pinned < 0 ? open_folder(target) : fcntl(pinned, F_DUPFD_CLOEXEC, 0);
        if (fd < 0) return errno;
        std::unique_ptr<DIR, decltype(&closedir)> dir(fdopendir(fd), closedir);
        if (!dir) { ::close(fd); return ENOMEM; }
        auto &before = job.snapshot.folder;
        if (int error = before.read(target, fd, job.action != Action::Create)) return error;
        if (job.action == Action::Create && !before.same_revision(*job.rescan)) return EAGAIN;
        if (job.bookmark && (!job.bookmark->filesystem || !DirectoryBookmarks::same(before.object, *job.bookmark))) {
            job.conflict = true;
            return EAGAIN;
        }
        if ((job.action == Action::Refresh && !(before == job.parent)) ||
            (job.rescan && !(before == *job.rescan))) {
            job.conflict = true;
            return EAGAIN;
        }
        if (job.expected && !(before == job.expected->identity)) {
            job.conflict = true;
            return EAGAIN;
        }
        // Arm before enumeration. Any event (including overflow or watch loss)
        // makes this whole snapshot stale, so the UI only needs readiness.
        job.watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (job.watch >= 0 && inotify_add_watch(job.watch, target.c_str(),
                IN_CREATE | IN_DELETE | IN_MOVE | IN_ATTRIB | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF) < 0) {
            ::close(job.watch);
            job.watch = -1;
        }
        auto data = std::make_shared<PickerSnapshot::Rows>();
        auto &rows = *data;
        for (;;) {
            if (generation != job.generation) return ECANCELED;
            errno = 0;
            auto *entry = readdir(dir.get());
            if (!entry) {
                if (errno == EINTR) continue;
                if (errno) return errno;
                break;
            }
            std::string name(entry->d_name);
            if (name.empty() || name == "." || name == "..") continue;
            PickerIdentity identity;
            struct stat metadata{};
            if (int error = identity.read(join_path(target, name), -1, true, &metadata)) {
                if (error == ENOENT || error == ELOOP || error == EACCES || error == EPERM ||
                    error == ENOTDIR || error == ENAMETOOLONG || error == EINVAL) continue;
                return error;
            }
            auto key = picker_key(name);
            rows.push_back(PickerSnapshot::Row::scanned(std::move(name), std::move(key), identity, metadata));
        }

        // Resolve the name again while the original directory is still pinned.
        if (int error = check_folder(target, before, true)) return error;
        job.snapshot.rows = std::move(data);
        if (closedir(dir.release())) return errno;
        return 0;
    }

    // KMP state crosses read boundaries. Retain only the current pattern
    // and a short lead-in, even for a document consisting of one long line.
    struct LiteralSearch {
        DocumentPreview *index{};
        std::u32string pattern, ring;
        std::vector<size_t> fallback;
        bool sensitive{}, cr{}, complete{};
        size_t matched{}, column{}, line{}, hit{};
        std::string excerpt;

        void compile(const Job &job) {
            sensitive = job.match_case;
            for (size_t i = 0; i < job.filter_query.size();) {
                auto cp = StringUtils::decode_utf8(job.filter_query, i);
                pattern += sensitive ? cp : towlower(cp);
            }
            ring.resize(pattern.size() + 14);
            fallback.resize(pattern.size());
            for (size_t i = 1, n = 0; i < pattern.size(); ++i) {
                while (n && pattern[i] != pattern[n]) n = fallback[n - 1];
                if (pattern[i] == pattern[n]) ++n;
                fallback[i] = n;
            }
        }

        void reset() {
            // A late invalid UTF-8 sequence can force a full legacy replay.
            if (index) *index = {};
            matched = column = hit = 0;
            line = 1;
            cr = complete = false;
            excerpt.clear();
        }

        void append(unsigned cp) {
            if (excerpt.size() >= 112) {
                excerpt += "…";
                complete = true;
            } else excerpt += Utf8::encode(cp == '\t' ? ' ' : cp);
        }

        void record() {
            // Bound both the number of hits and the cost of dense, overlapping
            // matches of a long pattern. Continue decoding to verify the format.
            if (index->matches.size() == 1024) {
                index->truncated = true;
                complete = true;
                return;
            }
            size_t start = column - pattern.size();
            auto &item = index->matches.emplace_back();
            item.line = line;
            item.column = start + 1;
            if (column > ring.size()) item.before = "…";
            for (size_t i = column - std::min(column, ring.size()); i < start; ++i)
                item.before += Utf8::encode(ring[i % ring.size()]);
            for (size_t i = start; i < column && i < start + 48; ++i)
                item.text += Utf8::encode(ring[i % ring.size()]);
            if (pattern.size() > 48) item.text += "…";
        }

        void feed(unsigned cp) {
            if (complete) return;
            if (cp == '\r' || cp == '\n') {
                if (hit && !index) complete = true;
                if (!cr || cp != '\n') ++line;
                cr = cp == '\r';
                matched = column = 0;
                return;
            }
            cr = false;
            if (hit && !index) return append(cp);
            unsigned display = cp == '\t' ? ' ' : cp;
            if (index && hit) {
                // At most one hit ends per scalar, so only the last 20 can
                // still need trailing context, including across block edges.
                for (auto it = index->matches.rbegin(); it != index->matches.rend(); ++it) {
                    if (it->line != line || column - (it->column - 1 + pattern.size()) >= 20) break;
                    it->after += Utf8::encode(display);
                }
            }
            ring[column++ % ring.size()] = display;
            char32_t key = sensitive ? cp : towlower(cp);
            while (matched && key != pattern[matched]) matched = fallback[matched - 1];
            if (key == pattern[matched]) ++matched;
            if (matched != pattern.size()) return;
            hit = line;
            if (index) {
                matched = fallback[matched - 1];
                return record();
            }
            if (column > ring.size()) excerpt = "…";
            for (size_t i = column - std::min(column, ring.size()); i < column && !complete; ++i)
                append(ring[i % ring.size()]);
        }
    };

    struct SearchBudget {
        static constexpr size_t max_results = 512;
        static constexpr unsigned max_depth = 16;
        unsigned remaining = 50000;
        size_t published = 0;
        size_t bytes = 128 * 1024 * 1024;
        LiteralSearch literal;
    };

    static int check_file_fd(int input, const PickerIdentity &id) {
        struct stat st{};
        if (fstat(input, &st)) return errno;
        PickerIdentity actual;
        actual.type = st.st_mode & S_IFMT;
        actual.link = id.link; // Path validation brackets the descriptor checks.
        actual.size = st.st_size;
        actual.modified = st.st_mtim;
        actual.changed = st.st_ctim;
        if (int error = PickerIdentity::version(nullptr, input, st, actual.object)) return error;
        return actual.same_revision(id) ? 0 : EAGAIN;
    }

    bool scan_text(Job &job, SearchBudget &budget, int input, size_t size) {
        using Encoding = DocumentPreview::Encoding;
        DocumentPreview::LegacyProbe probe;
        Encoding page = Encoding::Auto;
        auto &match = budget.literal;
        char buffer[8192];
        // Prefer Unicode. If an unmarked stream proves to be legacy text,
        // replay the pinned descriptor with one code page for the whole file.
        for (;;) {
            match.reset();
            bool wide = false, le = false, bom = false, invalid_utf8 = false;
            size_t offset = 0, carry = 0;
            while (offset < size) {
                const size_t want = std::min(size - offset, sizeof(buffer) - carry);
                if (want > budget.bytes) { job.limited = true; return false; }
                for (size_t done = 0; done < want;) {
                    if (generation != job.generation) return false;
                    ssize_t n = pread(input, buffer + carry + done, want - done, offset + done);
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) { job.skipped = true; return false; }
                    done += n;
                    budget.bytes -= n;
                }
                std::string_view block(buffer, carry + want);
                if (!offset && page == Encoding::Auto) {
                    if (!DocumentPreview::identify(block).format.empty()) return false;
                    le = block.substr(0, 2) == "\xff\xfe";
                    wide = le || block.substr(0, 2) == "\xfe\xff";
                    bom = block.substr(0, 3) == "\xef\xbb\xbf";
                    block.remove_prefix(wide ? 2 : bom ? 3 : 0);
                }
                offset += want;
                bool partial = offset < size;
                auto text = block;
                if (!wide && page == Encoding::Auto) {
                    if (!bom) probe.feed(block.substr(carry));
                    if (partial) text = DocumentPreview::utf8_prefix(block);
                    if (invalid_utf8 || !Utf8::valid(text)) {
                        if (bom || (!probe.windows && !probe.latin2)) return false;
                        invalid_utf8 = true;
                        carry = 0;
                        continue;
                    }
                }
                size_t used = DocumentPreview::scalars(text, partial, wide, le, page,
                    [&](unsigned cp) { match.feed(cp); });
                if (used == text.npos) return false;
                carry = block.size() - used;
                if (carry) std::memmove(buffer, block.data() + used, carry);
            }
            if (!invalid_utf8) {
                if (match.index) match.index->format = page != Encoding::Auto ? DocumentPreview::name(page) :
                    wide ? (le ? "UTF-16 LE" : "UTF-16 BE") : "UTF-8";
                return match.hit != 0;
            }
            page = probe.choose();
        }
    }

    bool search_document(Job &job, SearchBudget &budget, int fd, const std::string &name,
                         const std::string &path, const PickerIdentity &parent, const PickerIdentity &id) {
        if (!id.size) return false;
        if (id.size < 0 || id.size > 16 * 1024 * 1024 || size_t(id.size) > budget.bytes) {
            job.limited = true;
            return false;
        }
        int input = openat(fd, name.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (input < 0) { job.skipped = true; return false; }
        int error = check_file_fd(input, id);
        bool found = !error && scan_text(job, budget, input, id.size);
        if (found) error = check_file_fd(input, id);
        if (::close(input) || error || (found && check_selection(path, parent, id, true))) {
            job.skipped = true;
            return false;
        }
        return found;
    }

    int search_tree(Job &job, SearchBudget &budget, const std::string &path,
                    int fd, unsigned depth) {
        std::unique_ptr<DIR, decltype(&closedir)> dir(fdopendir(fd), closedir);
        if (!dir) { ::close(fd); return ENOMEM; }
        PickerIdentity parent;
        if (int error = parent.read(path, fd, depth == 0)) return error;
        if (!depth && !(parent == job.parent)) return EAGAIN;
        auto &results = job.snapshot.results;
        while (budget.remaining && results.size() < SearchBudget::max_results) {
            if (generation != job.generation) return ECANCELED;
            // Cumulative immutable prefixes let the single-slot mailbox coalesce
            // updates without losing rows or queuing unbounded work for the UI.
            if (!job.preserve_view && results.size() != budget.published &&
                (results.size() - budget.published >= (job.by_content ? 4 : 32) || budget.remaining % 128 == 0)) {
                auto batch = std::make_unique<Job>();
                batch->action = Action::Search;
                batch->generation = job.generation;
                batch->partial = true;
                batch->snapshot.results = results;
                batch->sort = job.sort;
                batch->descending = job.descending;
                batch->sort_results();
                budget.published = results.size();
                publish(std::move(batch));
            }
            errno = 0;
            auto *entry = readdir(dir.get());
            if (!entry) {
                if (errno == EINTR) continue;
                return errno;
            }
            --budget.remaining;
            std::string name(entry->d_name);
            if (name.empty() || name == "." || name == ".." || (!job.hidden && name.front() == '.')) continue;
            auto child = join_path(path, name);
            if (child.size() >= 256) { job.limited = true; continue; }
            struct stat st{};
            if (lstat(child.c_str(), &st)) { job.skipped = true; continue; }
            if (S_ISDIR(st.st_mode)) {
                if (!job.subfolders) continue;
                if (depth == SearchBudget::max_depth) { job.limited = true; continue; }
                if (access(child.c_str(), R_OK | X_OK)) { job.skipped = true; continue; }
                int sub = openat(fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (sub < 0) { job.skipped = true; continue; }
                int error = search_tree(job, budget, child, sub, depth + 1);
                if (error == ECANCELED || error == ENOMEM) return error;
                if (error) job.skipped = true;
                continue;
            }
            if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) continue;
            auto key = picker_key(name);
            if ((!job.by_content && key.find(job.filter_query) == std::string::npos) ||
                (job.filter && !job.filter->matches_extension(key))) continue;
            PickerIdentity identity;
            if (identity.read(child, -1, true, &st)) { job.skipped = true; continue; }
            if (!S_ISREG(identity.type)) continue;
            if (job.by_content && !search_document(job, budget, fd, name, child, parent, identity)) continue;
            auto relative = depth ? path.substr(job.target == "/" ? 1 : job.target.size() + 1) : ".";
            auto location = std::make_shared<PickerSnapshot::Location>(PickerSnapshot::Location{std::move(child), parent});
            auto row = PickerSnapshot::Row::scanned(std::move(name), std::move(key), identity, st, std::move(location), relative);
            if (job.by_content) {
                row.detail_key = "Line ";
                row.detail_offset = 0;
                row.date_style = PickerSnapshot::Row::Date::BeforeText;
                row.entry.detail = std::to_string(budget.literal.hit) + " · " + budget.literal.excerpt + " · " + relative;
            }
            results.push_back(std::make_shared<PickerSnapshot::Row>(std::move(row)));
        }
        job.limited = true;
        return 0;
    }

    int filter_files(Job &job) {
        const auto &rows = *job.snapshot.rows;
        auto &visible = job.snapshot.visible;
        visible.reserve(rows.size());
        int aliases = 0;
        bool exact = false;
        for (size_t i = 0; i < rows.size(); ++i) {
            if (generation != job.generation) return ECANCELED;
            const auto &row = rows[i];
            bool folder = row.entry.icon == ":folder";
            bool show = (job.hidden || row.entry.title.front() != '.') &&
                (folder || ((job.filter_query.empty() || row.key.find(job.filter_query) != std::string::npos) &&
                            (!job.filter || job.filter->matches_extension(row.key))));
            if (job.restore) {
                bool same_name = row.entry.title == job.restore->entry.title;
                if (row.identity == job.restore->identity) {
                    ++aliases;
                    if (!exact) {
                        job.matched = static_cast<int>(i);
                    }
                    if (same_name) exact = true;
                } else if (same_name) job.lost_selection = true;
            }
            if (show) visible.push_back(i);
        }
        // Only reorder the projection. The immutable scan is shared with the
        // live list and may still be referenced by selected entries.
        struct Cancelled {};
        try {
            std::sort(visible.begin(), visible.end(), [&](size_t a, size_t b) {
                if (generation != job.generation) throw Cancelled{};
                return job.precedes(rows[a], rows[b]);
            });
        } catch (const Cancelled &) { return ECANCELED; }
        for (size_t i = 0; i < visible.size(); ++i) {
            if (generation != job.generation) return ECANCELED;
            const auto &row = rows[visible[i]];
            if (int(visible[i]) == job.matched) job.selected = int(i);
            if (job.track_renames) job.by_name.emplace(row.entry.title, int(i));
            if (S_ISDIR(row.identity.type)) ++job.folders;
            if (job.track_renames && !row.identity.multiple) {
                const auto &id = row.identity.link.inode ? row.identity.link : row.identity.object;
                auto inserted = job.unique_files.emplace(std::make_pair(id.filesystem, id.inode), int(i));
                if (!inserted.second) inserted.first->second = -1;
            }
        }
        // A sole remaining hard link may just be the survivor of an unlink.
        if (job.restore && !exact && (aliases != 1 || job.restore->identity.multiple ||
                                      rows[job.matched].identity.multiple)) job.lost_selection = true;
        if (job.lost_selection) job.selected = -1;
        return 0;
    }

    // Also called at delivery: a result can sit in the mailbox while the UI
    // handles input. Only check the two paths, never walk the list here.
    static int check_selection(const std::string &target, const PickerIdentity &parent,
                               const std::optional<PickerIdentity> &checked, bool strict_version = false) {
        if (int error = check_folder(parent_dir(target), parent)) return error;
        if (!checked) {
            struct stat st{};
            if (!lstat(target.c_str(), &st)) return EEXIST;
            return errno == ENOENT ? 0 : errno;
        }
        PickerIdentity current;
        if (int error = current.read(target)) return error;
        if (strict_version && !current.same_revision(*checked)) return EAGAIN;
        return current == *checked ? 0 : EAGAIN;
    }

    static int validate(Job &job) {
        if (job.action == Action::Save || job.save_preview) {
            auto folder = parent_dir(job.target);
            PickerIdentity current;
            int rc = current.read(folder);
            if (rc || !current.same_revision(job.parent)) {
                job.conflict = true;
                return rc ? rc : EAGAIN;
            }
            if (!job.save_preview && access(folder.c_str(), W_OK | X_OK)) return errno;
        }
        int error = check_selection(job.target, job.parent, job.checked, job.action == Action::Save ||
                                    (job.checked && S_ISREG(job.checked->type)));
        if (error) job.conflict = true;
        return error;
    }

    static int read_entry(const std::string &path, DocumentVersion &version, bool follow_links, bool allow_folder) {
        auto folder = parent_dir(path);
        if (int error = version.parent.read(folder, -1, follow_links)) return error;
        if (!S_ISDIR(version.parent.type)) return ENOTDIR;
        if (int error = version.file.read(path, -1, follow_links)) return error;
        // The subsequent directory scan opens and verifies this exact object.
        if (allow_folder && S_ISDIR(version.file.type)) return 0;
        if (!S_ISREG(version.file.type)) return EINVAL;
        if (access(path.c_str(), R_OK)) return errno;
        DocumentVersion after;
        if (int error = after.file.read(path, -1, follow_links)) return error;
        if (int error = after.parent.read(folder, -1, follow_links)) return error;
        return version.same_parent(after) && version.file.same_revision(after.file) ? 0 : EAGAIN;
    }

    static int read_document(const std::string &path, DocumentVersion &version, bool follow_links = true) {
        return read_entry(path, version, follow_links, false);
    }

    static const char *document_error(int error) {
        switch (error) {
            case ENOENT: case ENOTDIR: return picker_text("File or folder missing");
            case EAGAIN: return picker_text("Changed during check; check again");
            case EACCES: case EPERM: return picker_text("Cannot read document");
            case EINVAL: return picker_text("Not a regular file");
            case ENAMETOOLONG: return picker_text("Path too long");
            default: return picker_text("Cannot verify document");
        }
    }

    int read_paste(Job &job) {
        FileSelection selection;
        if (job.clipboard) {
            if (auto error = FileSelection::decode(*job.clipboard, FilePicker::collection_limit, selection))
                return *error == FileSelection::Error::TooMany ? E2BIG : EINVAL;
        } else {
            // XDND already decoded local URIs. Never request or own CLIPBOARD.
            if (job.dropped.empty()) return EINVAL;
            if (job.dropped.size() > FilePicker::collection_limit) return E2BIG;
            if (job.drop_mode != DropMode::Open && job.dropped.size() != 1) {
                job.failure = picker_text("Enter a single file or folder name.");
                return EINVAL;
            }
            for (auto &path : job.dropped) {
                if (path.empty() || path.front() != '/' || path.find('\0') != path.npos ||
                    !FileSelection::document_path(path)) return EINVAL;
                selection.files.push_back({std::move(path), {}});
            }
        }
        job.cut = selection.cut;
        job.duplicates = selection.duplicates;
        if (job.drop_mode == DropMode::Open && (selection.files.size() > 1 || job.clipboard))
            return job.project.emplace().scan(job, selection, generation, read_document, document_error);
        auto existing = std::move(job.documents);
        job.documents.clear();
        for (size_t i = 0; i < selection.files.size(); ++i) {
            auto &[path, token] = selection.files[i];
            if (generation != job.generation) return ECANCELED;
            DocumentVersion version;
            const char *issue = nullptr;
            int error = read_entry(path, version, true, !job.clipboard && selection.files.size() == 1);
            if (!error && S_ISDIR(version.file.type)) {
                if (job.drop_mode == DropMode::Directory && (version.file.link.inode || !version.file.object.filesystem)) {
                    job.failure = picker_text("Select a folder, not a file or link.");
                    return EINVAL;
                }
                job.target = path;
                job.rescan = version.file;
                return scan(job);
            }
            if (error) issue = document_error(error);
            else if (job.drop_mode == DropMode::Directory) issue = picker_text("Select a folder, not a document.");
            else if (job.filter && !job.filter->matches_extension(picker_key(path.substr(path.rfind('/') + 1))))
                issue = picker_text("Outside file type filter");
            else if (job.drop_mode == DropMode::Save) {
                job.target = parent_dir(path);
                job.rescan = version.parent;
                job.initial_name = path.substr(path.rfind('/') + 1);
                job.checked = version.file;
                if (int rc = scan(job)) return rc;
                return check_selection(path, version.parent, job.checked, true);
            } else {
                const auto &file = version.file;
                const auto &source = file.link.inode ? file.link : file.object;
                if (token.filesystem && (!PickerIdentity::same(token, source) || token.changes != source.changes))
                    issue = picker_text("Changed since copying");
                else if (!selection.parents.empty() && !PickerIdentity::same(selection.parents[i], version.parent.object))
                    issue = picker_text("Folder replaced since cutting");
                auto duplicate = [&](const CollectedDocument &doc) {
                    return doc.path == path || PickerIdentity::same(doc.approved.file.object, file.object);
                };
                if (!issue && (std::any_of(existing.begin(), existing.end(), duplicate) ||
                               std::any_of(job.documents.begin(), job.documents.end(), duplicate))) {
                    ++job.duplicates;
                    if (!job.clipboard) job.skipped_files.push_back({picker_text("Document already collected."), path, ":file"});
                    continue;
                }
            }
            if (issue) job.skipped_files.push_back({std::string(picker_text("Skipped: ")) + issue, path, ":file"});
            else job.documents.push_back({std::move(path), version});
        }
        return existing.size() + job.documents.size() > FilePicker::collection_limit ? E2BIG : 0;
    }

    int verify_collection(Job &job) {
        auto epoch = szpont_tree_epoch();
        job.issues.resize(job.documents.size());
        job.paths.reserve(job.documents.size());
        const bool follow_links = !job.export_plan || !job.export_plan->source.report;
        for (size_t i = 0; i < job.documents.size(); ++i) {
            if (generation != job.generation) return ECANCELED;
            const auto &doc = job.documents[i];
            DocumentVersion current;
            if (job.filter && (!job.filter_from || i >= *job.filter_from) &&
                !job.filter->matches_extension(picker_key(doc.path.substr(doc.path.rfind('/') + 1))))
                job.issues[i].reason = picker_text("Outside file type filter");
            else if (int error = job.project ? PickerCollectionImport::inspect(doc.path, current, read_document)
                                             : read_document(doc.path, current, follow_links)) {
                // Only per-document failures may be explicitly skipped.
                if (job.clipboard_export && error != ENOENT && error != ENOTDIR && error != EAGAIN &&
                    error != EACCES && error != EPERM && error != EINVAL && error != ELOOP && error != ENAMETOOLONG)
                    return error;
                job.issues[i].reason = document_error(error);
            } else if (!doc.approved.same_parent(current) || (job.export_plan && job.export_plan->source.report &&
                       (!job.export_plan->source.from_collection || job.export_plan->writing) &&
                       (job.export_plan->phase == PickerExportPlan::Planned ||
                        !PickerIdentity::same(job.export_plan->parent, current.parent.object)) &&
                       !doc.approved.parent.same_revision(current.parent)))
                job.issues[i] = {picker_text("Folder replaced"), current};
            else if (!(doc.approved.file == current.file))
                job.issues[i] = {picker_text("File replaced"), current};
            else if (!doc.approved.file.same_revision(current.file))
                job.issues[i] = {picker_text("File changed"), current};
            else {
                if (job.append_catalogue || (job.export_plan && job.export_plan->source.from_collection && !job.export_plan->writing))
                    job.documents[i].approved.parent = current.parent;
                job.paths.push_back({doc.path, current.file.object, current.parent.object, doc.positions});
            }
        }
        if (job.project && (!PickerCollectionImport::check_folders(job.project->folders, [&] {
                return generation != job.generation;
            }) || epoch != szpont_tree_epoch())) return EAGAIN;
        if (job.relocation) {
            return job.relocation->scan(job.documents, job.issues, job.filter, read_document,
                                         [&] { return generation != job.generation; });
        }
        if (!job.review_only && epoch != szpont_tree_epoch() && std::any_of(job.documents.begin(), job.documents.end(),
                [](const auto &doc) { return !doc.positions.empty(); })) return EAGAIN;
        job.accepted = !job.review_only && job.paths.size() == job.documents.size();
        return 0;
    }

    int read_preview(Job &job) {
        if (int error = validate(job)) return error;
        const auto &id = *job.checked;
        SearchBudget budget;
        if (job.by_content) {
            if (job.filter_query.empty() || job.filter_query.size() > 4096 || !Utf8::valid(job.filter_query))
                return EINVAL;
            budget.literal.compile(job);
            budget.literal.index = &job.preview;
        }
        int input;
        do { input = open(job.target.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | (job.save_preview ? O_NOFOLLOW : 0)); }
        while (input < 0 && errno == EINTR && generation == job.generation);
        if (input < 0) return errno;
        struct CloseInput {
            int fd;
            ~CloseInput() { ::close(fd); }
        } closer{input};
        char sample[8192];
        size_t used = 0;
        int error = check_file_fd(input, id);
        if (!error && job.by_content && !scan_text(job, budget, input, id.size))
            error = job.skipped ? EIO : EAGAIN;
        while (!error && !job.by_content && used < sizeof(sample) && generation == job.generation) {
            ssize_t count = read(input, sample + used, std::min<size_t>(2048, sizeof(sample) - used));
            if (!count) break;
            if (count > 0) used += count;
            else if (errno != EINTR) error = errno;
        }
        if (!error) error = check_file_fd(input, id);
        if (generation != job.generation) return ECANCELED;
        if (!error && !job.by_content)
            job.preview = DocumentPreview::decode({sample, used}, id.size > static_cast<off_t>(used), job.encoding);
        if (!error && job.save_preview && (job.preview.format == "PNG" || job.preview.format == "JPEG")) {
            job.preview.thumbnail = picker_thumbnail(input, id.size, sample, used, job.thumbnail_box,
                                                    [&] { return generation != job.generation; });
            error = check_file_fd(input, id);
        }
        if (generation != job.generation) return ECANCELED;
        if (int changed = validate(job)) return changed;
        return error;
    }

    static bool preview_recent(const RecentDocument &item, PickerSnapshot::Row &row) {
        DocumentVersion current;
        if (read_document(item.path, current) || !item.matches(current.file, current.parent)) return false;
        row.identity = current.file;
        row.modified = current.file.modified;
        row.date_style = PickerSnapshot::Row::Date::BeforeText;
        row.location = std::make_shared<PickerSnapshot::Location>(PickerSnapshot::Location{item.path, current.parent});
        row.changed = item.file.changes != current.file.object.changes;
        row.preview = std::to_string(current.file.size) + " B";
        return true;
    }

    int load_recent(Job &job) {
        RecentProfile data;
        if (!read_recent(data, &job.history_version)) return EIO;
        job.remember = data.enabled;
        if (job.submitted_history && data.enabled) {
            job.failure = job.displayed_epoch == data.epoch ? job.submitted_history->outcome(data, job.pruning) :
                          picker_text("History reset elsewhere. Review again.");
        }
        if (!data.enabled || job.displayed_epoch != data.epoch) job.history_review.reset();
        if (job.repaired && (job.displayed_epoch != data.epoch || !data.enabled ||
            std::find(data.entries.begin(), data.entries.end(), *job.repaired) == data.entries.end())) {
            job.failure = picker_text("History or document changed. Locate again.");
            job.repaired.reset();
        }
        job.displayed_epoch = data.epoch;
        for (const auto &item : data.entries) {
            if (generation != job.generation) return ECANCELED;
            auto name = item.path.substr(item.path.rfind('/') + 1);
            auto key = picker_key(name);
            if ((!job.hidden && name.front() == '.') || key.find(job.filter_query) == std::string::npos ||
                (job.filter && !job.filter->matches_extension(key))) continue;
            auto row = std::make_shared<PickerSnapshot::Row>();
            row->recent = std::make_shared<RecentDocument>(item);
            bool valid = preview_recent(item, *row);
            if (job.history_review) {
                if (valid) continue;
                job.history_review->originals.push_back(item);
            }
            if (job.repaired && item == *job.repaired) job.selected = int(job.snapshot.results.size());
            row->detail_key = !valid ? "Unavailable or replaced · " : row->changed ? "Changed · " : nullptr;
            row->entry = {std::move(name), parent_dir(item.path), ":file"};
            job.snapshot.results.push_back(std::move(row));
        }
        if (job.history_review) {
            auto &review = *job.history_review;
            if (review.originals.empty()) {
                job.failure = picker_text("No unavailable documents in this view.");
            } else if (!review.move.destination.empty()) {
                int error = review.scan(data, read_document, [&] { return generation != job.generation; });
                if (error == ECANCELED) return error;
                if (error) {
                    review.move = {};
                    job.failure = picker_text("Cannot verify the move. Choose the folders again.");
                } else {
                    for (size_t i = 0; i < review.originals.size(); ++i)
                        job.snapshot.results[i] = review.row(i);
                }
            }
        }
        return 0;
    }

    int find_copy(Job &job) {
        const auto folder = parent_dir(job.target);
        const auto prefix = job.target.rfind('/') + 1;
        const auto name = job.target.substr(prefix);
        if (!Utf8::valid(name)) return EINVAL;
        // VFS capacities include the terminating NUL. Keep a leading dot
        // with the stem, and preserve the original casing of the extension.
        if (prefix >= 255) return ENAMETOOLONG;
        const size_t limit = std::min<size_t>(127, 255 - prefix);
        auto dot = name.rfind('.');
        if (!dot || dot == name.size() - 1) dot = std::string::npos;
        const auto stem = name.substr(0, dot);
        const auto extension = name.substr(stem.size());
        size_t end = stem.size();

        int fd = open(folder.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return errno;
        struct DirectoryGuard {
            int fd;
            ~DirectoryGuard() { ::close(fd); }
        } guard{fd};
        PickerIdentity pinned;
        if (int error = pinned.read(folder, fd, false)) return error;
        if (!(pinned == job.parent)) return EAGAIN;
        for (unsigned number = 1; number <= 999999; ++number) {
            if (generation != job.generation) return ECANCELED;
            auto suffix = " (" + std::to_string(number) + ")" + extension;
            while (end && end + suffix.size() > limit) end = Utf8::previous_grapheme(stem, end);
            if (!end) return ENAMETOOLONG;
            auto candidate = stem.substr(0, end) + suffix;
            struct stat st{};
            int rc;
            do { rc = fstatat(fd, candidate.c_str(), &st, AT_SYMLINK_NOFOLLOW); }
            while (rc && errno == EINTR && generation == job.generation);
            if (!rc) continue; // Includes directories and dangling links.
            if (errno != ENOENT) return errno;
            if (int error = validate(job)) return error;
            job.target.replace(prefix, name.size(), candidate);
            // Absence, never the original file's replacement authority.
            job.checked.reset();
            return 0;
        }
        return EEXIST;
    }

    int execute(Job &job) {
        if (job.action == Action::Initial && !temporary) {
            job.pending_export = PickerExportRecovery(profile).pending();
            job.pending_copy = PickerWorkingCopy(profile).pending();
            Rename journal(profile);
            Rename::Intent item;
            if (journal.load(item) == ProfileRead::Loaded) {
                item.state = item.inspect();
                job.pending_rename = std::move(item);
            }
        }
        if (job.action == Action::Paste) return read_paste(job);
        if (job.action == Action::Open && job.project) {
            if (int error = verify_collection(job)) return error;
            if (!job.accepted) return EAGAIN;
        }
        if (job.action == Action::CheckDirectory) {
            if (access(job.target.c_str(), R_OK | X_OK)) return errno;
            return check_folder(job.target, job.parent);
        }
        if (job.action == Action::Rename) return rename_entry(job);
        if (job.action == Action::Preview) return job.review_only ? validate(job) : read_preview(job);
        if (job.action == Action::Recent) return load_recent(job);
        if (job.working_copy) {
            PickerWorkingCopy journal(profile);
            auto &plan = *job.working_copy;
            int rc = journal.run(plan, job.documents, [&] {
                return generation != job.generation || job.copy_cancel->load();
            }, job.preview.thumbnail, job.thumbnail_box);
            job.pending_copy = journal.pending();
            if (rc || !plan.published) return rc;
            DocumentVersion approved;
            if (int error = read_document(plan.target, approved, false)) return error;
            if (!picker_revision(plan.staged, approved.file.object) || approved.file.multiple ||
                !PickerIdentity::same(approved.parent.object, plan.parent)) return EAGAIN;
            job.target = plan.target;
            job.parent = approved.parent;
            job.checked = approved.file;
            job.action = Action::Open;
            job.verified_open = true;
            return 0;
        }
        if (job.export_plan) {
            PickerExportRecovery journal(profile);
            int error = journal.run(*job.export_plan, job.documents, job.issues, [&] {
                job.paths.clear();
                job.issues.clear();
                return verify_collection(job);
            });
            job.pending_export = journal.pending();
            return error;
        }
        if (job.append_catalogue) {
            PickerJournal sets(profile, "file-picker-sets-" + std::to_string(profile.account));
            auto current = [&] {
                return profile.attached() && PickerJournal::matches(sets.path, *job.append_catalogue) &&
                       PickerJournal::matches(sets.marker, {});
            };
            if (!current()) return EAGAIN;
            if (int error = verify_collection(job)) return error;
            return current() ? 0 : EAGAIN;
        }
        if (job.action == Action::VerifyCollection) {
            if (int error = verify_collection(job)) return error;
            return job.clipboard_export ? job.clipboard_export->prepare(job.documents, job.issues) : 0;
        }
        if (job.action == Action::SortSearch) {
            job.sort_results();
            return 0;
        }
        if (job.action == Action::Search) {
            SearchBudget budget;
            if (job.by_content) {
                if (job.filter_query.empty() || !Utf8::valid(job.filter_query)) return EINVAL;
                if (job.filter_query.size() > 4096) { job.limited = true; return 0; }
                budget.literal.compile(job);
            }
            int root = open_folder(job.target);
            if (root < 0) return errno;
            int error = search_tree(job, budget, job.target, root, 0);
            if (job.by_content && !error) {
                auto &results = job.snapshot.results;
                results.erase(std::remove_if(results.begin(), results.end(), [&](const auto &row) {
                    if (generation != job.generation) return true;
                    if (!check_selection(row->location->path, row->location->parent, row->identity, true)) return false;
                    job.skipped = true;
                    return true;
                }), results.end());
            }
            job.sort_results();
            return error;
        }
        if (job.action == Action::Filter) return filter_files(job);
        if (job.rescan) {
            if (job.expected) {
                if (int error = validate(job)) return error;
            }
            return scan(job);
        }
        auto &target = job.target;
        // A remembered location can only start a directory scan. In particular,
        // a folder replaced by a file must never become an initial selection.
        if (job.action == Action::Initial && target.empty()) {
            if (profile.attached() && !profile.location_key.empty()) {
                auto filter = job.filter_ids.front();
                auto choice = profile.base.find(job.filter_key);
                if (choice != profile.base.end() && std::find(job.filter_ids.begin(), job.filter_ids.end(),
                    choice->second) != job.filter_ids.end()) filter = choice->second;
                auto saved = profile.base.find(profile.location_key + "." + filter);
                if (saved != profile.base.end()) {
                    PickerPosition pos;
                    if (pos.decode(saved->second)) {
                        target = pos.directory;
                        job.position = std::move(pos);
                    }
                } else if (auto legacy = profile.base.find(profile.location_key); legacy != profile.base.end())
                    target = PickerLocations::directory(legacy->second);
            }
            if (target.empty()) target = PickerLocations::directory(home);
            if (target.empty()) target = "/";
            return scan(job);
        }
        if (target.front() != '/') {
            char cwd[256];
            if (!getcwd(cwd, sizeof(cwd))) return errno;
            target = join_path(cwd, target);
        }
        if (job.action == Action::InspectDestination) {
            auto &result = job.destination;
            if (job.checked) {
                result.error = validate(job);
                if (result.error) return 0;
            }
            result.error = result.inspect(target, job.save_extension, job.parent);
            if (result.error) result.find_ancestor();
            return 0;
        }
        if (job.action == Action::Collect) {
            DocumentVersion version;
            if (int error = read_document(target, version)) {
                if (S_ISDIR(version.file.type)) return scan(job);
                return error;
            }
            job.documents.push_back({std::move(target), version});
            return 0;
        }
        if (job.action == Action::Create) return create(job);
        bool append_suffix = PickerDestination::needs_suffix(target, job.save_extension);
        if (append_suffix) {
            // Preserve navigation into a typed directory. A row for the bare
            // name cannot authorize replacement of the suffixed file.
            struct stat st{};
            if (!job.expected && !stat(target.c_str(), &st) && S_ISDIR(st.st_mode)) return scan(job);
            if (target.back() == '/') return ENOTDIR;
            target += job.save_extension;
            job.expected.reset();
        }
        if (job.save_choice != SaveChoice::Inspect) {
            if (int error = validate(job)) return error;
            if (job.save_choice == SaveChoice::KeepBoth) {
                if (access(parent_dir(target).c_str(), W_OK | X_OK)) return errno;
                if (int error = find_copy(job)) return error;
            }
        } else if (job.expected) {
            job.checked = job.expected->identity;
            if (job.action == Action::Open && job.expected->recent && job.expected->recent->path != target) {
                // A relocated result must still be a direct, unambiguous file.
                auto epoch = szpont_tree_epoch();
                DocumentVersion now;
                if (CollectionRelocation::directories(parent_dir(target)) || read_document(target, now, false) ||
                    now.file.multiple || !(now.parent == job.parent) || !now.file.same_revision(*job.checked) ||
                    epoch != szpont_tree_epoch()) return EAGAIN;
            }
            if (int error = validate(job)) return error;
            if (job.action == Action::Browse) {
                if (int error = scan(job)) return error;
                return validate(job);
            }
        } else {
            if (job.action == Action::Browse) return scan(job);
            if (job.action == Action::Refresh) {
                if (int error = scan(job)) return error;
                return job.recursive ? 0 : filter_files(job);
            }
            PickerIdentity actual;
            int error = actual.read(target);
            if (!error && S_ISDIR(actual.type)) return append_suffix ? EISDIR : scan(job);
            if (error && (error != ENOENT || job.action == Action::Open)) return error;
            if (target.back() == '/') return ENOTDIR;
            if (!error) job.checked = actual;
            if (job.action == Action::Initial) {
                job.initial_name = target.substr(target.find_last_of('/') + 1);
                target = parent_dir(target);
                return scan(job);
            }
            // A typed name may point outside the listed directory. Bind the
            // actual parent and either the existing file or its absence.
            if (!job.parent.type) {
                if (int rc = job.parent.read(parent_dir(target))) return rc;
                if (!S_ISDIR(job.parent.type)) return ENOTDIR;
            }
        }
        bool save = job.action == Action::Save;
        if (save) {
            if (int rc = job.destination.inspect(target, {}, job.parent)) return rc;
        }
        // A read-only original can still be saved under a new sibling name.
        if (save && job.save_choice != SaveChoice::Inspect && job.destination.cannot_replace) return EACCES;
        if (job.checked && !save && access(target.c_str(), R_OK)) return errno;
        if (int error = validate(job)) return error;
        job.accepted = true;
        return 0;
    }
};

bool RecentDocument::revalidate() const {
    DocumentVersion now;
    return recordable() && !PickerIO::read_document(path, now) && *this == capture(path, now.file, now.parent);
}

bool merge_recent(RecentProfile &current, const RecentRelocation &review, bool remove) {
    return review.merge(current, remove, PickerIO::read_document);
}

} // namespace

const char *FilePicker::SaveTarget::conflict() const {
    file_version_t current{};
    auto folder = parent_dir(path);
    if (!parent.filesystem || szpont_lversion(folder.c_str(), &current) ||
        !PickerIdentity::same(parent, current)) return picker_text("Destination folder changed or unavailable.");
    if (access(folder.c_str(), W_OK | X_OK)) return picker_text("Permission denied.");
    if (szpont_lversion(path.c_str(), &current)) {
        if (errno != ENOENT) return picker_text("Cannot verify the destination.");
        return version ? picker_text("The selected file was deleted.") : nullptr;
    }
    if (!version) return picker_text("A file appeared at the selected name.");
    if (!version->filesystem || !PickerIdentity::same(*version, current)) return picker_text("The selected file was replaced.");
    return version->changes != current.changes ? picker_text("The selected file contents or metadata changed.") : nullptr;
}

bool FilePicker::Filter::matches_extension(std::string_view folded_name) const {
    return std::any_of(extensions.begin(), extensions.end(), [&](const std::string &ext) {
        return !ext.empty() && folded_name.size() >= ext.size() &&
               folded_name.compare(folded_name.size() - ext.size(), ext.size(), ext) == 0;
    });
}

// Let Alt navigation bubble to the dialog before text or list cursor handling.
template<class Control>
struct FilePicker::NavigationInput : Control {
    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_F3 || event.keysym() == XK_F5) return;
        if (event.modifiers().alt && (event.keysym() == XK_Left || event.keysym() == XK_Right ||
            event.keysym() == XK_Up || event.keysym() == XK_Home)) return;
        Control::on_key_down(event);
    }
};

struct FilePicker::Content : Widget {
    struct FileList : NavigationInput<ListBox> {
        PickerSnapshot snapshot;
        int item_count() const override {
            return static_cast<int>(snapshot.results.empty() ? snapshot.visible.size() : snapshot.results.size());
        }
        const PickerSnapshot::Row &row_at(int index) const {
            if (!snapshot.results.empty()) return *snapshot.results[index];
            return (*snapshot.rows)[snapshot.visible[index]];
        }
        mutable ListEntry displayed;
        std::shared_ptr<const PickerTimeZone> zone;
        std::string date(time_t stamp) const {
            auto text = zone ? zone->format(stamp) : std::string{};
            return text.empty() ? picker_text("Unknown date") : text;
        }
        const ListEntry &item_at(int index) const override {
            auto &row = row_at(index);
            using Date = PickerSnapshot::Row::Date;
            if (!row.detail_key && row.date_style == Date::Hidden) return row.entry;
            displayed = row.entry;
            if (row.detail_key) displayed.detail.insert(row.detail_offset, picker_text(row.detail_key));
            if (row.date_style != Date::Hidden) {
                auto prefix = date(row.modified.tv_sec);
                if (row.date_style == Date::BeforeText) prefix += " · ";
                displayed.detail.insert(0, prefix);
            }
            return displayed;
        }
        bool can_mark(int index) const override {
            return S_ISREG(row_at(index).identity.type) && !row_at(index).changed;
        }
        PickerSnapshot::Choice choice(int index) const {
            if (index < 0 || index >= item_count()) return {};
            if (!snapshot.results.empty()) return snapshot.results[index];
            return PickerSnapshot::Choice(snapshot.rows, &row_at(index));
        }
        int locate(const PickerSnapshot::Row &old, const PickerIO::Job &projection) const {
            if (old.location) {
                // Recursive results are bounded and can contain duplicate basenames.
                for (size_t i = 0; i < snapshot.results.size(); ++i) {
                    const auto &row = *snapshot.results[i];
                    if (row.location->path == old.location->path && row.location->parent == old.location->parent &&
                        row.identity == old.identity) return int(i);
                }
                return -1;
            }
            auto it = projection.by_name.find(old.entry.title);
            if (it != projection.by_name.end())
                return row_at(it->second).identity == old.identity ? it->second : -1;
            // Only follow a rename if neither side could be a hard-link alias.
            if (old.identity.multiple) return -1;
            auto &id = old.identity.link.inode ? old.identity.link : old.identity.object;
            auto match = projection.unique_files.find({id.filesystem, id.inode});
            if (match == projection.unique_files.end() || match->second < 0) return -1;
            return row_at(match->second).identity == old.identity ? match->second : -1;
        }
    };
    FilePicker &picker;
    ConnectionId region_connection{};
    ThemeManager::Region presentation_region;
    std::string original_title;
    size_t locator_prefix{};
    std::string bookmark_old, bookmark_new;
    bool save;
    Signal<const SaveTarget &> on_save;
    Signal<const std::string &, file_version_t> on_directory;
    std::string save_extension;
    std::shared_ptr<Button> inspect_again, accessible_parent;
    SaveRequirements save_requirements;
    std::optional<uint64_t> final_available;
    std::optional<PickerDestination> inspected;
    std::string inspected_path, inspected_suffix;
    uint64_t inspection_generation{};
    int inspection_ticks{};
    std::vector<Filter> filters;
    std::string query;
    std::shared_ptr<TextBox> search{std::make_shared<NavigationInput<TextBox>>()};
    std::shared_ptr<SegmentedControl> types{std::make_shared<NavigationInput<SegmentedControl>>()};
    std::shared_ptr<SegmentedControl> order{std::make_shared<NavigationInput<SegmentedControl>>()};
    std::shared_ptr<Button> direction{std::make_shared<Button>(picker_text("Ascending"))};
    bool descending{};
    std::vector<std::string> filter_ids;
    std::string filter_key;
    std::set<std::string> edited_fields;
    std::string view_error, recent_error;
    std::string directory;
    std::string status;
    std::shared_ptr<TextBox> path{std::make_shared<NavigationInput<TextBox>>()};
    std::shared_ptr<FileList> files{std::make_shared<FileList>()};
    std::shared_ptr<Button> paste{std::make_shared<Button>(picker_text("Paste files"))};
    std::shared_ptr<PickerProjectReview> clipboard{std::make_shared<PickerProjectReview>()};
    std::optional<PickerProjectScan> paste_project;
    std::shared_ptr<Button> show_files{std::make_shared<Button>(picker_text("Show in Szponter"))};
    std::shared_ptr<PickerReveal> reveal{std::make_shared<PickerReveal>()};
    PickerIdentity reveal_parent;
    std::shared_ptr<Button> copy_list{std::make_shared<Button>(picker_text("Copy list…"))};
    std::shared_ptr<Button> copy_marked{std::make_shared<Button>(picker_text("Copy selected…"))};
    std::shared_ptr<Button> back{std::make_shared<Button>(picker_text("Back"))};
    std::shared_ptr<Button> forward{std::make_shared<Button>(picker_text("Forward"))};
    std::shared_ptr<Button> home{std::make_shared<Button>(picker_text("Home"))};
    std::shared_ptr<Button> up{std::make_shared<Button>(picker_text("Up"))};
    std::shared_ptr<ListBox> places{std::make_shared<NavigationInput<ListBox>>()};
    std::shared_ptr<Button> recent{std::make_shared<Button>(picker_text("Recent documents"))};
    std::shared_ptr<Button> forget{std::make_shared<Button>(picker_text("Remove entry"))};
    std::shared_ptr<Button> clear_recent{std::make_shared<Button>(picker_text("Clear history"))};
    std::shared_ptr<Button> review{std::make_shared<Button>(picker_text("Use current version"))};
    std::shared_ptr<Button> repair_history{std::make_shared<Button>(picker_text("Repair…"))};
    std::shared_ptr<TextBox> history_base{std::make_shared<NavigationInput<TextBox>>()};
    std::shared_ptr<Button> choose_base{std::make_shared<Button>(picker_text("New folder…"))};
    std::shared_ptr<Button> apply_history{std::make_shared<Button>(picker_text("Apply"))};
    std::shared_ptr<Button> prune_history{std::make_shared<Button>(picker_text("Remove stale"))};
    std::optional<RecentRelocation> history_review;
    file_version_t history_version{};
    bool confirm_prune{};
    std::shared_ptr<FilePicker> locator;
    std::shared_ptr<DialogPanel> bookmark_review{std::make_shared<DialogPanel>()};
    bool locating_bookmark{};
    bool close_after_locator{};
    std::weak_ptr<Content> repair_owner;
    std::shared_ptr<const RecentDocument> repair_source;
    uint64_t repair_epoch{};
    std::shared_ptr<Switch> remember{std::make_shared<Switch>(picker_text("Remember opens"))};
    bool showing_recent{};
    uint64_t displayed_epoch{};
    std::optional<RecentEdit> approved;
    using Phase = PickerCloseState::Phase;
    std::shared_ptr<PickerCloseState> closing{std::make_shared<PickerCloseState>()};
    std::function<void()> deliver;
    bool submitted_open{};
    std::string initial_path;
    std::optional<PickerPosition> resume;
    std::optional<PickerPosition> accepted_position;
    std::string active_filter{"all"};
    std::shared_ptr<Button> add{std::make_shared<Button>(picker_text("Add bookmark"))};
    std::shared_ptr<Button> remove{std::make_shared<Button>(picker_text("Remove bookmark"))};
    std::shared_ptr<TextBox> folder_name{std::make_shared<NavigationInput<TextBox>>()};
    std::shared_ptr<Button> create{std::make_shared<Button>(picker_text("Preview path"))};
    std::shared_ptr<Button> rename_button{std::make_shared<Button>(picker_text("Rename (F2)"))};
    std::shared_ptr<TextBox> new_name{std::make_shared<NavigationInput<TextBox>>()};
    PickerSnapshot::Choice renaming;
    PickerIdentity rename_parent;
    using Rename = PickerRenameJournal;
    std::optional<Rename::Intent> pending_rename;
    std::shared_ptr<DialogPanel> rename_review{std::make_shared<DialogPanel>()};
    std::shared_ptr<Switch> hidden{std::make_shared<Switch>(picker_text("Show hidden"))};
    std::shared_ptr<Switch> recursive{std::make_shared<Switch>(picker_text("Subfolders"))};
    std::shared_ptr<Switch> content_search{std::make_shared<Switch>(picker_text("Content"))};
    std::shared_ptr<Switch> match_case{std::make_shared<Switch>(picker_text("Match case"))};
    std::shared_ptr<Button> cancel{std::make_shared<Button>(picker_text("Cancel"))};
    std::shared_ptr<Button> edit_name{std::make_shared<Button>(picker_text("Edit name"))};
    std::shared_ptr<Button> keep_both{std::make_shared<Button>(picker_text("Keep both"))};
    std::shared_ptr<Button> apply;
    using Action = PickerIO::Action;
    using SaveChoice = PickerIO::SaveChoice;
    using Operation = BookmarkJob::Operation;
    std::shared_ptr<PickerIO> io;
    std::unique_ptr<PickerIO::Job> retry;
    std::unique_ptr<PickerIO::Job> final_check;
    uint64_t checking_final{};
    using Tree = PickerDirectoryTree;
    std::optional<Tree> folder_plan;
    std::string folder_summary;
    enum class FolderStep { Review, Confirm, Retry } folder_step{FolderStep::Review};
    struct Viewport {
        // Stay at the start if the user hasn't scrolled. Copy just one row
        // so history doesn't retain the entire directory allocation.
        std::optional<PickerSnapshot::Row> top;
    };
    struct Visit {
        std::string path;
        PickerIdentity folder;
        std::optional<PickerSnapshot::Row> selection;
        std::string search;
        int type;
        Viewport viewport;
        bool hidden, recursive, content, sensitive;
    };
    std::vector<Visit> history;
    int cursor{-1}, pending_cursor{-1};
    std::string home_path, bookmark_error;
    Bookmarks bookmarks;
    PickerBookmarkRepair::Labels bookmark_labels;
    std::optional<PickerBookmarkRepair::Repair> queued_repair;
    PickerLocations::Places locations, visit_locations;
    uint64_t location_visit{};
    int location_watch{-1};
    bool location_changed{};
    std::string suggested_folder;
    file_version_t suggested_identity{};
    bool bookmark_busy{};
    int bookmark_ticks{};
    std::string draft, pending_parent;
    uint64_t revision{};
    TimerId timer{};
    int watch{-1}, ticks{};
    Action active{Action::Initial};
    bool busy{}, edited{}, dirty{}, refresh_error{}, selected_request{};
    std::optional<PickerSnapshot::Row> selection;
    // Marks are transient; the ordered collection owns only paths and tokens.
    std::vector<PickerSnapshot::Choice> choices;
    PickerSnapshot::Choice focus, anchor;
    struct CollectedEntry {
        CollectedDocument document;
        CollectionIssue issue;
    };
    std::vector<CollectedEntry> collection;
    std::shared_ptr<Button> recover_draft{std::make_shared<Button>(picker_text("Review draft…"))};
    std::shared_ptr<PickerDraftReview> draft_review{std::make_shared<PickerDraftReview>()};
    std::shared_ptr<PickerDraft::Lease> adopting;
    std::string draft_error, resume_folder;
    bool draft_active{}, retiring_draft{};
    std::optional<CollectionRelocation> relocation;
    std::shared_ptr<TextBox> old_base{std::make_shared<NavigationInput<TextBox>>()};
    std::shared_ptr<Button> relocate{std::make_shared<Button>(picker_text("Relocate…"))};
    std::string restored_name;
    PickerCollections::Documents restored_base;
    std::shared_ptr<PickerCollectionMerge> set_review{std::make_shared<PickerCollectionMerge>()};
    std::shared_ptr<PickerSetAppend> append_review{std::make_shared<PickerSetAppend>()};
    std::shared_ptr<PickerCollectionExport> exporter{std::make_shared<PickerCollectionExport>()};
    std::shared_ptr<WorkingCopyPanel> copy_panel{std::make_shared<WorkingCopyPanel>()};
    std::shared_ptr<Button> working_copy{std::make_shared<Button>(picker_text("Working copy…"))};
    bool pending_copy{};
    bool pending_export{};
    std::shared_ptr<Button> recover_export{std::make_shared<Button>(picker_text("Recover export…"))};
    std::shared_ptr<Button> export_set{std::make_shared<Button>(picker_text("Export set…"))};
    std::shared_ptr<Button> export_list{std::make_shared<Button>(picker_text("Export list…"))};
    std::shared_ptr<Button> import_list{std::make_shared<Button>(picker_text("Import list…"))};
    int reselect_index{-1};
    std::shared_ptr<ListBox> collected{std::make_shared<NavigationInput<ListBox>>()};
    std::shared_ptr<Button> collect{std::make_shared<Button>(picker_text("Add to list"))};
    std::shared_ptr<Button> basket{std::make_shared<Button>(picker_text("List (0)"))};
    std::shared_ptr<Button> earlier{std::make_shared<Button>(picker_text("Move up"))};
    std::shared_ptr<Button> later{std::make_shared<Button>(picker_text("Move down"))};
    std::shared_ptr<Button> discard{std::make_shared<Button>(picker_text("Remove"))};
    std::shared_ptr<Button> use_current{std::make_shared<Button>(picker_text("Use current version"))};
    std::shared_ptr<Button> recheck{std::make_shared<Button>(picker_text("Check again"))};
    PickerCollections saved_sets;
    bool sets_busy{}, sets_loaded{};
    std::shared_ptr<std::atomic<bool>> import_stop;
    std::shared_ptr<ListBox> set_list{std::make_shared<NavigationInput<ListBox>>()};
    std::shared_ptr<TextBox> set_name{std::make_shared<NavigationInput<TextBox>>()};
    std::shared_ptr<Button> reload_sets{std::make_shared<Button>(picker_text("Reload sets"))};
    std::shared_ptr<Button> organize_sets{std::make_shared<Button>(picker_text("Merge / move…"))};
    std::shared_ptr<Button> load_set{std::make_shared<Button>(picker_text("Load"))};
    std::shared_ptr<Button> append_set{std::make_shared<Button>(picker_text("Append…"))};
    std::shared_ptr<Button> save_set{std::make_shared<Button>(picker_text("Save new"))};
    std::shared_ptr<Button> update_set{std::make_shared<Button>(picker_text("Update"))};
    std::shared_ptr<Button> delete_set{std::make_shared<Button>(picker_text("Delete"))};
    enum class SetAction { Load, Update, Delete };
    std::optional<SetAction> confirm_set;
    bool filter_pending{}, conflict{};
    bool searching{};
    std::string search_info;
    std::optional<Viewport> pending_view;
    std::shared_ptr<Switch> preview_toggle{std::make_shared<Switch>(picker_text("Preview"), true)};
    std::shared_ptr<Button> preview_encoding{std::make_shared<Button>("")};
    std::shared_ptr<Button> preview_existing{std::make_shared<Button>("")};
    bool save_preview_open{};
    std::string replacement_input;
    std::optional<CollectedDocument> replacement, preview_target;
    DocumentPreview preview;
    uint64_t preview_generation{};
    size_t current_match{}, requested_match{};
    int preview_ticks{};

    void clear_preview() {
        if (io && preview_generation && preview_generation == io->generation) ++io->generation;
        preview_generation = 0;
        preview_target.reset();
        preview = {};
        current_match = requested_match = 0;
        preview_encoding->set_visible(false);
        update();
    }

    void show_save_preview(bool open) {
        clear_preview();
        save_preview_open = open;
        preview_toggle->set_visible(!replacement);
        preview_existing->set_visible(replacement.has_value());
        preview_existing->set_text(picker_text(open ? "Close preview" : "Preview existing file"));
        files->set_visible(!open);
        arrange(bounds());
        if (open) sync_preview();
        update_buttons();
        update();
    }

    void cancel_replacement() {
        if (!replacement) return;
        replacement.reset();
        if (repair_source) {
            recent->set_enabled(false);
            apply->set_enabled(true);
        } else {
            if (edit_name->is_focused() || keep_both->is_focused() || preview_existing->is_focused()) path->set_focus();
            edit_name->set_visible(false);
            keep_both->set_visible(false);
            apply->set_text(picker_text("Save"));
            replacement_input.clear();
            show_save_preview(false);
        }
        status.clear();
        clear_preview();
    }

    void save_target_changed() {
        cancel_replacement();
        reset_destination();
        dirty = true;
        status = picker_text("Destination changed. Review the file again.");
        path->set_focus();
        update();
    }

    // Previews borrow the scan mailbox only when idle. A real operation
    // always supersedes them and never waits for a preview to complete.
    void sync_preview(bool recheck = false, bool switch_encoding = false) {
        if (!io || busy || searching || filter_pending || collected->is_visible() ||
            !(save && replacement ? save_preview_open : preview_toggle->is_checked())) return;
        const auto *row = selection ? &*selection : focus && focus->changed ? focus.get() :
            choices.empty() ? nullptr : files->marks_.count(files->selected_) ? focus.get() : choices.front().get();
        if (!replacement && (!row || !S_ISREG(row->identity.type))) {
            if (preview_target) clear_preview();
            return;
        }
        CollectedDocument doc = replacement ? *replacement : CollectedDocument{
            row->location ? row->location->path : join_path(directory, row->entry.title),
            {row->identity, row->location ? row->location->parent : files->snapshot.folder}};
        bool same = preview_target && preview_target->path == doc.path &&
            doc.approved.same_parent(preview_target->approved) &&
            doc.approved.file.same_revision(preview_target->approved.file);
        auto encoding = same && switch_encoding ? preview.alternative : DocumentPreview::Encoding::Auto;
        if (same && !switch_encoding &&
            (preview_generation == io->generation || (!preview.format.empty() && !recheck))) return;
        if (!same || switch_encoding) clear_preview();
        auto job = std::make_unique<PickerIO::Job>();
        job->action = Action::Preview;
        if (save_preview_open) {
            job->save_preview = true;
            job->save_input = replacement_input;
            job->save_extension = save_extension;
            job->thumbnail_box = {files->width() - ui_px(12), files->height() - ui_px(64)};
        }
        job->encoding = encoding;
        job->target = doc.path;
        job->parent = doc.approved.parent;
        job->checked = doc.approved.file;
        job->review_only = same && !preview.format.empty();
        if (!job->review_only && !replacement && row->location && by_content() && tree_search()) {
            job->by_content = true;
            job->filter_query = search->text();
            job->match_case = match_case->is_checked();
        }
        preview_target = std::move(doc);
        io->request(std::move(job));
        preview_generation = io->generation;
        preview_ticks = 0;
        update();
    }

    bool move_match(bool backwards) {
        size_t count = preview.matches.size();
        if (!count || busy || searching || filter_pending) return false;
        requested_match = (requested_match + (backwards ? count - 1 : 1)) % count;
        // Coalesce repeated keys behind one revision check. Only advance the
        // visible cursor when that check returns for this preview generation.
        sync_preview(true);
        return true;
    }

    Viewport viewport() const {
        if (!files->item_count() && pending_view) return *pending_view;
        if (files->first_ > 0 && files->first_ < files->item_count()) return {files->row_at(files->first_)};
        return {};
    }

    void restore_viewport(const PickerIO::Job &job) {
        int first = pending_view && pending_view->top ? files->locate(*pending_view->top, job) : 0;
        if (first < 0) first = query.empty() ? 0 : job.folders;
        files->first_ = std::min(first, std::max(0, files->item_count() - files->visible_rows()));
        pending_view.reset();
    }

    // Ctrl+arrows move the cursor without emitting a selection change.
    void capture_focus() {
        if (files->multiple_ && files->selected_ >= 0) {
            focus = files->choice(files->selected_);
            anchor = files->choice(files->anchor_);
        }
    }

    Content(FilePicker &parent, bool save_mode, std::vector<Filter> options)
        : Widget("FilePicker"), picker(parent), save(save_mode), filters(std::move(options)),
          apply(std::make_shared<Button>(save ? picker_text("Save") : picker_text("Open"))) {
        closing->stay->on_click.connect([this] { stay_open(); });
        closing->retry->on_click.connect([this] { retry_close(); });
        closing->leave->on_click.connect([this] {
            if (closing->phase != Phase::Review || !io) return;
            closing->display(Phase::Leaving);
            if (draft_active) {
                retire_draft();
                return;
            }
            // Complete outside button dispatch: on_close may drop the last owner.
            while (eventfd_write(io->fd, 1) < 0 && errno == EINTR) {}
        });
        add_child(path);
        if (save) {
            inspect_again = std::make_shared<Button>(picker_text("Refresh (F5)"));
            accessible_parent = std::make_shared<Button>(picker_text("Accessible parent"));
            add_child(inspect_again);
            add_child(accessible_parent);
            accessible_parent->set_visible(false);
            inspect_again->on_click.connect([this] { refresh_destination(); });
            accessible_parent->on_click.connect([this] {
                if (!current_destination() || inspected->ancestor.empty()) return;
                request(Action::Browse, inspected->ancestor, -1, false, false, {}, Tree::Operation::Review,
                        SaveChoice::Inspect, inspected->ancestor_identity);
            });
        }
        if (!save) {
            add_child(paste);
            paste->on_click.connect([this] { picker.paste_files(); });
        }
        add_child(search);
        order->set_options({picker_text("Name"), picker_text("Modified"), picker_text("Size"), picker_text("Type")});
        order->on_selected.connect([this](int index) {
            change_view("sort", std::to_string(index));
            reorder();
        });
        direction->on_click.connect([this] {
            descending = !descending;
            direction->set_text(descending ? picker_text("Descending") : picker_text("Ascending"));
            change_view("descending", descending ? "1" : "0");
            reorder();
        });
        add_child(order);
        add_child(direction);
        if (!save) {
            add_child(recent);
            add_child(forget);
            add_child(clear_recent);
            add_child(review);
            add_child(repair_history);
            add_child(history_base);
            history_base->set_placeholder(picker_text("Original base folder"));
            history_base->on_text_changed.connect([this](const std::string &) {
                if (history_review) history_controls();
            });
            for (auto &control : {choose_base, apply_history, prune_history}) add_child(control);
            repair_history->on_click.connect([this] {
                if (busy || !showing_recent) return;
                if (history_review) history_review.reset();
                else history_review.emplace();
                project_current();
            });
            choose_base->on_click.connect([this] { choose_history_base(); });
            apply_history->on_click.connect([this] { publish_history(false); });
            prune_history->on_click.connect([this] { publish_history(true); });
            add_child(remember);
            recent->set_enabled(false);
            recent->on_click.connect([this] {
                if (!repair_source) return show_recent(!showing_recent);
                if (replacement && !busy && (!preview_toggle->is_checked() || !preview.format.empty()))
                    finish_repair(*replacement, true);
            });
            forget->on_click.connect([this] {
                auto row = files->choice(files->selected());
                if (row && row->recent) edit_recent({RecentEdit::Remove, {*row->recent}});
            });
            clear_recent->on_click.connect([this] { edit_recent({RecentEdit::Clear, {}}); });
            remember->on_toggled.connect([this](bool enabled) {
                edit_recent({enabled ? RecentEdit::Enable : RecentEdit::Disable, {}, displayed_epoch});
            });
            review->on_click.connect([this] {
                int i = files->selected();
                auto row = files->choice(i);
                if (history_review && !busy && row && row->location) {
                    auto &proposal = history_review->move.rows[i];
                    proposal.selected = !proposal.selected;
                    files->snapshot.results[i] = history_review->row(i);
                    review->set_text(proposal.selected ? picker_text("Exclude") : picker_text("Include"));
                    history_controls();
                    files->update();
                    return;
                }
                if (!showing_recent || busy || !row || !row->recent || focus != row) return;
                if (!row->location) return locate_document(row->recent);
                if (!row->changed) return;
                auto confirmed = std::make_shared<PickerSnapshot::Row>(*row);
                confirmed->changed = false;
                confirmed->detail_key = "Reviewed · ";
                confirmed->entry.detail = parent_dir(row->location->path);
                files->snapshot.results[i] = std::move(confirmed);
                files->set_selected(i, true);
            });
            recent_controls(false);
            add_child(content_search);
            add_child(match_case);
            content_search->on_toggled.connect([this](bool) {
                sync_search_mode();
                schedule_filter();
            });
            match_case->on_toggled.connect([this](bool) { schedule_filter(); });
            add_child(recursive);
            recursive->on_toggled.connect([this](bool checked) {
                change_view("recursive", checked ? "1" : "0");
                schedule_filter();
            });
        }
        search->set_placeholder(picker_text("Search files (Ctrl+F)"));
        search->on_text_changed.connect([this](const std::string &text) {
            query = picker_key(text);
            schedule_filter();
        });
        search->on_return_pressed.connect([this](const std::string &) { files->set_focus(); });
        if (!filters.empty()) {
            std::vector<std::string> labels;
            for (auto &filter : filters) {
                labels.push_back(picker_caption(filter.label));
                for (auto &ext : filter.extensions) {
                    ext = picker_key(ext);
                    if (!ext.empty() && ext.front() != '.') ext.insert(ext.begin(), '.');
                }
                filter_ids.push_back(picker_filter_id(filter));
            }
            filter_key = "filter";
            for (const auto &id : std::set<std::string>(filter_ids.begin(), filter_ids.end()))
                filter_key += ":" + id;
            filter_ids.push_back("all");
            labels.push_back(picker_text("All files"));
            types->set_options(std::move(labels));
            types->on_selected.connect([this](int index) {
                remember_position();
                active_filter = filter_ids[index];
                if (!collection.empty()) save_draft();
                if (!filter_key.empty()) change_view(filter_key, filter_ids[index]);
                schedule_filter();
            });
            add_child(types);
        }
        add_child(back);
        add_child(forward);
        add_child(up);
        add_child(home);
        add_child(add);
        add_child(remove);
        add_child(places);
        back->on_click.connect([this] { travel(-1); });
        forward->on_click.connect([this] { travel(1); });
        home->on_click.connect([this] { request(Action::Browse, home_path); });
        add->on_click.connect([this] { change_bookmarks(Operation::Add, directory); });
        remove->on_click.connect([this] {
            if (selected_bookmark()) change_bookmarks(Operation::Remove, places->item_at(places->selected()).detail);
        });
        auto browse_place = [this](int index) {
            if (index < 0) return;
            auto target = places->item_at(index).detail;
            if (!suggested_folder.empty() && index == 0)
                return request(Action::Browse, target, -1, false, false, suggested_identity);
            if (index < bookmark_offset()) return request(Action::Browse, target);
            const auto &entry = bookmarks[index - bookmark_offset()];
            request(Action::Browse, target, -1, false, false, entry.identity);
        };
        places->on_selected.connect(browse_place);
        places->on_activated.connect(browse_place);
        update_buttons();
        add_child(folder_name);
        add_child(create);
        add_child(new_name);
        new_name->set_visible(false);
        add_child(rename_button);
        add_child(working_copy);
        working_copy->set_visible(!save);
        working_copy->on_click.connect([this] { picker.begin_working_copy(); });
        rename_button->on_click.connect([this] {
            if (renaming) commit_rename();
            else if (!pending_rename && can_undo_folder()) make_folder(true);
            else picker.begin_rename();
        });
        new_name->on_return_pressed.connect([this](const std::string &) { commit_rename(); });
        add_child(hidden);
        folder_name->set_placeholder(picker_text("Relative folder path, e.g. Documents/Projects"));
        create->set_enabled(false);
        create->on_click.connect([this] {
            if (renaming) cancel_rename();
            else make_folder();
        });
        folder_name->on_return_pressed.connect([this](const std::string &) { make_folder(); });
        folder_name->on_text_changed.connect([this](const std::string &) {
            if (folder_plan && !folder_plan->owns_entries()) folder_plan.reset();
            if (!folder_plan) folder_step = FolderStep::Review;
            status.clear();
            update_create_label();
            update();
        });
        hidden->on_toggled.connect([this](bool checked) {
            change_view("hidden", checked ? "1" : "0");
            schedule_filter();
        });
        add_child(files);
        add_child(old_base);
        old_base->set_visible(false);
        old_base->set_placeholder(picker_text("Original base folder"));
        for (const auto &button : {basket, collect, earlier, later, discard, use_current, recheck, relocate}) {
            add_child(button);
            button->set_visible(false);
        }
        add_child(collected);
        add_child(recover_draft);
        add_child(recover_export);
        recover_export->set_visible(false);
        recover_export->on_click.connect([this] { begin_export(false); });
        recover_draft->set_visible(false);
        recover_draft->on_click.connect([this] {
            if (!io || !collection.empty() || !draft_review->offer || sets_busy ||
                (busy && active != Action::Refresh)) return;
            draft_review->included.assign(draft_review->offer->documents.size(), true);
            draft_review->set_visible(true);
            picker.set_focus_scope(draft_review.get());
            draft_review->refresh(draft_review->offer->focus);
            draft_review->list->set_focus();
        });
        collected->set_visible(false);
        copy_list->on_click.connect([this] { begin_copy(false); });
        copy_marked->on_click.connect([this] { begin_copy(true); });
        add_child(set_list);
        add_child(set_name);
        set_name->set_placeholder(picker_text("New set name"));
        set_name->set_visible(false);
        set_list->set_visible(false);
        for (const auto &button : {reload_sets, organize_sets, load_set, append_set, save_set, update_set, delete_set, export_set, export_list, import_list, copy_list, copy_marked}) {
            add_child(button);
            button->set_visible(false);
        }
        set_list->on_selected.connect([this](int) { reset_confirmation(); update_collection_buttons(); });
        set_list->on_activated.connect([this](int) { restore_set(); });
        load_set->on_click.connect([this] { restore_set(); });
        append_set->on_click.connect([this] { restore_set(true); });
        reload_sets->on_click.connect([this] { edit_sets(CollectionEdit::Read); });
        organize_sets->on_click.connect([this] {
            int i = set_list->selected();
            if (!io || !sets_loaded || sets_busy || relocation || checking_collection() || i < 0) return;
            reset_confirmation();
            set_review->organize(saved_sets, set_list->item_at(i).title);
        });
        save_set->on_click.connect([this] { edit_sets(CollectionEdit::Create); });
        update_set->on_click.connect([this] { edit_sets(CollectionEdit::Update); });
        delete_set->on_click.connect([this] { edit_sets(CollectionEdit::Delete); });
        relocate->on_click.connect([this] {
            if (reviewing_move()) verify_collection(true, true);
            else start_move();
        });
        basket->on_click.connect([this] {
            if (relocation) cancel_move();
            else if (collected->is_visible() && !resume_folder.empty())
                request(Action::Browse, std::exchange(resume_folder, {}));
            else show_collection(!collected->is_visible());
        });
        collect->on_click.connect([this] { collect_selection(); });
        earlier->on_click.connect([this] { move_document(-1); });
        later->on_click.connect([this] { move_document(1); });
        discard->on_click.connect([this] {
            if (relocation || checking_collection() || collected->selected() < 0) return;
            int index = collected->selected();
            collection.erase(collection.begin() + index);
            if (!unresolved()) status.clear();
            refresh_collection(std::min(index, int(collection.size()) - 1));
        });
        use_current->on_click.connect([this] {
            int index = collected->selected();
            if (reviewing_move()) return toggle_move(index);
            if (checking_collection() || index < 0 || !collection[index].issue.reason) return;
            if (!collection[index].issue.observed) {
                reselect_index = index;
                clear_choices();
                selection.reset();
                files->set_selected(-1);
                path->set_text({});
                show_collection(false);
                status = picker_text("Choose one replacement, or return to List to cancel.");
                update();
                return;
            }
            auto &doc = collection[index].document;
            if (!doc.approved.file.same_revision(collection[index].issue.observed->file)) doc.positions.clear();
            doc.approved = *collection[index].issue.observed;
            collection[index].issue = {};
            if (!unresolved()) status.clear();
            refresh_collection(index);
        });
        recheck->on_click.connect([this] { verify_collection(true); });
        collected->on_selected.connect([this](int) {
            update_collection_buttons();
            if (!collection.empty()) save_draft();
        });
        collected->on_activated.connect([this](int index) { toggle_move(index); });
        add_child(show_files);
        show_files->on_click.connect([this] { begin_reveal(); });
        add_child(cancel);
        add_child(preview_toggle);
        add_child(preview_existing);
        preview_existing->set_visible(false);
        preview_existing->on_click.connect([this] {
            if (save && replacement && (!busy || active == Action::Refresh)) show_save_preview(!save_preview_open);
        });
        add_child(preview_encoding);
        preview_encoding->set_visible(false);
        preview_encoding->on_click.connect([this] {
            if (preview.alternative != DocumentPreview::Encoding::Auto) sync_preview(false, true);
        });
        preview_toggle->on_toggled.connect([this](bool enabled) {
            if (enabled) sync_preview();
            else clear_preview();
            arrange(bounds());
            update();
        });
        add_child(edit_name);
        add_child(keep_both);
        edit_name->set_visible(false);
        keep_both->set_visible(false);
        edit_name->on_click.connect([this] {
            if (!save || !replacement) return;
            if (busy && active == Action::Save) invalidate_request();
            cancel_replacement();
            path->set_focus();
        });
        keep_both->on_click.connect([this] { confirm_save(SaveChoice::KeepBoth); });
        add_child(apply);
        apply->set_style(ButtonStyle::Primary);
        apply->on_click.connect([this]() {
            if (save && replacement) return confirm_save(SaveChoice::Replace);
            if (on_directory.is_empty()) return submit();
            if (busy || showing_recent || renaming || closing->phase != Phase::Browsing) return;
            auto folder = directory;
            auto identity = files->snapshot.folder;
            if (selection) {
                identity = selection->identity;
                folder = selection->location ? selection->location->path : join_path(directory, selection->entry.title);
            } else if (!path->text().empty() && path->text() != folder && path->text() != join_path(folder, "")) {
                return submit();
            }
            if (folder.empty() || !S_ISDIR(identity.type) || !identity.object.filesystem || identity.link.inode) {
                status = picker_text("Select a folder, not a file or link.");
                return update();
            }
            final_check = std::make_unique<PickerIO::Job>();
            final_check->action = Action::CheckDirectory;
            final_check->target = folder;
            final_check->parent = identity;
            deliver = [this, folder, version = identity.object] { on_directory(folder, version); };
            picker.close();
        });
        cancel->on_click.connect([this]() { picker.close(); });
        path->on_return_pressed.connect([this](const std::string &text) {
            if (relocation && !collected->is_visible() && !text.empty()) request(Action::Browse, text);
            else if (files->multiple_) collect_selection();
            else submit();
        });
        path->on_text_changed.connect([this](const std::string &text) {
            cancel_rename();
            cancel_replacement();
            clear_preview();
            ++revision;
            edited = true;
            clear_choices();
            selection.reset();
            conflict = false;
            if (save) {
                draft = text.substr(text.find_last_of('/') + 1);
                reset_destination();
            }
            files->set_selected(-1);
            if (!busy || active != Action::Initial) invalidate_request();
            if (filter_pending && !busy) project_current();
        });
        up->on_click.connect([this] { go_up(); });
        files->on_selected.connect([this](int index) {
            reveal_parent = files->snapshot.folder;
            cancel_rename();
            cancel_replacement();
            clear_preview();
            ++revision;
            invalidate_request();
            if (showing_recent) {
                auto row = files->choice(index);
                forget->set_enabled(true);
                review->set_text(row->location ? picker_text("Use current version") : picker_text("Locate document…"));
                review->set_enabled(row->changed || !row->location);
                if (history_review && row->location) {
                    review->set_text(history_review->move.rows[index].selected ? picker_text("Exclude") : picker_text("Include"));
                    review->set_enabled(true);
                }
                if (!files->can_mark(index)) {
                    clear_choices();
                    selection.reset();
                    files->marks_.clear();
                    focus = row;
                    path->set_text(row->recent->path);
                    status = row->changed ? picker_text("Changed · ") + row->preview : picker_text("Unavailable or replaced. Locate the document.");
                    sync_preview();
                    return;
                }
                search_info = row->preview;
            }
            if (files->multiple_) {
                remember_choices();
                sync_preview();
                if (!choices.empty() || files->can_mark(index)) return;
            }
            const auto &row = files->item_at(index);
            selection = files->row_at(index);
            conflict = false;
            // A selected document is identity-bound, never a typed Save name.
            path->set_text(selection->location ? selection->location->path :
                           join_path(directory, save && row.icon == ":folder" ? draft : row.title));
            if (save) reset_destination();
            sync_preview();
        });
        files->on_activated.connect([this](int index) {
            if (showing_recent && !files->can_mark(index)) return;
            if (!files->multiple_ && !selection) files->set_selected(index, true);
            if (files->multiple_) {
                const auto &row = files->row_at(index);
                if (S_ISDIR(row.identity.type)) {
                    selection = row;
                    request(Action::Browse, join_path(directory, row.entry.title), -1, true);
                } else if (!relocation && files->can_mark(index)) {
                    if (files->marks_.empty()) files->set_selected(index, true);
                    collect_selection();
                }
            } else submit();
        });
        add_child(set_review);
        add_child(append_review);
        append_review->cancel->on_click.connect([this] { dismiss_append(); });
        append_review->append->on_click.connect([this] { check_append(true); });
        add_child(exporter);
        add_child(copy_panel);
        copy_panel->back->on_click.connect([this] { dismiss_working_copy(); });
        copy_panel->browse->on_click.connect([this] {
            if (locator && locator->is_visible()) return;
            locator = std::make_shared<FilePicker>("Choose target folder", false, copy_panel->folder, &picker);
            std::weak_ptr<WorkingCopyPanel> weak = copy_panel;
            locator->choose_directory().connect([weak](const std::string &folder, file_version_t id) {
                if (auto panel = weak.lock(); panel && panel->is_visible() && !panel->cancel && !panel->recovery) {
                    panel->folder = folder;
                    panel->plan.parent = id;
                    panel->invalidate_preview();
                }
            });
            locator->show();
        });
        copy_panel->check->on_click.connect([this] {
            submit_working_copy(copy_panel->recovery ? PickerExportPlan::Review : PickerExportPlan::Preview);
        });
        copy_panel->name->on_return_pressed.connect([this](const std::string &) { submit_working_copy(PickerExportPlan::Preview); });
        copy_panel->open_copy->on_click.connect([this] { submit_working_copy(PickerExportPlan::Publish); });
        copy_panel->discard->on_click.connect([this] {
            if (std::exchange(copy_panel->confirming, true)) return submit_working_copy(PickerExportPlan::Discard);
            copy_panel->message = picker_text("Discard recovery? The destination will not be deleted.");
            copy_panel->controls();
        });
        export_list->on_click.connect([this] { begin_export(false); });
        export_set->on_click.connect([this] { begin_export(true); });
        import_list->on_click.connect([this] {
            if (!io || !sets_loaded || sets_busy || relocation || checking_collection()) return;
            reset_confirmation();
            auto source = path->text();
            if (source.empty() || source.front() != '/' || source == directory)
                source = join_path(directory, "documents.files0");
            set_review->organize(saved_sets, {}, source);
        });
        exporter->cancel->on_click.connect([this] { dismiss_export(); });
        exporter->check->on_click.connect([this] {
            submit_export(exporter->needs_review ? PickerExportPlan::Review : PickerExportPlan::Preview);
        });
        exporter->save->on_click.connect([this] {
            submit_export(exporter->preview ? PickerExportPlan::Publish : PickerExportPlan::Sync);
        });
        exporter->discard->on_click.connect([this] {
            if (!std::exchange(exporter->confirming, true)) {
                exporter->discard->set_text(picker_text("Confirm delete"));
                exporter->message = picker_text("Discard recovery? The destination will not be deleted.");
                exporter->update();
            } else submit_export(PickerExportPlan::Discard);
        });
        add_child(draft_review);
        draft_review->later->on_click.connect([this] { dismiss_draft(); });
        draft_review->next->on_click.connect([this] {
            auto after = draft_review->offer->lease->path;
            dismiss_draft();
            scan_drafts(std::move(after));
        });
        draft_review->discard->on_click.connect([this] {
            if (!std::exchange(draft_review->confirming, true)) {
                draft_review->discard->set_text(picker_text("Confirm delete"));
                return;
            }
            use_draft(false);
        });
        draft_review->recover->on_click.connect([this] { use_draft(true); });
        set_review->cancel->on_click.connect([this] { dismiss_set_review(); });
        set_review->accept->on_click.connect([this] {
            if (set_review->importing()) return set_review->repair_folder();
            resolve_set(set_review->organizing ? CollectionEdit::Move : CollectionEdit::Read);
        });
        set_review->copy->on_click.connect([this] {
            if (!set_review->organizing) return resolve_set(CollectionEdit::Create);
            if (set_review->previewed && set_review->importing()) {
                if (set_review->positions()) return resolve_set(CollectionEdit::Import);
                for (auto &row : set_review->edit.inputs)
                    if (row.set.empty()) row.included = false;
                return set_review->show_plan(set_review->list->selected());
            }
            int i = set_review->list->selected();
            if (i >= 0 && !set_review->previewed) set_review->name->set_text(set_review->names[i]);
        });
        set_review->merge->on_click.connect([this] {
            resolve_set(set_review->organizing ? CollectionEdit::Merge : CollectionEdit::Update);
        });
        set_review->remove->on_click.connect([this] {
            if (set_review->organizing) set_review->choose_sources(0);
            else resolve_set(CollectionEdit::Delete);
        });
        add_child(bookmark_review);
        add_child(rename_review);
        rename_review->on_dismissed.connect([this] { files->set_focus(); });
        add_child(clipboard);
        reveal->back->on_click.connect([this] { back_from_reveal(); });
        reveal->retry->on_click.connect([this] { retry_reveal(); });
        clipboard->cancel->on_click.connect([this] { dismiss_paste(); });
        clipboard->list->on_selected.connect([this](int) { update_paste_choice(); });
        clipboard->use->on_click.connect([this] {
            if (clipboard->copying) check_copy(true);
            else use_paste();
        });
        clipboard->list->on_activated.connect([this](int) {
            if (!clipboard->multiple) use_paste();
        });
        bookmark_review->on_dismissed.connect([this] {
            status.clear();
            places->set_focus();
            update();
        });
    }

    bool by_content() const { return !save && !showing_recent && content_search->is_checked(); }

    void sync_search_mode() {
        content_search->set_enabled(!showing_recent);
        match_case->set_enabled(by_content());
        search->set_placeholder(by_content() ? picker_text("Find text (Ctrl+F)") : picker_text("Search files (Ctrl+F)"));
    }

    void recent_controls(bool visible) {
        if (!visible) history_review.reset();
        repair_history->set_visible(visible);
        history_controls();
        sync_search_mode();
        for (auto &control : {forget, clear_recent, review}) control->set_visible(visible);
        remember->set_visible(visible);
        order->set_visible(!visible);
        direction->set_visible(!visible);
        folder_name->set_visible(!visible);
        create->set_visible(!visible);
        rename_button->set_visible(!visible);
        recursive->set_enabled(!visible);
        path->set_enabled(!visible);
        recent->set_text(visible ? picker_text("Return to folder") : picker_text("Recent documents"));
    }

    void history_controls() {
        bool active = history_review.has_value();
        confirm_prune = false;
        repair_history->set_text(active ? picker_text("Back to history") : picker_text("Repair…"));
        search->set_visible(!active);
        for (auto &control : {recursive, match_case, content_search}) control->set_visible(!active);
        history_base->set_visible(active);
        for (auto &control : {choose_base, apply_history, prune_history}) control->set_visible(active);
        if (!active) return;
        const auto &plan = *history_review;
        size_t selected = 0, stale = 0;
        for (size_t i = 0; i < plan.originals.size(); ++i) {
            if (plan.unresolved(i)) ++stale;
            else if (plan.move.rows[i].selected) ++selected;
        }
        choose_base->set_enabled(!plan.originals.empty());
        apply_history->set_text(picker_text("Apply ") + std::to_string(selected));
        apply_history->set_enabled(selected != 0 && history_base->text() == plan.move.source);
        prune_history->set_text(picker_text("Remove stale ") + std::to_string(stale));
        prune_history->set_enabled(stale != 0);
    }

    void create_locator(const std::string &prefix, const std::string &target,
                        const std::string &start, std::vector<Filter> options = {}) {
        // Keep the operation key independent of language. Only the prefix
        // belongs to the catalogue; the rest is an opaque path.
        locator = std::make_shared<FilePicker>(prefix + target, false, start, &picker, std::move(options));
        locator->content_->locator_prefix = prefix.size();
        locator->set_title(picker_message(prefix) + target);
    }

    void choose_history_base() {
        if (!history_review || busy || (locator && locator->is_visible())) return;
        auto source = history_base->text();
        while (source.size() > 1 && source.back() == '/') source.pop_back();
        if (!CollectionRelocation::safe(source)) {
            status = picker_text("Enter the absolute original folder.");
            return update();
        }
        create_locator("New location of ", source, directory);
        std::weak_ptr<Content> owner = std::static_pointer_cast<Content>(shared_from_this());
        locator->choose_directory().connect([owner, source, epoch = displayed_epoch](const std::string &path, file_version_t id) {
            auto self = owner.lock();
            if (!self || !self->io || !self->history_review || self->busy || self->displayed_epoch != epoch) return;
            auto job = std::make_unique<PickerIO::Job>();
            auto &move = job->history_review.emplace().move;
            move.source = source;
            move.destination = path;
            move.folder = {id, {}, S_IFDIR};
            self->project_recent(std::move(job));
        });
        locator->show();
    }

    void publish_history(bool remove) {
        if (!history_review || busy || !showing_recent) return;
        if (remove && !confirm_prune) {
            confirm_prune = true;
            prune_history->set_text(picker_text("Confirm removal"));
            status = picker_text("Remove all shown entries without a verified destination?");
            return update();
        }
        RecentEdit edit{remove ? RecentEdit::Remove : RecentEdit::Add, {}};
        edit.batch = std::make_shared<RecentRelocation>(std::move(*history_review));
        history_review.reset();
        edit_recent(std::move(edit));
    }

    void show_recent(bool visible) {
        if (!io || !files->snapshot.rows || (busy && active == Action::Create)) return;
        cancel_rename();
        if (collected->is_visible()) show_collection(false);
        if (visible) remember_position();
        showing_recent = visible;
        if (!visible) reset_recent();
        recent_controls(visible);
        search->set_text({});
        query.clear();
        project_current();
    }

    void locate_document(const std::shared_ptr<const RecentDocument> &source) {
        if (locator && locator->is_visible()) return;
        create_locator("Locate document · ", source->path, directory, filters);
        auto &child = *locator->content_;
        child.repair_owner = std::static_pointer_cast<Content>(shared_from_this());
        child.repair_source = source;
        child.repair_epoch = displayed_epoch;
        child.apply->set_text(picker_text("Locate"));
        child.recent->set_text(picker_text("Replace history entry"));
        locator->show();
    }

    void finish_repair(const CollectedDocument &doc, bool confirmed) {
        auto candidate = RecentDocument::capture(doc.path, doc.approved.file, doc.approved.parent);
        if (!candidate.recordable()) {
            status = picker_text("Choose a versioned file and folder.");
            update();
            return;
        }
        if (!confirmed && !repair_source->same_file(candidate)) {
            replacement = doc;
            selection.reset();
            files->set_selected(-1);
            path->set_text(doc.path);
            apply->set_enabled(false);
            recent->set_enabled(true);
            status = picker_text("Different file. Use Replace history entry to confirm.");
            sync_preview();
            update();
            return;
        }
        auto owner = repair_owner.lock();
        if (owner && owner->io && owner->showing_recent && !owner->busy && owner->focus &&
            owner->focus->recent == repair_source && owner->displayed_epoch == repair_epoch) {
            RecentEdit edit{RecentEdit::Add, {candidate}, repair_epoch};
            edit.original = repair_source;
            edit.confirmed = confirmed;
            owner->io->edit_recent(std::move(edit));
            owner->search->set_text({});
            owner->query.clear();
            owner->history_review.reset();
            auto job = std::make_unique<PickerIO::Job>();
            job->repaired = std::move(candidate);
            owner->project_recent(std::move(job));
        }
        picker.close();
    }

    void edit_recent(RecentEdit edit) {
        if (!io || !showing_recent || busy) return;
        edit.epoch = displayed_epoch;
        auto job = std::make_unique<PickerIO::Job>();
        job->submitted_history = edit.batch;
        job->pruning = edit.kind == RecentEdit::Remove;
        io->edit_recent(std::move(edit));
        project_recent(std::move(job));
    }

    void reset_recent() {
        retry.reset();
        busy = searching = filter_pending = conflict = false;
        pending_cursor = -1;
        pending_parent.clear();
        pending_view.reset();
        selection.reset();
        clear_choices();
        files->snapshot.results.clear();
        files->snapshot.visible.clear();
        files->set_selected(-1);
        files->first_ = 0;
        path->set_text(showing_recent ? "" : join_path(directory, draft));
        status.clear();
        search_info.clear();
        for (auto &button : {forget, clear_recent, review}) button->set_enabled(false);
        remember->set_enabled(false);
        update_buttons();
    }

    void clear_choices() {
        choices.clear();
        focus.reset();
        anchor.reset();
    }

    bool checking_collection() const {
        return busy && (active == Action::Collect || active == Action::VerifyCollection);
    }

    bool unresolved() const {
        return std::any_of(collection.begin(), collection.end(), [](const auto &entry) {
            return entry.issue.reason != nullptr;
        });
    }

    void reset_confirmation() {
        if (!confirm_set) return;
        confirm_set.reset();
        load_set->set_text(picker_text("Load"));
        update_set->set_text(picker_text("Update"));
        delete_set->set_text(picker_text("Delete"));
        status.clear();
    }

    bool confirmed(SetAction action, const std::string &message) {
        bool ready = confirm_set == action;
        reset_confirmation();
        if (!ready) {
            confirm_set = action;
            auto &button = action == SetAction::Load ? load_set : action == SetAction::Delete ? delete_set : update_set;
            button->set_text(picker_text("Confirm"));
            button->set_focus();
            status = message;
            update();
        }
        return ready;
    }

    bool reviewing_move() const { return relocation && !relocation->rows.empty(); }

    void start_move() {
        if (!io || sets_busy || checking_collection() || !unresolved()) return;
        std::string base;
        for (const auto &entry : collection) {
            const auto &name = entry.document.path;
            if (!entry.issue.reason || name == "/" || !CollectionRelocation::safe(name)) continue;
            if (base.empty()) base = parent_dir(name);
            while (!CollectionRelocation::below(name, base)) base = parent_dir(base);
        }
        if (base.empty()) return;
        if (showing_recent) show_recent(false);
        clear_choices();
        selection.reset();
        files->set_selected(-1);
        path->set_text(directory);
        old_base->set_text(base);
        relocation.emplace();
        show_collection(false, true);
        status = picker_text("Old base below. Browse to the new folder.");
    }

    void scan_move() {
        if (!io || (busy && active != Action::Refresh)) return;
        auto &move = *relocation;
        if (!choices.empty() || (selection && !S_ISDIR(selection->identity.type))) {
            status = picker_text("Select a folder, not a document.");
            update();
            return;
        }
        if (!selection && !path->text().empty() && path->text() != directory &&
            path->text() != join_path(directory, "")) {
            status = picker_text("Press Enter to browse to the typed folder first.");
            update();
            return;
        }
        move.source = old_base->text();
        while (move.source.size() > 1 && move.source.back() == '/') move.source.pop_back();
        move.destination = directory;
        move.folder = files->snapshot.folder;
        if (selection && S_ISDIR(selection->identity.type)) {
            move.destination = selection->location ? selection->location->path : join_path(directory, selection->entry.title);
            move.folder = selection->identity;
        }
        if (!CollectionRelocation::safe(move.source) || move.source == move.destination ||
            !CollectionRelocation::safe(move.destination) || move.folder.link.inode || showing_recent) {
            status = picker_text("Choose distinct, absolute folders without links.");
            update();
            return;
        }
        show_collection(true);
        verify_collection(true, true);
    }

    void cancel_move() {
        if (checking_collection()) invalidate_request();
        relocation.reset();
        status.clear();
        show_collection(true);
        refresh_collection(collected->selected());
    }

    void toggle_move(int index) {
        if (!reviewing_move() || checking_collection() || index < 0) return;
        auto &row = relocation->rows[index];
        if (!row.version) return;
        row.selected = !row.selected;
        refresh_collection(index);
    }

    void scan_drafts(std::string after = {}) {
        if (!io || !files->multiple_ || !collection.empty() || draft_active) return;
        draft_review->offer.reset();
        recover_draft->set_visible(false);
        auto job = std::make_unique<PickerDraft>();
        job->scan = true;
        job->after = std::move(after);
        io->queue_draft(std::move(job));
    }

    void dismiss_draft() {
        if (!draft_review->is_visible()) return;
        picker.set_focus_scope(nullptr);
        picker.set_focused_widget(nullptr);
        draft_review->set_visible(false);
        files->set_focus();
        update();
    }

    void use_draft(bool restore) {
        if (!io || !collection.empty() || !draft_review->offer || (busy && active != Action::Refresh)) return;
        dismiss_draft();
        auto offer = std::move(draft_review->offer);
        adopting = std::move(offer->lease);
        draft_active = true;
        recover_draft->set_visible(false);
        if (!restore) {
            save_draft();
            return;
        }
        auto it = std::find(filter_ids.begin(), filter_ids.end(), offer->filter);
        if (it != filter_ids.end()) {
            if (!filters.empty()) types->set_selected(int(it - filter_ids.begin()));
            active_filter = *it;
        }
        resume_folder = offer->folder;
        restored_name.clear();
        restored_base.clear();
        clear_choices();
        selection.reset();
        files->set_selected(-1);
        path->set_text({});
        int focus = 0;
        for (size_t i = 0; i < offer->documents.size(); ++i) {
            if (!draft_review->included[i]) continue;
            if (i <= offer->focus) focus = int(collection.size());
            collection.push_back({std::move(offer->documents[i]), {picker_text("Not checked"), {}}});
        }
        refresh_collection(focus);
        show_collection(true);
        verify_collection(true);
    }

    void save_draft() {
        if (!io || closing->phase != Phase::Browsing || (!draft_active && collection.empty())) return;
        draft_active = true;
        draft_review->offer.reset();
        recover_draft->set_visible(false);
        auto job = std::make_unique<PickerDraft>();
        job->lease = std::move(adopting);
        job->filter = active_filter;
        job->folder = !resume_folder.empty() ? resume_folder : directory.empty() ? "/" : directory;
        int index = collected->selected();
        if (index >= 0 && size_t(index) < collection.size()) job->focus = index;
        for (const auto &entry : collection) {
            job->documents.push_back(entry.document);
            job->pending.push_back(entry.issue.reason != nullptr);
        }
        io->queue_draft(std::move(job));
    }

    void restore_set(bool append = false) {
        int index = set_list->selected();
        if (!io || relocation || !sets_loaded || sets_busy || index < 0 || !collected->is_visible() ||
            append_review->is_visible() || (busy && active != Action::Refresh)) return;
        const auto &name = set_list->item_at(index).title;
        if (append) {
            if (filter_pending || !saved_sets.version.filesystem || !files->multiple_) return;
            reset_confirmation();
            auto &panel = *append_review;
            panel.name = name;
            panel.filter = types->selected();
            panel.prefix = collection.size();
            for (const auto &entry : collection) panel.documents.push_back(entry.document);
            const auto &source = saved_sets.sets.at(name);
            panel.documents.insert(panel.documents.end(), source.begin(), source.end());
            panel.set_visible(true);
            picker.set_focus_scope(&panel);
            check_append(false);
            return;
        }
        if (!collection.empty() && !confirmed(SetAction::Load, picker_text("Replace current list with ") + name + "?")) return;
        reset_confirmation();
        restored_name = name;
        resume_folder.clear();
        restored_base = saved_sets.sets.at(name);
        collection.clear();
        for (const auto &doc : saved_sets.sets.at(name))
            collection.push_back({doc, {picker_text("Not checked"), {}}});
        clear_choices();
        selection.reset();
        files->set_selected(-1);
        path->set_text({});
        refresh_collection(0);
        verify_collection(true);
    }

    void check_append(bool commit) {
        auto &panel = *append_review;
        if (!io || !panel.is_visible() || panel.waiting || (busy && active != Action::Refresh) ||
            (commit && (!panel.count || !panel.append->is_enabled() || panel.proposed.size() > collection_limit))) return;
        panel.checking(commit);
        auto job = std::make_unique<PickerIO::Job>();
        job->append_catalogue = saved_sets.version;
        job->filter_from = panel.prefix;
        job->documents = panel.documents;
        job->review_only = true;
        retry.reset();
        submit_verification(std::move(job));
    }

    void dismiss_append() {
        auto &panel = *append_review;
        if (!panel.is_visible()) return;
        if (panel.waiting) invalidate_request();
        panel.waiting = false;
        picker.set_focus_scope(nullptr);
        picker.set_focused_widget(nullptr);
        panel.set_visible(false);
        panel.documents.clear();
        panel.proposed.clear();
        panel.issues.clear();
        panel.included.clear();
        panel.list->set_entries({});
        set_list->set_focus();
        update_collection_buttons();
        update();
    }

    void receive_append(PickerIO::Job &job) {
        auto &panel = *append_review;
        if (!panel.is_visible() || !panel.waiting) return;
        busy = false;
        if (job.error || !files->multiple_ || !collected->is_visible() || panel.filter != types->selected() ||
            io->account != getuid() || io->account != geteuid() || !picker_revision(*job.append_catalogue, saved_sets.version) ||
            collection.size() != panel.prefix || !std::equal(collection.begin(), collection.end(), panel.documents.begin(),
                [](const auto &entry, const auto &doc) { return CollectionEdit::same(entry.document, doc); })) {
            dismiss_append();
            status = job.error == EAGAIN ? picker_text("Sets changed. Reload sets.") : picker_text("Cannot append. Check the list and retry.");
            update();
            return;
        }
        bool folders_changed = false;
        for (size_t i = 0; i < panel.documents.size(); ++i) {
            auto &parent = panel.documents[i].approved.parent;
            const auto &now = job.documents[i].approved.parent;
            if (i < panel.prefix || panel.included[i]) folders_changed |= !parent.same_revision(now);
            parent = now;
        }
        if (!panel.receive(std::move(job.issues), folders_changed)) return;
        auto added = std::move(panel.proposed);
        for (size_t i = 0; i < panel.prefix; ++i) {
            collection[i].issue = panel.issues[i];
            collection[i].document.positions = std::move(added[i].positions);
        }
        added.erase(added.begin(), added.begin() + panel.prefix);
        dismiss_append();
        if (!added.empty()) append_documents(added);
        else refresh_collection(collected->selected());
        status = unresolved() ? picker_text("Review marked documents before opening.") : picker_text("Working list updated.");
        collected->set_focus();
        update();
    }

    // Partial repairs may preserve unresolved approvals from the loaded set,
    // never introduce unchecked entries or silently rebase after a reload.
    bool can_update(const std::string &name) const {
        if (name != restored_name) return !unresolved();
        if (!unresolved()) return true;
        const auto &original = restored_base;
        if (original.size() != collection.size()) return false;
        bool repaired = false;
        for (size_t i = 0; i < original.size(); ++i) {
            auto &doc = collection[i].document;
            if (original[i].path == doc.path && original[i].approved.same_parent(doc.approved) &&
                original[i].approved.file.same_revision(doc.approved.file)) continue;
            if (collection[i].issue.reason) return false;
            repaired = true;
        }
        return repaired;
    }

    void edit_sets(CollectionEdit::Operation op) {
        if (!io || relocation || sets_busy || set_review->is_visible() || !files->multiple_) return;
        auto edit = std::make_unique<CollectionEdit>();
        edit->operation = op;
        if (op != CollectionEdit::Read) {
            if (!sets_loaded || checking_collection()) return;
            if (op == CollectionEdit::Create) {
                edit->name = ProfileIO::trim(set_name->text());
                if (!PickerCollections::valid_text(edit->name, 64)) {
                    status = picker_text("Enter a set name (1–64 UTF-8 bytes).");
                    set_name->set_focus();
                    update();
                    return;
                }
                if (saved_sets.sets.count(edit->name)) {
                    status = picker_text("Name already used. Select the set to update it.");
                    update();
                    return;
                }
            } else {
                if (set_list->selected() < 0) return;
                edit->name = set_list->item_at(set_list->selected()).title;
                bool deleting = op == CollectionEdit::Delete;
                edit->base = edit->name == restored_name ? restored_base : saved_sets.sets.at(edit->name);
                if (!deleting && !can_update(edit->name)) return;
                if (!confirmed(deleting ? SetAction::Delete : SetAction::Update,
                               (deleting ? picker_text("Delete set ") : picker_text("Overwrite set ")) + edit->name + "?")) return;
            }
            if (op != CollectionEdit::Delete) {
                if (collection.empty() || (op == CollectionEdit::Create && unresolved())) return;
                for (const auto &entry : collection) {
                    edit->documents.push_back(entry.document);
                    if (entry.issue.reason) edit->unresolved.insert(entry.document.path);
                }
            }
        }
        submit_set(std::move(edit));
    }

    void submit_set(std::unique_ptr<CollectionEdit> edit) {
        reset_confirmation();
        sets_busy = true;
        status = edit->exporting() ? picker_text("Exporting positions…") :
                 edit->preview || edit->working() ? picker_text("Checking documents…") : edit->operation == CollectionEdit::Read || edit->accept_disk ?
                 picker_text("Reading document sets…") : picker_text("Saving document sets…");
        if (set_review->is_visible()) {
            set_review->set_waiting(true);
            if (edit->operation == CollectionEdit::Import && edit->preview) {
                auto type = size_t(types->selected());
                if (!edit->import.report && type < filters.size()) edit->import.filter = filters[type];
                import_stop = edit->import.stop = std::make_shared<std::atomic<bool>>(false);
                set_review->cancel->set_enabled(true);
                set_review->cancel->set_focus();
            }
            set_review->message = status;
            set_review->update();
        }
        io->edit_sets(std::move(edit));
        update_collection_buttons();
        update();
    }

    void submit_working_copy(PickerExportPlan::Request request) {
        using Plan = PickerExportPlan;
        auto &panel = *copy_panel;
        if (!io || panel.cancel || !panel.is_visible() || (request == Plan::Publish && !panel.ready)) return;
        if (request == Plan::Preview) {
            auto leaf = panel.name->text();
            if (panel.recovery || !PickerCollections::valid_text(leaf, 127) || leaf.find('/') != leaf.npos ||
                leaf == "." || leaf == "..") {
                panel.message = picker_text("Choose a new filename without slashes.");
                return panel.update();
            }
            panel.plan.target = join_path(panel.folder, leaf);
        }
        auto job = std::make_unique<PickerIO::Job>();
        job->action = active = Action::WorkingCopy;
        job->working_copy = panel.plan;
        job->working_copy->request = request;
        job->documents.push_back(panel.source);
        job->thumbnail_box = {width() - ui_px(32), height() - ui_px(380)};
        job->copy_cancel = panel.cancel = std::make_shared<std::atomic<bool>>(false);
        panel.confirming = false;
        panel.message = picker_text(request == Plan::Publish ? "Creating working copy…" : "Checking documents and destination…");
        panel.controls();
        panel.back->set_focus();
        busy = true;
        io->request(std::move(job));
    }

    void dismiss_working_copy() {
        if (copy_panel->cancel) {
            copy_panel->cancel->store(true);
            return;
        }
        if (locator && locator->is_visible()) { locator->close(); return; }
        picker.set_focus_scope(nullptr);
        picker.set_focused_widget(nullptr);
        copy_panel->set_visible(false);
        copy_panel->image.reset();
        files->set_focus();
        dirty = true;
        update();
    }

    void receive_working_copy(PickerIO::Job &job) {
        using Plan = PickerExportPlan;
        auto &panel = *copy_panel;
        auto &p = *job.working_copy;
        busy = false;
        bool cancelled = panel.cancel->load();
        panel.cancel.reset();
        pending_copy = job.pending_copy;
        working_copy->set_text(picker_text(pending_copy ? "Recover copy…" : "Working copy…"));
        if (!job.error && p.published) {
            dismiss_working_copy();
            return accept(job);
        }
        if (cancelled || (!job.error && p.request == Plan::Discard)) {
            dismiss_working_copy();
            status = picker_text(pending_copy ? "Recover copy…" : "Cancelled");
            return update();
        }
        panel.ready = false;
        panel.recovery = pending_copy;
        if (job.error) {
            auto parent = panel.plan.parent;
            panel.plan = {};
            panel.plan.parent = parent;
            panel.message = p.published ? picker_text("Published, but directory sync or verification failed. Check the destination.") :
                job.error == EEXIST ? picker_text("Name taken. Choose another name.") :
                job.error == ENOSPC ? p.capacity.space_error() :
                job.error == EAGAIN ? picker_text("Source or folder changed. Select again.") :
                job.error == EINVAL ? picker_text("Choose a versioned folder and file without symbolic links.") : picker_error(job.error);
            if (pending_copy) panel.message += std::string(" ") + picker_text("Recover copy…");
        } else if (p.request == Plan::Review) {
            panel.source = job.documents.front();
            panel.folder = parent_dir(p.target);
            panel.name->set_text(p.target.substr(p.target.rfind('/') + 1));
            panel.image.reset();
            panel.plan = p;
            panel.ready = !p.conflict;
            panel.message = picker_text(p.conflict ? "Incomplete copy or conflict. Check the stage before discarding." :
                p.phase == Plan::Installed ? "Copy published. Sync and open it without rewriting." :
                "Copy staged. Verify the source and publish it?");
        } else {
            panel.plan = p;
            panel.image = std::move(job.preview.thumbnail);
            panel.ready = true;
            PickerDestination dest;
            static_cast<PickerCapacity &>(dest) = p.capacity;
            panel.message = dest.message();
        }
        panel.controls();
        if (panel.name->is_enabled()) panel.name->set_focus();
        else panel.check->set_focus();
    }

    void begin_export(bool saved, CollectionEdit *positions = nullptr) {
        if (!io || sets_busy || relocation || exporter->is_visible()) return;
        if (!positions && (filter_pending || (busy && active != Action::Refresh) ||
            (!collected->is_visible() && !pending_export))) return;
        auto &panel = *exporter;
        panel.documents.clear();
        panel.source = {};
        panel.catalogue = {};
        panel.recovery.reset();
        panel.needs_review = pending_export;
        if (pending_export) {
            panel.title = picker_text("Recover export…");
        } else if (positions) {
            panel.title = picker_text("Export positions");
            panel.documents = std::move(positions->documents);
            panel.source = std::move(positions->import);
        } else if (saved) {
            int index = set_list->selected();
            if (!sets_loaded || index < 0 || !saved_sets.version.filesystem) return;
            const auto &name = set_list->item_at(index).title;
            panel.documents = saved_sets.sets.at(name);
            panel.catalogue = saved_sets.version;
            panel.title = picker_text("Export saved set: ") + name;
        } else {
            if (collection.empty()) return;
            for (const auto &entry : collection) panel.documents.push_back(entry.document);
            panel.title = picker_text("Export current list");
        }
        if (!positions && std::any_of(panel.documents.begin(), panel.documents.end(),
                [](const auto &doc) { return !doc.positions.empty(); })) {
            PickerExportPlan plan;
            plan.collect_hits(panel.documents);
            panel.source = std::move(plan.source);
            panel.source.report = std::all_of(panel.documents.begin(), panel.documents.end(),
                [](const auto &doc) { return !doc.positions.empty(); });
        }
        panel.hits_only->set_checked(panel.source.report);
        panel.portable->set_checked(false);
        panel.base->set_text(panel.source.to.empty() ? panel.source.base : panel.source.to);
        panel.target->set_text(pending_export ? std::string{} : positions ? positions->output :
                               join_path(directory, panel.source.report ? "selected.positions0" : "documents.files0"));
        panel.skip->set_checked(false);
        panel.reset();
        panel.set_visible(true);
        picker.set_focus_scope(&panel);
        submit_export(pending_export ? PickerExportPlan::Review : PickerExportPlan::Preview);
    }

    void submit_export(PickerExportPlan::Request request) {
        auto &panel = *exporter;
        bool write = request == PickerExportPlan::Publish;
        if (!io || !panel.is_visible() || panel.waiting || (write && !panel.preview)) return;
        if ((request == PickerExportPlan::Discard || request == PickerExportPlan::Sync) && !panel.recovery) return;
        auto job = std::make_unique<PickerIO::Job>();
        job->action = Action::VerifyCollection;
        job->review_only = true;
        job->documents = panel.documents;
        auto &plan = job->export_plan.emplace();
        if (write) {
            plan = std::move(*panel.preview);
            panel.preview.reset();
            plan.writing = true;
        } else {
            if (panel.recovery) plan.ticket = panel.recovery->ticket;
            else if (panel.source.report) {
                plan.source = panel.source;
                plan.portable = panel.portable->is_checked();
            }
            plan.catalogue = panel.catalogue;
            plan.target = panel.target->text();
            plan.base = panel.base->text();
            plan.skip = panel.skip->is_checked();
        }
        plan.request = request;
        panel.message = write ? picker_text("Checking and publishing list…") : picker_text("Checking documents and destination…");
        panel.set_waiting(true);
        if (searching || (busy && active == Action::Refresh)) dirty = true;
        searching = false;
        busy = true;
        active = Action::VerifyCollection;
        io->request(std::move(job));
    }

    void dismiss_export() {
        if (!exporter->is_visible() || exporter->waiting) return;
        picker.set_focus_scope(nullptr);
        picker.set_focused_widget(nullptr);
        exporter->set_visible(false);
        exporter->documents.clear();
        exporter->source = {};
        exporter->reset();
        if (set_review->is_visible()) {
            picker.set_focus_scope(set_review.get());
            set_review->list->set_focus();
        } else if (!collected->is_visible()) files->set_focus();
        else if (exporter->catalogue.filesystem) set_list->set_focus();
        else collected->set_focus();
        update();
    }

    void dismiss_set_review() {
        if (import_stop) {
            import_stop->store(true);
            set_review->cancel->set_enabled(false);
            return;
        }
        if (sets_busy || !set_review->is_visible()) return;
        picker.set_focus_scope(nullptr);
        picker.set_focused_widget(nullptr);
        set_review->set_visible(false);
        set_review->edit = {};
        set_review->rows.clear();
        set_review->names.clear();
        status = picker_text("Working list kept.");
        if (collected->is_visible()) collected->set_focus();
        else files->set_focus();
        update();
    }

    void resolve_set(CollectionEdit::Operation op) {
        auto &panel = *set_review;
        if (!io || sets_busy || !panel.is_visible()) return;
        if (panel.organizing) {
            if (!sets_loaded) return;
            if (auto request = panel.request(op)) {
                if (request->working() && request->preview)
                    for (const auto &entry : collection) request->working_base.push_back(entry.document);
                submit_set(std::move(request));
            }
            return;
        }
        auto edit = std::make_unique<CollectionEdit>();
        edit->name = panel.edit.name;
        edit->operation = op;
        if (op == CollectionEdit::Read) {
            // Accept only the version actually shown. Keep the local proposal
            // available if another writer changed the set during review.
            edit->operation = panel.edit.operation;
            edit->documents = panel.edit.documents;
            edit->base = panel.edit.disk;
            edit->accept_disk = true;
        } else if (op == CollectionEdit::Create) {
            edit->name = ProfileIO::trim(panel.name->text());
            if (!PickerCollections::valid_text(edit->name, 64) || edit->name == panel.edit.name) {
                panel.message = picker_text("Enter a different name (1–64 UTF-8 bytes).");
                panel.name->set_focus();
                panel.update();
                return;
            }
            edit->copy = true;
            edit->documents = panel.edit.documents;
        } else {
            edit->base = panel.edit.disk;
            if (op == CollectionEdit::Update) {
                for (const auto &row : panel.rows) if (row.included) {
                    auto include = [&](const CollectedDocument &doc) {
                        edit->dependencies.push_back(doc);
                        if (CollectionEdit::combine(edit->documents, doc, panel.message)) return true;
                        panel.update();
                        return false;
                    };
                    if (row.local >= 0 && panel.edit.local_valid[row.local] && !include(panel.edit.documents[row.local])) return;
                    if (row.disk >= 0 && panel.edit.disk_valid[row.disk] && !include(panel.edit.disk[row.disk])) return;
                }
                if (edit->documents.empty() || edit->documents.size() > collection_limit) return;
                if (edit->base.empty()) edit->operation = CollectionEdit::Create;
            }
        }
        submit_set(std::move(edit));
    }

    void receive_sets(CollectionEdit &edit) {
        sets_busy = false;
        bool cancelled = import_stop && import_stop->load();
        import_stop.reset();
        edit.import.stop.reset();
        if (set_review->is_visible()) set_review->set_waiting(false);
        if (cancelled) {
            dismiss_set_review();
            update_collection_buttons();
            return;
        }
        if (!files->multiple_ || !io || io->account != geteuid() || io->account != getuid()) return;
        if (edit.preview && edit.state == ProfileSave::Saved) {
            if (set_review->is_visible() && set_review->organizing) {
                set_review->edit = std::move(edit);
                auto &plan = set_review->edit;
                int focus = set_review->importing() && plan.result.sets.count(plan.name) ?
                            int(plan.result.sets.at(plan.name).size()) : 0;
                set_review->show_plan(focus);
                set_review->list->set_focus();
            }
            return;
        }
        if (edit.review && closing->phase == Phase::Browsing) {
            set_review->present(std::move(edit));
            update_collection_buttons();
            return;
        }
        bool installed = edit.state == ProfileSave::Saved || edit.state == ProfileSave::PublishedUnsynced;
        if (installed && edit.exporting()) {
            begin_export(false, &edit);
            update_collection_buttons();
            return;
        }
        if (installed && edit.working()) {
            auto &added = edit.documents;
            if (edit.working_base.size() != collection.size() || !std::equal(collection.begin(), collection.end(),
                    edit.working_base.begin(), [](const auto &entry, const auto &doc) {
                        return CollectionEdit::same(entry.document, doc);
                    })) {
                set_review->message = picker_text("List changed. Go back and preview again.");
                set_review->update();
                update_collection_buttons();
                return;
            }
            size_t focus = collection.size();
            for (size_t i = 0; i < collection.size(); ++i) {
                if (collection[i].document.positions != added[i].positions) focus = std::min(focus, i);
                collection[i].document.positions = std::move(added[i].positions);
            }
            added.erase(added.begin(), added.begin() + collection.size());
            dismiss_set_review();
            if (!added.empty()) append_documents(added);
            else refresh_collection(int(focus));
            collected->set_focus();
            return;
        }
        if (installed) {
            dismiss_set_review();
            std::string focus = edit.name;
            if ((edit.operation == CollectionEdit::Read || edit.accept_disk) && set_list->selected() >= 0)
                focus = set_list->item_at(set_list->selected()).title;
            saved_sets = std::move(edit.result);
            if (!edit.accept_disk && (edit.operation == CollectionEdit::Update || edit.operation == CollectionEdit::Create)) {
                restored_name = edit.name;
                restored_base = saved_sets.sets.at(edit.name);
            } else if ((edit.accept_disk || edit.operation == CollectionEdit::Delete) && restored_name == edit.name) {
                restored_name.clear();
                restored_base.clear();
            }
            sets_loaded = true;
            std::vector<ListEntry> rows;
            int selected = -1;
            for (const auto &[name, docs] : saved_sets.sets) {
                if (name == focus) selected = int(rows.size());
                rows.push_back({name, std::to_string(docs.size()) + picker_text(" documents"), ":folder"});
            }
            set_list->set_entries(std::move(rows));
            set_list->set_selected(selected);
            if (edit.operation == CollectionEdit::Create && !edit.copy && !edit.accept_disk) set_name->set_text({});
            if (edit.state == ProfileSave::PublishedUnsynced) status = picker_text("Sets saved. Disk sync will retry on close.");
            else if (edit.transfer()) status = picker_text("Saved. Load the selected set to open it.");
            else if (edit.accept_disk) status = picker_text("Disk version accepted. Working list kept.");
            else if (edit.operation != CollectionEdit::Read) status = picker_text("Document sets saved.");
            else if (!unresolved()) status = saved_sets.sets.empty() ? picker_text("No saved sets yet.") : picker_text("Choose Load or Append.");
            else status = picker_text("Review or remove the marked documents.");
        } else {
            if (edit.state == ProfileSave::Conflict) status = picker_text("Sets changed elsewhere. Reload sets.");
            else if (edit.state == ProfileSave::Indeterminate) status = picker_text("Set recovery pending. Reload sets to retry.");
            else status = edit.error.empty() ? picker_text("Cannot read document sets. Reload sets.") : edit.error;
            if (edit.operation == CollectionEdit::Read || edit.state != ProfileSave::Failed) sets_loaded = false;
            if (set_review->is_visible()) {
                if (!sets_loaded && set_review->organizing) {
                    set_review->set_waiting(true);
                    set_review->cancel->set_enabled(true);
                    set_review->cancel->set_focus();
                    status = picker_text("Catalogue revision changed or pending. Cancel and reload sets.");
                } else if (auto *focus = picker.focused_widget(); !focus || !focus->is_visible() || !focus->is_enabled()) {
                    set_review->list->set_focus();
                }
                set_review->message = status;
                set_review->update();
            }
        }
        update_collection_buttons();
        update();
    }

    void show_collection(bool visible, bool choosing_base = false) {
        if (!visible) dismiss_append();
        cancel_rename();
        bool multiple = files->multiple_;
        visible = visible && multiple;
        if (relocation && !visible && !choosing_base) {
            if (checking_collection()) invalidate_request();
            relocation.reset();
            refresh_collection(collected->selected());
        }
        old_base->set_visible(relocation && !visible);
        relocate->set_visible(visible);
        if (visible || !multiple) reselect_index = -1;
        collect->set_text(relocation ? picker_text("Use folder") : reselect_index < 0 ? picker_text("Add to list") :
                          picker_text("Replace #") + std::to_string(reselect_index + 1));
        reset_confirmation();
        if (visible) clear_preview();
        places->set_visible(!visible);
        preview_toggle->set_visible(!visible);
        set_list->set_visible(visible);
        set_name->set_visible(visible);
        for (const auto &button : {reload_sets, organize_sets, load_set, append_set, save_set, update_set, delete_set, export_set, export_list, import_list, copy_list, copy_marked})
            button->set_visible(visible);
        if (visible && !relocation && (!sets_loaded || (!collected->is_visible() && restored_name.empty())))
            edit_sets(CollectionEdit::Read);
        files->set_visible(!visible);
        collected->set_visible(visible);
        basket->set_visible(multiple);
        collect->set_visible(multiple && !visible);
        for (const auto &button : {earlier, later, discard, use_current, recheck}) button->set_visible(visible);
        update_collection_buttons();
        arrange(bounds());
        if (visible && collection.empty()) set_list->set_focus();
        else if (visible) collected->set_focus();
        else if (multiple) files->set_focus();
        update();
    }

    void update_collection_buttons() {
        recover_export->set_visible(files->multiple_ && !collected->is_visible() && !relocation && pending_export);
        recover_export->set_enabled(io && !sets_busy && (!busy || active == Action::Refresh));
        recover_draft->set_visible(files->multiple_ && !collected->is_visible() && !relocation &&
                                   collection.empty() && bool(draft_review->offer));
        recover_draft->set_enabled(io && !sets_busy && (!busy || active == Action::Refresh));
        int index = collected->selected();
        bool idle = !checking_collection(), selected = idle && index >= 0;
        basket->set_text(relocation ? picker_text("Cancel") : collected->is_visible() ? picker_text("Browse") : collection.empty() ? picker_text("Saved sets") :
                         picker_text("List (") + std::to_string(collection.size()) + ")");
        basket->set_enabled(io && (idle || relocation));
        size_t count = 0;
        if (relocation) for (const auto &row : relocation->rows) count += row.selected;
        relocate->set_text(reviewing_move() ? picker_text("Apply ") + std::to_string(count) : picker_text("Relocate…"));
        relocate->set_enabled(io && idle && !sets_busy && (relocation ? count > 0 : unresolved()));
        bool toggle = reviewing_move() && selected && relocation->rows[index].version;
        idle = idle && !relocation;
        selected = selected && idle;
        bool ready = io && sets_loaded && !sets_busy && idle;
        set_list->set_enabled(!relocation);
        bool named = ready && set_list->selected() >= 0;
        bool writable = ready && !collection.empty() && !unresolved();
        reload_sets->set_enabled(io && !sets_busy && idle);
        load_set->set_enabled(named);
        append_set->set_enabled(named && saved_sets.version.filesystem);
        organize_sets->set_enabled(named);
        export_set->set_enabled(!pending_export && named && saved_sets.version.filesystem);
        import_list->set_enabled(ready);
        export_list->set_text(pending_export ? picker_text("Recover export…") : picker_text("Export list…"));
        export_list->set_enabled(io && idle && !sets_busy && (pending_export || !collection.empty()));
        copy_list->set_enabled(io && idle && !sets_busy && !collection.empty());
        copy_marked->set_enabled(copy_list->is_enabled() && !collected->selected_indices().empty());
        delete_set->set_enabled(named);
        update_set->set_enabled(named && !collection.empty() && can_update(set_list->item_at(set_list->selected()).title));
        save_set->set_enabled(writable);
        if (!save && !repair_source && !locating_bookmark)
            apply->set_text(!on_directory.is_empty() ? picker_text("Use folder") : collection.empty() ? picker_text("Open") : picker_text("Open list"));
        collect->set_enabled(io && (idle || (relocation && !showing_recent && !checking_collection())));
        earlier->set_enabled(selected && index > 0);
        later->set_enabled(selected && index + 1 < int(collection.size()));
        discard->set_enabled(selected);
        bool issue = selected && collection[index].issue.reason;
        use_current->set_enabled(issue || toggle);
        use_current->set_text(relocation ? (toggle && relocation->rows[index].selected ? picker_text("Exclude") : picker_text("Include")) :
                              issue && !collection[index].issue.observed ? picker_text("Choose again") : picker_text("Use current version"));
        recheck->set_enabled(io && idle && !collection.empty());
        apply->set_enabled(!(save && (location_changed || blocked_destination() || blocked_replace())) && (repair_source ? !replacement : !files->multiple_ ||
                           (io && idle && !unresolved() && (!collected->is_visible() || !collection.empty()))));
    }

    void refresh_collection(int index) {
        reset_confirmation();
        std::vector<ListEntry> entries;
        entries.reserve(collection.size());
        for (const auto &entry : collection) {
            const auto &name = entry.document.path;
            std::string detail = parent_dir(name);
            if (!entry.document.positions.empty()) detail = picker_text("Hits: ") +
                std::to_string(entry.document.positions.size()) + " · " + entry.document.positions.front().encoding + " · " + detail;
            if (entry.issue.reason) detail = std::string(entry.issue.reason) + " · " + detail;
            if (reviewing_move()) {
                const auto &row = relocation->rows[entries.size()];
                if (row.label) {
                    detail = row.version ? (row.selected ? "[+] " : "[ ] ") : "";
                    detail += row.label;
                    detail += " · " + (row.path.empty() ? name : row.path);
                }
            }
            entries.push_back({std::to_string(entries.size() + 1) + ". " + PickerCollectionExport::display(name.substr(name.rfind('/') + 1)),
                               PickerCollectionExport::display(detail), ":file"});
        }
        collected->set_multiple(!relocation);
        collected->set_entries(std::move(entries), true);
        collected->set_selected(index);
        save_draft();
        update_collection_buttons();
        update();
    }

    void move_document(int step) {
        int from = collected->selected(), to = from + step;
        if (relocation || checking_collection() || from < 0 || to < 0 || to >= int(collection.size())) return;
        std::swap(collection[from], collection[to]);
        refresh_collection(to);
    }

    bool contains_document(const std::string &name) const {
        for (int i = 0; i < int(collection.size()); ++i)
            if (i != reselect_index && collection[i].document.path == name) return true;
        return false;
    }

    void begin_reveal() {
        if (!io || closing->phase != Phase::Browsing || reveal->batch || relocation || history_review ||
            !on_directory.is_empty() || (busy && active != Action::Refresh)) return;
        auto batch = std::make_shared<PickerReveal::Batch>();
        auto add_row = [&](const PickerSnapshot::Row &row) {
            if (!row.changed && S_ISREG(row.identity.type))
                batch->add({row.location ? row.location->path : join_path(directory, row.entry.title),
                            {row.identity, row.location ? row.location->parent : reveal_parent}});
        };
        if (collected->is_visible()) {
            const auto &marks = collected->selected_indices();
            for (size_t i = 0; i < collection.size(); ++i)
                if (marks.empty() ? int(i) == collected->selected() : marks.count(i)) batch->add(collection[i].document);
        } else if (replacement) batch->add(*replacement);
        else if (!conflict && !filter_pending) {
            if (!choices.empty()) for (const auto &row : choices) add_row(*row);
            else if (selection) add_row(*selection);
            else if (focus && focus == files->choice(files->selected())) add_row(*focus);
        }
        if (batch->groups.empty()) {
            status = picker_text(conflict ? "File or folder changed. Select again." : "Select an existing document.");
            return update();
        }
        reveal->batch = batch;
        reveal->set_visible(true);
        // Isolate tab traversal and accelerators from the live Save/Open form.
        picker.set_root_widget(reveal);
        reveal->display();
        reveal->back->set_focus();
        io->queue_reveal(batch);
    }

    void back_from_reveal() {
        if (!reveal->batch) return;
        if (!reveal->batch->done) {
            reveal->batch->cancel = true;
            return;
        }
        reveal->dismiss();
        picker.set_root_widget(picker.content_);
        if (collected->is_visible()) collected->set_focus();
        else if (replacement) keep_both->set_focus();
        else files->set_focus();
        update();
    }

    void retry_reveal() {
        auto batch = reveal->batch;
        if (!io || !batch || !batch->done || !reveal->retry->is_enabled()) return;
        for (auto &[path, group] : batch->groups)
            if (group.result && group.result != PickerReveal::Unknown) group.result = PickerReveal::Pending;
        batch->cancel = batch->done = false;
        reveal->display();
        reveal->back->set_focus();
        io->queue_reveal(batch);
    }

    void begin_copy(bool marked) {
        if (!io || closing->phase != Phase::Browsing || !collected->is_visible() || clipboard->is_visible() ||
            sets_busy || relocation || filter_pending || (busy && active != Action::Refresh)) return;
        auto &panel = *clipboard;
        panel.documents.clear();
        for (size_t i = 0; i < collection.size(); ++i)
            if (!marked || collected->selected_indices().count(i)) panel.documents.push_back(collection[i].document);
        if (panel.documents.empty()) return;
        panel.copying = panel.multiple = true;
        panel.set_visible(true);
        picker.set_focus_scope(&panel);
        if (busy || searching) dirty = true;
        searching = false;
        check_copy(false);
    }

    void check_copy(bool publish) {
        auto &panel = *clipboard;
        if (!io || !panel.copying || panel.documents.empty() || (publish && busy)) return;
        auto job = std::make_unique<PickerIO::Job>();
        job->action = active = Action::VerifyCollection;
        job->review_only = true;
        job->clipboard_export.emplace().publish = publish;
        job->documents.swap(panel.documents);
        busy = true;
        panel.display(picker_text("Checking files and folders…"));
        panel.cancel->set_focus();
        io->request(std::move(job));
    }

    void receive_copy(PickerIO::Job &job) {
        busy = false;
        auto &panel = *clipboard;
        if (!panel.copying || !panel.is_visible()) return;
        if (job.error || !job.clipboard_export->formats.empty()) {
            if (!job.error && job.clipboard_export->copy()) {
                dismiss_paste();
                status = picker_text("Copied to clipboard: ") +
                         std::to_string(job.documents.size());
                update();
            } else {
                panel.display(job.error == E2BIG ? picker_text("Selection exceeds the ") + std::to_string(collection_limit) +
                    picker_text("-document limit.") : job.error ? picker_error(job.error) :
                    picker_text("Could not copy files."));
            }
            return;
        }
        std::vector<ListEntry> skipped;
        for (size_t i = 0; i < job.documents.size(); ++i) {
            auto &doc = job.documents[i];
            if (auto reason = job.issues[i].reason)
                skipped.push_back({reason, PickerCollectionExport::display(doc.path), ":file"});
            else panel.documents.push_back(std::move(doc));
        }
        auto message = std::to_string(panel.documents.size()) + picker_text(" documents") + " · " +
                       std::to_string(skipped.size()) + picker_text(" unavailable");
        panel.display(std::move(message), std::move(skipped));
    }

    void dismiss_paste() {
        if (!clipboard->is_visible()) return;
        clipboard->set_visible(false);
        if (!clipboard->dropped) X11Backend::instance().cancel_pastes(clipboard.get());
        if (busy && (clipboard->copying || active == Action::Paste || active == Action::Open ||
                     active == Action::VerifyCollection)) invalidate_request();
        paste_project.reset();
        clipboard->list->mark_end_ = -1;
        clipboard->list->set_multiple(false);
        clipboard->copying = false;
        clipboard->owner = 0;
        clipboard->dropped = false;
        clipboard->documents.clear();
        picker.set_focus_scope(nullptr);
        picker.set_focused_widget(nullptr);
        if (collected->is_visible()) collected->set_focus();
        else files->set_focus();
        update();
    }

    bool current_paste() {
        if (!clipboard->owner || X11Backend::instance().selection_current(clipboard->owner)) return true;
        dismiss_paste();
        status = picker_text("Clipboard changed. Paste again.");
        update();
        return false;
    }

    void check_paste(std::unique_ptr<PickerIO::Job> job) {
        clipboard->display(picker_text("Checking files and folders…"));
        job->action = Action::Paste;
        auto type = size_t(types->selected());
        if (type < filters.size()) job->filter = filters[type];
        for (const auto &entry : collection) job->documents.push_back(entry.document);
        io->request(std::move(job));
    }

    bool begin_paste(const std::vector<std::string> *drop = nullptr) {
        if (reveal->batch) return false;
        if (!io || closing->phase != Phase::Browsing || (locator && locator->is_visible()) ||
            copy_panel->is_visible() || exporter->is_visible() || draft_review->is_visible() || rename_review->is_visible() ||
            set_review->is_visible() || append_review->is_visible() || bookmark_review->is_visible()) return false;
        if (!drop && (save || !on_directory.is_empty() || !paste->is_visible() || clipboard->is_visible())) return false;
        if (drop && clipboard->is_visible()) dismiss_paste();
        if (renaming || relocation || reselect_index >= 0 || history_review || (replacement && !(save && drop)) || sets_busy ||
            filter_pending || searching || (busy && active != Action::Refresh)) {
            if (!busy) { status = picker_text("Finish the current operation before pasting."); update(); }
            return false;
        }
        if (busy) dirty = true;
        retry.reset();
        auto generation = ++io->generation;
        active = Action::Paste;
        busy = true;
        clipboard->dropped = drop != nullptr;
        clipboard->multiple = files->multiple_;
        clipboard->set_visible(true);
        picker.set_focus_scope(clipboard.get());
        if (drop) {
            clipboard->display(picker_text("Checking path…"));
            auto job = std::make_unique<PickerIO::Job>();
            job->dropped = *drop;
            job->drop_mode = !on_directory.is_empty() ? PickerIO::DropMode::Directory :
                             save ? PickerIO::DropMode::Save : PickerIO::DropMode::Open;
            check_paste(std::move(job));
            return true;
        }
        clipboard->display(picker_text("Reading clipboard…"));
        X11Backend::instance().paste_data(picker.backend_handle(),
            {FileSelection::search_cut, FileSelection::native, FileSelection::gnome, FileSelection::uris},
            [weak = weak_from_this(), generation](std::optional<X11Backend::SelectionData> data) {
                auto self = std::static_pointer_cast<Content>(weak.lock());
                if (!self || !self->io || self->io->generation != generation || !self->clipboard->is_visible()) return;
                if (!data) {
                    self->busy = false;
                    self->clipboard->display(picker_text("No file list available. The clipboard may have changed or exceeded its size limit."));
                    return;
                }
                self->clipboard->owner = data->owner;
                if (!self->current_paste()) return;
                auto job = std::make_unique<PickerIO::Job>();
                job->clipboard = std::move(data);
                self->check_paste(std::move(job));
            }, clipboard.get());
        return true;
    }

    void receive_paste(PickerIO::Job &job) {
        busy = false;
        if (!current_paste()) return;
        if (job.action == Action::VerifyCollection) {
            update_collection_buttons();
            if (!job.error && job.accepted) {
                dismiss_paste();
                if (append_documents(job.documents)) show_collection(true);
            } else {
                std::vector<ListEntry> conflicts;
                for (size_t i = 0; i < job.issues.size(); ++i)
                    if (auto reason = job.issues[i].reason)
                        conflicts.push_back({reason, PickerCollectionExport::display(job.documents[i].path), ":file"});
                clipboard->display(picker_text("Selection changed on disk. Nothing added. Review the list again."),
                                   std::move(conflicts));
            }
            return;
        }
        if (job.action == Action::Open) {
            if (!job.error && job.accepted && !PickerIO::validate(job)) {
                dismiss_paste();
                accept(job);
            } else {
                clipboard->documents.clear();
                clipboard->display(clipboard->dropped ? picker_text("Item or folder changed. Select again.") :
                                   picker_text("File or folder changed or unavailable. Paste again."));
            }
            return;
        }
        if (job.error) {
            clipboard->display(!job.failure.empty() ? job.failure : job.error == E2BIG ? picker_text("Selection exceeds the ") + std::to_string(collection_limit) +
                picker_text("-document limit.") : job.error == EINVAL ? picker_text("Invalid file list or non-local URI.") : picker_error(job.error));
            return;
        }
        clipboard->documents = std::move(job.documents);
        paste_project = std::move(job.project);
        std::string message = clipboard->dropped ? picker_text("Reviewed · ") + std::to_string(job.dropped.size()) :
                              job.cut ? picker_text("Cut · sources will not be moved") : picker_text("Copy");
        message += picker_text(" · Ready: ") + std::to_string(clipboard->documents.size());
        if (paste_project && !paste_project->folders.empty())
            message += " · " + std::to_string(paste_project->folders.size()) + picker_text(" folders scanned");
        if (job.duplicates) message += picker_text(" · Duplicates: ") + std::to_string(job.duplicates);
        if (!job.skipped_files.empty()) message += picker_text(" · Skipped: ") + std::to_string(job.skipped_files.size());
        clipboard->display(std::move(message), std::move(job.skipped_files));
        if (paste_project && clipboard->multiple) {
            auto &list = *clipboard->list;
            list.mark_end_ = int(clipboard->documents.size());
            list.set_multiple(true);
            for (int i = 0; i < list.mark_end_; ++i) list.marks_.insert(i);
            update_paste_choice();
        }
    }

    void update_paste_choice() {
        if (!paste_project || !clipboard->multiple || busy) return;
        auto count = clipboard->list->selected_indices().size();
        auto room = collection_limit - collection.size();
        clipboard->use->set_enabled(count && count <= room);
        clipboard->use->set_text(count > room ? picker_text("Limit: ") + std::to_string(room) :
                                 picker_text("Add ") + std::to_string(count) + picker_text(" to list"));
    }

    void use_paste() {
        if (busy || !clipboard->use->is_enabled() || !current_paste()) return;
        if (paste_project && clipboard->multiple) {
            auto job = std::make_unique<PickerIO::Job>();
            for (int i : clipboard->list->selected_indices())
                if (size_t(i) < clipboard->documents.size()) job->documents.push_back(clipboard->documents[i]);
            if (job->documents.empty() || job->documents.size() + collection.size() > collection_limit) return;
            job->project.swap(paste_project);
            clipboard->documents.clear();
            clipboard->display(picker_text("Checking files and folders…"));
            submit_verification(std::move(job));
            return;
        }
        if (clipboard->multiple) {
            auto docs = std::move(clipboard->documents);
            dismiss_paste();
            if (append_documents(docs)) show_collection(true);
            return;
        }
        auto index = size_t(clipboard->list->selected());
        if (index >= clipboard->documents.size()) return;
        const auto &doc = clipboard->documents[index];
        auto job = std::make_unique<PickerIO::Job>();
        job->action = active = Action::Open;
        job->verified_open = true;
        job->project.swap(paste_project);
        if (job->project) job->documents.push_back(doc);
        job->target = doc.path;
        job->parent = doc.approved.parent;
        job->expected.emplace();
        job->expected->identity = doc.approved.file;
        busy = true;
        io->request(std::move(job));
    }

    void collect_selection(bool open_after = false) {
        if (renaming) return;
        if (relocation) {
            if (!collected->is_visible()) scan_move();
            return;
        }
        if (!io || checking_collection() || (busy && active != Action::Refresh)) return;
        if (filter_pending || (searching && !files->item_count()) || conflict) return;
        if (reselect_index >= 0 && choices.size() > 1) {
            status = picker_text("Select one replacement document.");
            update();
            return;
        }
        if (choices.empty() && selection && S_ISDIR(selection->identity.type)) {
            request(Action::Browse, join_path(directory, selection->entry.title), -1, true);
            return;
        }
        std::vector<CollectedDocument> added;
        auto stage = [&](const PickerSnapshot::Row &row) {
            auto name = row.location ? row.location->path : join_path(directory, row.entry.title);
            if (!contains_document(name))
                added.push_back({std::move(name), {row.identity,
                    row.location ? row.location->parent : files->snapshot.folder}});
            return collection.size() + added.size() <= collection_limit;
        };
        if (!choices.empty()) {
            for (const auto &row : choices) if (!stage(*row)) break;
        } else if (selection && S_ISREG(selection->identity.type)) {
            stage(*selection);
        } else if (!showing_recent && !path->text().empty()) {
            auto name = path->text();
            if (name.front() != '/' && !directory.empty()) name = join_path(directory, name);
            request(Action::Collect, std::move(name), -1, false, open_after);
            return;
        }
        if (!added.empty()) {
            if (append_documents(added) && open_after) verify_collection(false);
        } else if (open_after && !collection.empty()) verify_collection(false);
        else if (!choices.empty()) {
            status = picker_text("Document already collected.");
            update();
        }
    }

    bool append_documents(std::vector<CollectedDocument> &added) {
        bool replacing = reselect_index >= 0;
        if (!replacing && added.size() + collection.size() > collection_limit) {
            status = picker_text("Selection exceeds the ") + std::to_string(collection_limit) + picker_text("-document limit.");
            update();
            return false;
        }
        int first = replacing ? reselect_index : int(collection.size());
        clear_preview();
        if (replacing) collection[first] = {std::move(added.front()), {picker_text("Not checked"), {}}};
        else for (auto &doc : added) collection.push_back({std::move(doc), {}});
        clear_choices();
        selection.reset();
        files->marks_.clear();
        files->update();
        path->set_text({});
        status.clear();
        refresh_collection(first);
        if (replacing) {
            show_collection(true);
            verify_collection(true);
        }
        return true;
    }

    void verify_collection(bool review_only, bool moving = false) {
        if (relocation && !moving) return;
        if (!io || checking_collection() || collection.empty() || (!review_only && unresolved())) return;
        if (busy && active != Action::Refresh) return;
        auto job = std::make_unique<PickerIO::Job>();
        if (moving) job->relocation = relocation;
        job->review_only = review_only;
        job->documents.reserve(collection.size());
        for (const auto &entry : collection) job->documents.push_back(entry.document);
        status = moving ? picker_text("Checking relocated documents…") : picker_text("Checking collected documents…");
        submit_verification(std::move(job));
    }

    void submit_verification(std::unique_ptr<PickerIO::Job> job) {
        job->action = Action::VerifyCollection;
        auto type = static_cast<size_t>(types->selected());
        if (type < filters.size()) job->filter = filters[type];
        if (searching || (busy && active == Action::Refresh)) dirty = true;
        searching = false;
        busy = true;
        active = Action::VerifyCollection;
        update_collection_buttons();
        io->request(std::move(job));
        update();
    }

    void change_view(const std::string &key, const std::string &value) {
        if (!io || closing->phase != Phase::Browsing) return;
        edited_fields.insert(key);
        io->change_view(key, value);
    }

    void restore_view(ProfileIO::Entries &fields) {
        // User input can precede the initial worker notification. History
        // restoration uses silent setters and never enters the write mask.
        for (const auto &key : edited_fields) fields.erase(key);
        int value;
        if (ProfileIO::integer(fields["sort"], 0, 3, value)) order->set_selected(value);
        if (ProfileIO::integer(fields["descending"], 0, 1, value)) {
            descending = value;
            direction->set_text(descending ? picker_text("Descending") : picker_text("Ascending"));
        }
        if (ProfileIO::integer(fields["hidden"], 0, 1, value)) hidden->set_checked(value);
        if (!save && ProfileIO::integer(fields["recursive"], 0, 1, value)) recursive->set_checked(value);
        auto choice = fields.find(filter_key);
        if (choice != fields.end()) {
            auto it = std::find(filter_ids.begin(), filter_ids.end(), choice->second);
            if (it != filter_ids.end()) {
                types->set_selected(static_cast<int>(it - filter_ids.begin()));
                active_filter = *it;
            }
        }
    }

    void remember_choices() {
        clear_choices();
        selection.reset();
        conflict = false;
        focus = files->choice(files->selected_);
        anchor = files->choice(files->anchor_);
        for (int i : files->marks_) choices.push_back(files->choice(i));
        if (choices.empty()) path->set_text({});
        else {
            auto &row = files->marks_.count(files->selected_) ? focus : choices.front();
            path->set_text(row->location ? row->location->path : join_path(directory, row->entry.title));
        }
        update();
    }

    // Indices are valid only within a projection. Bind even the range anchor
    // to its old entry, not to the position it happened to occupy.
    void restore_choices(const PickerIO::Job *projection = nullptr) {
        if (!files->multiple_ || selection || (!focus && choices.empty())) return;
        using Choice = PickerSnapshot::Choice;
        const auto &snapshot = files->snapshot;
        std::map<std::string_view, int> paths;
        for (size_t i = 0; i < snapshot.results.size(); ++i)
            if (snapshot.results[i]->location) paths.emplace(snapshot.results[i]->location->path, int(i));
        // A failed submission still refers to the current local projection.
        if (!projection && !snapshot.visible.empty())
            for (int i : files->marks_) paths.emplace(files->row_at(i).entry.title, i);
        auto find = [&](const Choice &old) {
            if (!old) return -1;
            if (old->location) {
                auto it = paths.find(old->location->path);
                if (it == paths.end()) return -1;
                auto &row = files->row_at(it->second);
                return row.location->parent == old->location->parent && row.identity.same_revision(old->identity) ? it->second : -1;
            }
            if (projection) {
                int i = files->locate(*old, *projection);
                return i >= 0 && files->row_at(i).identity.same_revision(old->identity) ? i : -1;
            }
            auto it = paths.find(old->entry.title);
            return it != paths.end() && files->row_at(it->second).identity == old->identity ? it->second : -1;
        };
        files->marks_.clear();
        for (auto &old : choices) {
            int i = find(old);
            if (i >= 0) files->marks_.insert(i);
        }
        bool lost = files->marks_.size() != choices.size();
        files->selected_ = find(focus);
        files->anchor_ = find(anchor);
        if (files->selected_ < 0 && !files->marks_.empty()) files->selected_ = *files->marks_.begin();
        if (choices.empty()) {
            focus = files->choice(files->selected_);
            anchor = files->choice(files->anchor_);
            files->update();
            return;
        }
        remember_choices();
        if (lost) {
            conflict = choices.empty();
            status = picker_text("Selection changed. Check remaining files.");
        }
        files->update();
    }

    void selection_conflict() {
        cancel_replacement();
        clear_preview();
        clear_choices();
        ++revision;
        conflict = true;
        if (selection) path->set_text(join_path(directory, draft));
        selection.reset();
        files->set_selected(-1);
        status = picker_text("Selection changed. Choose the item again.");
        refresh_error = false;
    }

    void publish_filter(PickerIO::Job &job) {
        filter_pending = false;
        if (job.error) { status = picker_error(job.error); return; }
        files->snapshot.visible.swap(job.snapshot.visible);
        if (job.publication != PickerIO::Publication::Unpublished) {
            // Only the exact new directory entry qualifies, never another
            // hard link or a replacement that appeared during the scan.
            auto row = files->choice(job.selected);
            if (row && row->entry.title == job.restore->entry.title &&
                row->identity.same_revision(job.restore->identity)) {
                if (save && S_ISREG(row->identity.type)) draft = row->entry.title;
                files->set_selected(job.selected, true);
            } else selection_conflict();
            if (pending_rename && !conflict) status = picker_text("Renamed · F2 to finish recovery.");
            return;
        }
        // A refresh may follow a rename, but must not silently approve
        // new contents of a selected replacement target.
        if (job.lost_selection || (job.matched >= 0 && S_ISREG(job.restore->identity.type) &&
            !(*files->snapshot.rows)[job.matched].identity.same_revision(job.restore->identity)))
            selection_conflict();
        else if (job.matched >= 0 && (job.selected >= 0 || (save && S_ISREG(job.restore->identity.type)))) {
            // Keep a filtered-out Save target bound to its identity, including
            // a rename. Never turn a hidden selection into an unguarded draft.
            selection = (*files->snapshot.rows)[job.matched];
            if (!save || selection->entry.icon != ":folder") {
                auto value = join_path(directory, selection->entry.title);
                if (value != path->text()) path->set_text(std::move(value));
            }
        } else if (selection) {
            selection.reset();
            path->set_text(join_path(directory, draft));
        }
        int max_first = std::max(0, files->item_count() - files->visible_rows());
        if (job.preserve_view) {
            restore_viewport(job);
            files->restore_selection(job.selected);
        } else {
            files->first_ = query.empty() ? 0 : std::min(job.folders, max_first);
            files->set_selected(job.selected);
        }
        restore_choices(&job);
        if (resume) {
            // Restore navigation only: no marks, save draft or replacement
            // permission can be reconstructed from a previous dialog.
            auto locate = [&](const std::string &cursor) {
                auto split = cursor.find(':');
                if (split == cursor.npos) return -1;
                auto it = job.by_name.find(std::string_view(cursor).substr(split + 1));
                return it != job.by_name.end() && PickerPosition::cursor(files->choice(it->second)) == cursor
                    ? it->second : -1;
            };
            if (!edited && query.empty() && resume->folder == files->snapshot.folder) {
                int index = locate(resume->focus);
                files->focus_row(index);
                files->anchor_ = index;
                files->restore_view(locate(resume->top));
            }
            resume.reset();
        }
        sync_preview();
    }

    bool tree_search() const { return (by_content() || recursive->is_checked()) && !query.empty(); }

    void publish_search(PickerIO::Job &job) {
        searching = job.partial;
        if (files->item_count()) pending_view = viewport();
        auto &results = files->snapshot.results;
        results.swap(job.snapshot.results);
        restore_choices();
        if (job.action != Action::SortSearch) {
            search_info = std::to_string(results.size()) + (job.partial ? picker_text(" matches · Searching…") : picker_text(" matches"));
            if (job.limited) search_info += picker_text(" · Search limit reached");
            if (job.skipped) search_info += picker_text(" · Some entries skipped");
            if (job.error) search_info = picker_error(job.error);
        }
        if (selection && selection->location) {
            int found = files->locate(*selection, job);
            if (found >= 0 && files->row_at(found).identity.same_revision(selection->identity)) {
                files->restore_selection(found);
                if (path->text() != selection->location->path) path->set_text(selection->location->path);
            } else if (!searching) selection_conflict();
        }
        restore_viewport(job);
        sync_preview(!preview.matches.empty());
        files->update();
    }

    void projection(PickerIO::Job &job, bool preserve_view) {
        job.revision = revision;
        job.sort = static_cast<PickerIO::Sort>(order->selected());
        job.descending = descending;
        job.recursive = tree_search();
        job.subfolders = recursive->is_checked();
        job.by_content = by_content();
        job.match_case = match_case->is_checked();
        job.filter_query = job.by_content ? search->text() : query;
        job.hidden = hidden->is_checked();
        job.restore = selection;
        job.track_renames = resume || focus || !choices.empty() || (pending_view && pending_view->top) ||
                            job.action == Action::Refresh;
        job.preserve_view = preserve_view;
        auto type = static_cast<size_t>(types->selected());
        if (type < filters.size()) job.filter = filters[type];
    }

    void reorder() {
        if (!io || !files->snapshot.rows) return;
        // Reuse completed, bounded search results. A partial traversal must
        // instead restart under the new generation to include later matches.
        if (!busy && !searching && !dirty && tree_search() && !files->snapshot.results.empty()) {
            auto job = std::make_unique<PickerIO::Job>();
            job->action = Action::SortSearch;
            searching = true;
            job->snapshot.results = files->snapshot.results;
            projection(*job, true);
            io->request(std::move(job));
            return;
        }
        capture_focus();
        if (files->item_count()) pending_view = viewport();
        project_current();
    }

    void schedule_filter() {
        resume.reset();
        if (collected->is_visible()) show_collection(false);
        capture_focus();
        // Local names and recursive paths have different parent bindings.
        // Within one scope keep the marks that survive the new filter.
        auto previous = choices.empty() ? focus : choices.front();
        if (previous && bool(previous->location) != tree_search()) {
            if (!choices.empty()) path->set_text({});
            clear_choices();
        }
        auto current = viewport();
        pending_view.reset();
        if (current.top && bool(current.top->location) == tree_search()) pending_view = std::move(current);
        project_current();
    }

    void project_recent(std::unique_ptr<PickerIO::Job> job) {
        if (!io || clipboard->is_visible() || closing->phase != Phase::Browsing || !showing_recent) return;
        clear_preview();
        reset_recent();
        job->action = active = Action::Recent;
        if (history_review) {
            history_review.emplace();
            if (!job->history_review) job->history_review.emplace();
        }
        history_controls();
        repair_history->set_enabled(false);
        job->displayed_epoch = displayed_epoch;
        busy = true;
        projection(*job, false);
        search_info = picker_text("Loading recent documents…");
        io->request(std::move(job));
        update();
    }

    void project_current(bool background = false) {
        if (!io || copy_panel->is_visible() || clipboard->is_visible() || closing->phase != Phase::Browsing || !files->snapshot.rows) return;
        cancel_rename();
        if (showing_recent) return project_recent(std::make_unique<PickerIO::Job>());
        // Keep the cursor through periodic reconciliations of the same search.
        // Selection changes, watch events and new queries invalidate it directly.
        if (!background || preview.matches.empty()) clear_preview();
        ++revision;
        // An outstanding confirmation belongs to the old projection too.
        if (busy && (active == Action::Open || active == Action::Save || checking_collection() ||
                     (active == Action::Browse && selected_request))) invalidate_request();
        filter_pending = true;
        searching = false;
        if (!background) {
            if (selection && (bool(selection->location) != tree_search() || (selection->location && !pending_view))) {
                selection.reset();
                path->set_text(join_path(directory, draft));
            }
            search_info.clear();
            files->snapshot.results.clear();
            files->snapshot.visible.clear();
            files->set_selected(-1);
        }
        // A scan owns the mailbox until it completes. It will project its new
        // rows using the latest query, type and hidden-file setting.
        if (busy) return;
        auto job = std::make_unique<PickerIO::Job>();
        if (tree_search()) {
            job->action = Action::Search;
            job->target = directory;
            job->parent = files->snapshot.folder;
            filter_pending = false;
            searching = true;
            search_info = picker_text("Searching…");
            projection(*job, background || pending_view.has_value() || focus || !choices.empty());
        } else {
            job->action = Action::Filter;
            job->snapshot.rows = files->snapshot.rows;
            projection(*job, pending_view.has_value());
        }
        io->request(std::move(job));
        update();
    }

    // Relabel the actual controls, including hidden panels and the detached
    // close root. Replaying their setup handlers would also reset approvals,
    // focus, selections and outstanding requests.
    static void translate_controls(Object &root) {
        for (const auto &child : root.children()) {
            if (auto button = dynamic_cast<Button *>(child.get()))
                button->set_text(picker_message(button->text()));
            else if (auto toggle = dynamic_cast<Switch *>(child.get()))
                toggle->set_text(picker_message(toggle->text()));
            else if (auto input = dynamic_cast<TextBox *>(child.get()))
                input->set_placeholder(picker_message(input->placeholder()));
            else if (auto panel = dynamic_cast<DialogPanel *>(child.get()))
                panel->title_ = picker_message(panel->title_);
            translate_controls(*child);
        }
    }

    void translate_history() {
        if (!history_review || history_review->move.rows.empty() ||
            history_review->move.rows.size() != files->snapshot.results.size()) return;
        for (size_t i = 0; i < history_review->move.rows.size(); ++i) {
            auto &proposal = history_review->move.rows[i];
            proposal.label = picker_literal(proposal.label);
            files->snapshot.results[i] = history_review->row(i);
        }
    }

    static void translate_edit(CollectionEdit &edit) {
        edit.error = picker_message(edit.error);
        for (auto &row : edit.inputs) row.locations = picker_message(row.locations);
        for (auto &reason : edit.import.invalid) reason = picker_message(reason);
    }

    void translate_review_rows() {
        auto &panel = *set_review;
        translate_edit(panel.edit);
        for (auto list : {append_review->list, panel.list}) {
            if (list == panel.list && panel.organizing && !panel.previewed) continue;
            for (size_t i = 0; i < list->entries_.size(); ++i) {
                auto &row = list->entries_[i];
                if (list == panel.list && panel.organizing && i >= panel.edit.inputs.size()) {
                    row.title = picker_message(row.title);
                    row.detail = picker_message(row.detail);
                    continue;
                }
                auto end = row.title.find("] ");
                if (end != std::string::npos && row.title.front() == '[')
                    row.title.replace(0, end + 2, picker_message(row.title.substr(0, end + 2)));
                // A plan ends in an opaque set name or the original path.
                size_t prefix = row.detail.size();
                if (list == panel.list && panel.organizing) {
                    auto &input = panel.edit.inputs[i];
                    if (input.original.empty() || input.original == input.doc.path)
                        prefix -= std::min(prefix, input.set.size());
                }
                row.detail.replace(0, prefix, picker_message(row.detail.substr(0, prefix)));
            }
        }
    }

    void translate() {
        picker.set_title(locator_prefix ? picker_message(original_title.substr(0, locator_prefix)) +
                                         original_title.substr(locator_prefix) : picker_caption(original_title));
        translate_controls(*this);
        translate_controls(*reveal);
        reveal->display();
        translate_controls(*closing);
        order->set_options({picker_text("Name"), picker_text("Modified"), picker_text("Size"), picker_text("Type")});
        if (!filters.empty()) {
            std::vector<std::string> labels;
            for (const auto &filter : filters) labels.push_back(picker_caption(filter.label));
            labels.push_back(picker_text("All files"));
            types->set_options(std::move(labels));
        }
        if (bookmark_review->is_visible())
            bookmark_review->message_ = picker_text("Old: ") + bookmark_old + picker_text("\nNew: ") + bookmark_new;
        if (!places->entries_.empty()) {
            int selected = places->selected(), first = places->first_;
            rebuild_places({}, false);
            places->set_selected(selected);
            places->first_ = first;
        }
        translate_history();
        if (folder_plan && !folder_summary.empty() && status == folder_summary)
            status = folder_summary = folder_plan->summary();
        for (auto *text : {&status, &search_info, &view_error, &recent_error, &draft_error, &bookmark_error,
                           &preview.format, &closing->settings, &closing->history, &clipboard->message,
                           &copy_panel->message, &exporter->title, &exporter->message, &append_review->summary, &append_review->message,
                           &set_review->summary, &set_review->diagnostics, &set_review->message})
            *text = picker_message(*text);
        for (auto &entry : collection) entry.issue.reason = picker_literal(entry.issue.reason);
        if (relocation) for (auto &row : relocation->rows) row.label = picker_literal(row.label);
        for (auto &issue : append_review->issues) issue.reason = picker_literal(issue.reason);
        if (draft_review->offer)
            for (auto &note : draft_review->offer->notes) note = picker_message(note);
        for (auto list : {set_list, draft_review->list, exporter->list})
            for (auto &row : list->entries_)
                if (!row.detail.empty() && (list != exporter->list || row.icon == ":warning"))
                    row.detail = picker_message(row.detail);
        for (auto &row : collected->entries_) {
            auto end = row.detail.find(" · /");
            if (end != std::string::npos && row.detail.front() != '/')
                row.detail.replace(0, end, picker_message(row.detail.substr(0, end)));
        }
        auto &rows = clipboard->list->entries_;
        for (size_t i = 0; i < rows.size(); ++i) {
            bool skipped = clipboard->copying ? i + clipboard->documents.size() < rows.size() : i >= clipboard->documents.size();
            if (skipped) rows[i].title = picker_message(rows[i].title);
        }
        translate_review_rows();
        update_paste_choice();
        update();
        closing->update();
    }

    void start(std::string start, const std::string &application, const std::string &title) {
        original_title = title;
        presentation_region = ThemeManager::instance().region();
        region_connection = ThemeManager::instance().region_changed.connect([weak = weak_from_this()](auto region) {
            if (auto owner = weak.lock()) {
                auto &content = static_cast<Content &>(*owner);
                if (!content.region_connection || region->revision <= content.presentation_region->revision) return;
                auto previous = std::exchange(content.presentation_region, region);
                if (content.io) content.io->request_zone(region);
                if (previous->messages != region->messages || previous->language != region->language) content.translate();
            }
        });
        initial_path = start;
        const char *value = getenv("HOME");
        home_path = value && *value == '/' ? value : "/";
        if (save) draft = start.substr(start.find_last_of('/') + 1);
        path->set_text(start);
        // The untranslated operation identifies saved positions and drafts across logins.
        io = std::make_shared<PickerIO>(save, application, home_path,
            std::to_string(title.size()) + ":" + title + ":" + filter_key);
        if (filter_ids.empty()) filter_ids.push_back("all");
        active_filter = filter_ids.front();
        if (!filter_key.empty()) {
            if (!io->profile.location_key.empty()) filter_key = io->profile.location_key + "." + filter_key;
            // Keep oversized collections usable without blocking other profile edits.
            for (const auto &id : filter_ids)
                if (filter_key.size() + id.size() + 2 > 2047) filter_key.clear();
        }
        if (int error = PickerIO::start(io)) {
            io.reset();
            status = picker_error(error);
            update();
            return;
        }
        io->request_zone(presentation_region);
        Application::instance()->watch_fd(io->fd, [weak = weak_from_this()] {
            if (auto self = weak.lock()) static_cast<Content *>(self.get())->receive();
        });
        timer = Application::instance()->set_interval(250, [weak = weak_from_this()] {
            if (auto self = weak.lock()) static_cast<Content *>(self.get())->refresh();
        });
        change_bookmarks(Operation::Load);
        request(Action::Initial, std::move(start));
    }

    int position() const { return pending_cursor >= 0 ? pending_cursor : cursor; }

    void go_up() {
        auto base = pending_parent.empty() ? directory : pending_parent;
        if (base.empty()) base = path->text();
        while (base.size() > 1 && base.back() == '/') base.pop_back();
        pending_parent = parent_dir(base);
        int previous = position() - 1;
        if (previous >= 0 && history[previous].path == pending_parent)
            request(Action::Browse, pending_parent, previous);
        else request(Action::Browse, pending_parent);
    }

    int bookmark_offset() const { return int(locations.size()) + !suggested_folder.empty(); }

    bool selected_bookmark() const {
        return places->selected() >= bookmark_offset();
    }

    int place_index(const std::string &target) const {
        for (int i = 0; i < places->item_count(); ++i)
            if (places->item_at(i).detail == target) return i;
        return -1;
    }

    void update_buttons() {
        keep_both->set_enabled((!busy || active == Action::Refresh) && (!save || (!location_changed && !blocked_destination())));
        back->set_enabled(position() > 0);
        forward->set_enabled(position() + 1 < static_cast<int>(history.size()));
        auto mark = std::find(bookmarks.begin(), bookmarks.end(), directory);
        bool rebind = mark != bookmarks.end() &&
                      !DirectoryBookmarks::same(mark->identity, files->snapshot.folder.object);
        add->set_text(rebind ? picker_text("Rebind") : picker_text("Add bookmark"));
        add->set_enabled(!locating_bookmark && !bookmark_busy && !directory.empty() && !showing_recent &&
                         (rebind || mark == bookmarks.end()));
        remove->set_enabled(!locating_bookmark && !bookmark_busy && selected_bookmark());
        update_collection_buttons();
    }

    void travel(int delta) {
        int next = position() + delta;
        if (next >= 0 && next < static_cast<int>(history.size()))
            request(Action::Browse, history[next].path, next);
    }

    // Commit only after generation, directory version and watch checks. The
    // outgoing view stays live during a scan, including scrolling and edits.
    void enter_directory(const PickerIO::Job &job, int destination) {
        resume = job.position;
        if (cursor >= 0) {
            history[cursor] = {directory, files->snapshot.folder, selection, search->text(),
                               types->selected(), viewport(), hidden->is_checked(),
                               recursive->is_checked(), content_search->is_checked(), match_case->is_checked()};
        }
        bool new_visit = destination < 0 && directory != job.target;
        if (destination >= 0) cursor = destination;
        else if (new_visit) {
            history.resize(cursor + 1);
            if (history.size() == 128) history.erase(history.begin());
            history.push_back({job.target, job.snapshot.folder, {}, {}, types->selected(), {},
                               hidden->is_checked(), recursive->is_checked(), content_search->is_checked(), match_case->is_checked()});
            cursor = static_cast<int>(history.size()) - 1;
        }

        const auto &visit = history[cursor];
        reveal_parent = job.snapshot.folder;
        clear_choices();
        bool replaced = !(visit.folder == job.snapshot.folder);
        selection.reset();
        pending_view.reset();
        conflict = false;
        if (!new_visit && !replaced && job.dropped.empty()) {
            // A saved cursor must not replace a name typed in another folder.
            if (!save || draft.empty()) selection = visit.selection;
            pending_view = visit.viewport;
            search->set_text(visit.search);
            if (!filters.empty()) types->set_selected(visit.type);
            hidden->set_checked(visit.hidden);
            recursive->set_checked(visit.recursive);
            content_search->set_checked(visit.content);
            match_case->set_checked(visit.sensitive);
            sync_search_mode();
        } else if (job.action != Action::Initial) {
            search->set_text({});
        }
        query = picker_key(search->text());
        directory = job.target;
        if (save) reset_destination();
        if (!collection.empty()) {
            resume_folder.clear();
            int index = types->selected();
            if (index >= 0 && size_t(index) < filter_ids.size()) active_filter = filter_ids[index];
            save_draft();
        }
        bool initial = job.action == Action::Initial;
        bool dropped_file = !job.dropped.empty() && job.checked.has_value();
        if ((initial && !edited && save) || dropped_file) draft = job.initial_name;
        if ((initial && !edited && job.checked) || dropped_file)
            selection = PickerSnapshot::Row{{job.initial_name, {}, ":file"}, {}, *job.checked};
        // A directory typed directly into the Save field isn't a filename.
        if (job.action == Action::Save) draft.clear();
        if (!initial || !edited) path->set_text(join_path(directory, initial ? job.initial_name : draft));
        if (replaced && visit.selection && job.dropped.empty()) selection_conflict();
    }

    void review_bookmark(PickerBookmarkRepair::Repair repair) {
        if (!io || closing->phase != Phase::Browsing || close_after_locator) return;
        if (!valid_bookmark(repair.target.path) || !repair.target.identity.filesystem ||
            !repair.target.identity.inode || !repair.target.identity.generation) {
            status = picker_text("Choose a versioned folder with a valid bookmark path.");
            return update();
        }
        bool moved = DirectoryBookmarks::same(repair.source.identity, repair.target.identity);
        auto preview_path = [](const std::string &path) {
            if (path.size() <= 44) return path;
            auto start = Utf8::grapheme_ceil(path, 12);
            auto end = Utf8::grapheme_ceil(path, path.size() - 28);
            return path.substr(0, start) + "…" + path.substr(end);
        };
        bookmark_old = preview_path(repair.source.path);
        bookmark_new = preview_path(repair.target.path);
        auto paths = picker_text("Old: ") + bookmark_old + picker_text("\nNew: ") + bookmark_new;
        bookmark_review->present(moved ? picker_text("Same folder · update bookmark?") : picker_text("Different or unverified folder"),
            paths, moved ? picker_text("Update bookmark") : picker_text("Replace bookmark"),
            [this, repair = std::move(repair)] {
                queued_repair = repair;
                if (!bookmark_busy) change_bookmarks(Operation::Rebind, repair.source.path);
                status = picker_text("Checking bookmark…");
                update();
            });
    }

    void locate_bookmark(const PickerIO::Job &job) {
        const auto &old = job.target;
        auto mark = std::find(bookmarks.begin(), bookmarks.end(), old);
        if (locating_bookmark || mark == bookmarks.end() || !DirectoryBookmarks::same(mark->identity, *job.bookmark) ||
            (locator && locator->is_visible())) return;
        const char *reason = !mark->identity.filesystem ? "Unverified bookmark" :
            job.error == ENOENT ? "Folder missing" : job.conflict || job.error == ENOTDIR || job.error == ELOOP ?
            "Folder replaced" : "Folder inaccessible";
        status = std::string(picker_text(reason)) + picker_text(". Choose a folder to repair the bookmark.");
        auto start = job.relocation_hint.empty() ? directory : job.relocation_hint;
        create_locator(std::string(reason) + " · Locate ", old, start);
        auto owner = std::static_pointer_cast<Content>(shared_from_this());
        auto &child = *locator->content_;
        child.repair_owner = owner;
        child.locating_bookmark = true;
        locator->on_close.connect([weak = child.repair_owner] {
            if (auto self = weak.lock(); self && self->io) {
                self->status.clear();
                self->update();
            }
        });
        locator->choose_directory().connect([weak = child.repair_owner, source = *mark](const std::string &path, file_version_t id) {
            if (auto self = weak.lock()) self->review_bookmark({source, {path, id}});
        });
        child.apply->set_text(picker_text("Review"));
        child.update_buttons();
        locator->show();
    }

    void change_bookmarks(Operation operation, std::string target = {}) {
        if (!io || bookmark_busy) return;
        file_version_t previous{};
        auto mark = std::find(bookmarks.begin(), bookmarks.end(), target);
        if (mark != bookmarks.end()) {
            previous = mark->identity;
            if (operation == Operation::Add)
                return review_bookmark({*mark, {directory, files->snapshot.folder.object}});
        }
        bookmark_busy = true;
        bookmark_ticks = 0;
        auto job = std::make_unique<BookmarkJob>();
        job->account = io->profile.account;
        if (operation == Operation::Rebind) job->repair = std::exchange(queued_repair, std::nullopt);
        job->operation = operation;
        job->previous = previous;
        job->displayed = files->snapshot.folder.object;
        job->path = std::move(target);
        job->folder = directory;
        job->expected = files->snapshot.folder;
        job->original = visit_locations;
        job->visit = location_visit;
        io->bookmarks(std::move(job));
        update_buttons();
    }

    void drop_location_watch() {
        if (location_watch < 0) return;
        if (auto *app = Application::instance()) app->unwatch_fd(location_watch);
        ::close(location_watch);
        location_watch = -1;
    }

    void mark_location_changed() {
        if (location_changed) return;
        location_changed = true;
        if (save) {
            cancel_replacement();
            inspection_ticks = 8;
        }
        bookmark_ticks = 12;
        update_buttons();
        update();
    }

    bool stale_location() {
        if (!location_changed && !directory.empty() && PickerIO::check_folder(directory, files->snapshot.folder))
            mark_location_changed();
        return location_changed;
    }

    void rebuild_places(const std::string &selected, bool keep_mark) {
        std::vector<ListEntry> rows;
        if (!suggested_folder.empty()) rows.push_back({suggested_folder == directory ? picker_text("New folder here") : picker_text("Moved folder"),
                                                       suggested_folder, ":folder"});
        for (const auto &[label, target] : locations) rows.push_back({picker_caption(label), target, ":folder"});
        for (const auto &entry : bookmarks) {
            using State = DirectoryBookmarks::State;
            auto prefix = entry.state == State::Unverified ? picker_text("Unverified: ") :
                          entry.state == State::Missing ? picker_text("Unavailable: ") :
                          entry.state == State::Replaced ? picker_text("Changed: ") : "★ ";
            rows.push_back({prefix + PickerBookmarkRepair::label(bookmark_labels, entry), entry.path, ":folder"});
        }
        places->set_entries(std::move(rows));
        auto mark = std::find(bookmarks.begin(), bookmarks.end(), selected);
        places->set_selected(keep_mark && mark != bookmarks.end()
            ? bookmark_offset() + int(mark - bookmarks.begin()) : place_index(selected));
    }

    void receive_bookmarks(BookmarkJob &job) {
        bookmark_busy = false;
        if (showing_recent && !busy && job.history_version && !picker_revision(*job.history_version, history_version) &&
            (!locator || !locator->is_visible())) project_current();
        drop_location_watch();
        location_watch = std::exchange(job.watch.fd, -1);
        if (location_watch >= 0) Application::instance()->watch_fd(location_watch, [weak = weak_from_this()] {
            if (auto self = weak.lock()) {
                auto *content = static_cast<Content *>(self.get());
                content->drop_location_watch();
                content->bookmark_ticks = 12;
            }
        });
        bool current = job.visit == location_visit;
        if (current) {
            if (job.changed) mark_location_changed();
            suggested_identity = job.suggested_identity;
        }
        if (visit_locations.empty()) visit_locations = job.locations;
        bookmark_error = picker_text(job.error.c_str());
        if (job.operation != Operation::Load && !busy) status = bookmark_error;
        if (locations != job.locations || (job.loaded && (bookmarks != job.entries || bookmark_labels != job.labels)) ||
            (current && suggested_folder != job.suggestion)) {
            std::string selected = places->selected() < 0 ? directory : places->item_at(places->selected()).detail;
            bool keep_mark = selected_bookmark();
            if (job.operation == Operation::Add && job.path == directory) {
                selected = job.path;
                keep_mark = true;
            }
            if (job.loaded) {
                bookmarks = std::move(job.entries);
                bookmark_labels = std::move(job.labels);
                if (job.repair && current) {
                    selected = job.repair->target.path;
                    keep_mark = true;
                }
            }
            locations = std::move(job.locations);
            if (current) suggested_folder = std::move(job.suggestion);
            rebuild_places(selected, keep_mark);
        }
        if (queued_repair) change_bookmarks(Operation::Rebind, queued_repair->source.path);
        if (job.repair && !job.loaded) bookmark_ticks = 12;
        if (job.repair && job.loaded && current && (!busy || active == Action::Refresh)) {
            const auto &target = job.repair->target;
            cancel_replacement();
            request(Action::Browse, target.path, -1, false, false, target.identity);
        }
        update_buttons();
        update();
    }

    void drop_watch() {
        if (watch < 0) return;
        if (auto *app = Application::instance()) app->unwatch_fd(watch);
        ::close(watch);
        watch = -1;
    }

    std::string destination_path() const {
        if (replacement) return replacement->path;
        auto value = path->text();
        if ((value.empty() || value.front() != '/') && !directory.empty()) value = join_path(directory, value);
        return value;
    }

    bool current_destination() const {
        return inspected && inspected_path == destination_path() && inspected_suffix == save_extension;
    }

    bool blocked_destination() const {
        return current_destination() && inspected->error && !inspected->directory_name &&
               !(selection && S_ISDIR(selection->identity.type));
    }

    bool blocked_replace() const {
        return replacement && ((current_destination() && inspected->cannot_replace) ||
                               (save_preview_open && preview.format.empty()));
    }

    void reset_destination() {
        if (io && inspection_generation && io->generation == inspection_generation) ++io->generation;
        inspection_generation = 0;
        inspected.reset();
        accessible_parent->set_visible(false);
        update_buttons();
        update();
    }

    void refresh_destination() {
        if (!save || !io || closing->phase != Phase::Browsing || renaming || (busy && active != Action::Refresh)) return;
        cancel_replacement();
        status.clear();
        reset_destination();
        if (location_changed) request(Action::Browse, directory);
        else if (!directory.empty()) request(Action::Refresh, directory);
        else inspect_destination();
    }

    // A save can lose the last block or inode after a successful preview.
    // Bind only the volume result to the visible name (Keep both may have
    // checked a generated sibling). The next probe replaces this warning.
    void capacity_failed(const PickerDestination &result) {
        auto name = destination_path();
        if (result.folder.empty() || parent_dir(name) != result.folder) {
            status = result.space_error();
            return;
        }
        status.clear();
        inspected_path = std::move(name);
        inspected_suffix = save_extension;
        auto &failed = inspected.emplace();
        static_cast<PickerCapacity &>(failed) = result;
        failed.folder = result.folder;
        failed.identity = result.identity;
        failed.error = ENOSPC;
        accessible_parent->set_visible(false);
        inspection_ticks = 8;
        update_buttons();
    }

    // Like previews, advisory checks borrow the idle worker. Navigation,
    // filtering and explicit saves always supersede a pending inspection.
    bool inspect_destination() {
        if (inspection_generation == io->generation && inspection_generation) return true;
        if (preview_generation && preview_generation == io->generation) return false;
        auto target = destination_path();
        if (target.empty()) return false;
        if (current_destination() && ++inspection_ticks < 8) return false;
        auto job = std::make_unique<PickerIO::Job>();
        job->action = Action::InspectDestination;
        job->revision = location_visit;
        job->target = target;
        job->save_extension = save_extension;
        job->destination.requirements = save_requirements;
        auto folder = parent_dir(target);
        if (replacement) {
            job->save_preview = true;
            job->checked = replacement->approved.file;
            job->parent = replacement->approved.parent;
        } else if (folder == directory) job->parent = files->snapshot.folder;
        else if (inspected && inspected->folder == folder) job->parent = inspected->identity;
        if (!current_destination()) reset_destination();
        inspected_path = target;
        inspected_suffix = save_extension;
        io->request(std::move(job));
        inspection_generation = io->generation;
        return true;
    }

    void receive_destination(PickerIO::Job &job) {
        if (job.generation != inspection_generation) return;
        inspection_generation = 0;
        if (job.revision != location_visit || inspected_path != destination_path() || inspected_suffix != save_extension) return;
        inspection_ticks = 0;
        auto &result = job.destination;
        if (job.error) result.error = job.error;
        if (replacement && job.checked && (job.conflict || result.error == EAGAIN)) return save_target_changed();
        if (result.folder == directory && !job.parent.same_revision(files->snapshot.folder)) return;
        if (!result.error && PickerIO::check_folder(result.folder, result.identity, true)) {
            result.error = EAGAIN;
            result.available.reset();
            result.available_files.reset();
        }
        // Keep the original pin even after a failed probe of a typed path.
        if (result.error && job.parent.type) result.identity = job.parent;
        if (result.error == EAGAIN && result.folder == directory) dirty = true;
        inspected = std::move(result);
        accessible_parent->set_visible(!inspected->ancestor.empty());
        update_buttons();
        update();
    }

    void refresh() {
        if (!io || closing->phase != Phase::Browsing) return;
        if (reveal->batch) {
            if (!reveal->batch->done) reveal->display();
            return;
        }
        if (clipboard->is_visible()) { current_paste(); return; }
        if (copy_panel->is_visible() || draft_review->is_visible() || exporter->is_visible() || rename_review->is_visible() || append_review->is_visible()) return;
        if (bookmark_review->is_visible() || (locator && locator->is_visible() && locator->content_->locating_bookmark)) return;
        if (!bookmark_busy && ++bookmark_ticks >= 12) change_bookmarks(Operation::Load);
        if (showing_recent) {
            sync_preview(++preview_ticks >= 8);
            return;
        }
        if (io && retry) {
            io->request(std::move(retry));
            return;
        }
        if (!io || busy || renaming || filter_pending || searching) return;
        if (save && (!dirty || location_changed || directory.empty()) && inspect_destination()) return;
        if (location_changed || directory.empty()) return;
        // Coalesce event bursts and periodically reconcile missed notifications.
        if (!dirty && ++ticks < (watch < 0 ? 8 : 60)) {
            sync_preview(++preview_ticks >= 8);
            return;
        }
        dirty = false;
        ticks = 0;
        request(Action::Refresh, directory);
    }

    void remember_position() {
        if (accepted_position) {
            io->remember_position(active_filter, std::move(*accepted_position));
            accepted_position.reset();
            return;
        }
        if (!io || showing_recent || directory.empty() || !files->snapshot.rows) return;
        PickerPosition pos{directory, files->snapshot.folder, {}, {}};
        if (!tree_search() && !filter_pending) {
            pos.top = PickerPosition::cursor(files->choice(files->first_visible()));
            pos.focus = PickerPosition::cursor(files->choice(files->selected()));
        }
        io->remember_position(active_filter, std::move(pos));
    }

    bool request_close() {
        if (copy_panel->is_visible()) {
            dismiss_working_copy();
            return false;
        }
        reveal->dismiss();
        dismiss_paste();
        if (append_review->is_visible()) {
            dismiss_append();
            return false;
        }
        if (exporter->is_visible()) {
            dismiss_export();
            return false;
        }
        if (draft_review->is_visible()) {
            dismiss_draft();
            return false;
        }
        if (set_review->is_visible()) {
            dismiss_set_review();
            return false;
        }
        if (closing->phase == Phase::Closing) {
            closing->phase = Phase::Closed;
            return true;
        }
        if (closing->phase != Phase::Browsing) return false;
        if (!io) {
            closing->phase = Phase::Closed;
            return true;
        }
        if (locator && locator->is_visible()) {
            close_after_locator = true;
            locator->close();
            if (locator->is_visible()) return false;
            close_after_locator = false;
        }
        remember_position();
        drop_watch();
        closing->accepting = bool(deliver);
        closing->display(Phase::Writing);
        picker.set_root_widget(closing);
        io->finish();
        return false;
    }

    void retry_close() {
        if (!io || closing->phase != Phase::Review) return;
        closing->display(Phase::Writing);
        if (retiring_draft) {
            retire_draft();
            return;
        }
        io->finish(!view_error.empty(), !recent_error.empty());
    }

    void retire_draft() {
        retiring_draft = true;
        io->queue_draft(std::make_unique<PickerDraft>());
        io->finish();
    }

    void stay_open() {
        if (!io || closing->phase != Phase::Review) return;
        resume_browsing();
    }

    void resume_browsing() {
        if (auto owner = repair_owner.lock()) owner->close_after_locator = false;
        if (submitted_open) io->withdraw_selection();
        submitted_open = false;
        approved.reset();
        deliver = {};
        final_check.reset();
        checking_final = 0;
        closing->phase = Phase::Browsing;
        if (retiring_draft) {
            retiring_draft = false;
            save_draft();
        }
        picker.set_root_widget(picker.content_);
        retry.reset();
        busy = searching = filter_pending = false;
        folder_name->set_enabled(true);
        pending_cursor = -1;
        pending_parent.clear();
        clear_preview();
        update_buttons();
        update_collection_buttons();
        path->set_focus();
        if (directory.empty()) request(Action::Initial, initial_path);
        else if (showing_recent) project_current();
        else request(Action::Refresh, directory);
    }

    void finish_close() {
        if (closing->phase == Phase::Writing) {
            if (!view_error.empty() || !recent_error.empty() || (retiring_draft && !draft_error.empty())) {
                closing->settings = retiring_draft ? draft_error : view_error;
                closing->history = recent_error;
                closing->display(Phase::Review);
                return;
            }
            // Don't record an open if the user stays after a settings error.
            // Once submitted, only the worker's original queue head is retried.
            if (approved) {
                submitted_open = true;
                io->finish(false, false, std::exchange(approved, std::nullopt));
                return;
            }
            // Only a completed open or deliberate close consumes this window's
            // draft. Staying after a settings/history failure must keep it.
            if (draft_active && !retiring_draft) {
                retire_draft();
                return;
            }
        }
        // Settings writes and their retry dialog can outlive the original
        // check. Revalidate the exact token (including absence) on the worker.
        if (final_check) {
            io->request(std::move(final_check));
            checking_final = io->generation;
            return;
        }
        auto keep_alive = picker.weak_from_this().lock();
        auto result = std::move(deliver);
        closing->phase = Phase::Closing;
        picker.close();
        if (auto owner = repair_owner.lock(); owner && owner->io && owner->close_after_locator) {
            owner->close_after_locator = false;
            owner->picker.close();
        }
        if (result && closing->phase == Phase::Closed) result();
    }

    void stop() {
        reveal->dismiss();
        if (region_connection)
            ThemeManager::instance().region_changed.disconnect(std::exchange(region_connection, 0));
        dismiss_paste();
        if (!io) return;
        draft_review->offer.reset();
        if (locator && locator->is_visible()) locator->close();
        if (closing->phase == Phase::Browsing) remember_position();
        drop_location_watch();
        drop_watch();
        if (auto *app = Application::instance()) {
            app->cancel_timer(timer);
            app->unwatch_fd(io->fd);
        }
        std::swap(io->discarded, files->snapshot);
        clear_choices();
        files->set_selected(-1);
        io->stop(closing->phase == Phase::Closed);
        io.reset();
    }

    void invalidate_request() {
        if (!io || (busy && active == Action::Create)) return;
        if (busy && active != Action::Refresh) {
            retry.reset();
            ++io->generation;
            busy = false;
            pending_cursor = -1;
            update_buttons();
            update_collection_buttons();
        }
        pending_parent.clear();
        status.clear();
        update();
    }

    void request(Action action, std::string target, int destination = -1, bool from_list = false,
                 bool open_after_collect = false, std::optional<file_version_t> bookmark = {},
                 Tree::Operation operation = Tree::Operation::Review, SaveChoice choice = SaveChoice::Inspect,
                 std::optional<PickerIdentity> ancestor = {}) {
        if (!io || copy_panel->is_visible() || clipboard->is_visible() || append_review->is_visible() || closing->phase != Phase::Browsing ||
            (busy && active == Action::Create)) return;
        if (action == Action::Save && stale_location()) {
            // Enter can still navigate to an explicitly typed directory, but
            // it cannot approve a file, even through an absolute path.
            if (choice != SaveChoice::Inspect || from_list) return;
            action = Action::Browse;
        }
        cancel_rename();
        if ((action == Action::Browse && !bookmark) || action == Action::Create) {
            if (collected->is_visible()) show_collection(false);
            cancel_replacement();
            clear_preview();
        }
        if (showing_recent && action == Action::Browse && !bookmark) show_recent(false);
        if (searching) {
            searching = false;
            search_info.clear();
            dirty = true;
        }
        retry.reset();
        if (busy && active == Action::Refresh && action != Action::Refresh) dirty = true;
        active = action;
        selected_request = from_list;
        busy = true;
        pending_cursor = destination;
        update_buttons();
        if (target != pending_parent) pending_parent.clear();
        if (action != Action::Refresh) {
            refresh_error = false;
            status = action == Action::Create ? (operation == Tree::Operation::Review ? picker_text("Checking folders…") :
                     operation == Tree::Operation::Undo ? picker_text("Undoing folders…") : picker_text("Preparing folders…")) :
                     action == Action::Initial || action == Action::Browse ? picker_text("Reading folder…") : picker_text("Checking path…");
        }
        auto job = std::make_unique<PickerIO::Job>();
        job->action = action;
        job->rescan = ancestor;
        job->bookmark = bookmark;
        if (bookmark) job->places = locations;
        if (action == Action::Initial && target.empty()) {
            job->filter_key = filter_key;
            job->filter_ids = filter_ids;
        }
        job->target = std::move(target);
        if (from_list || action == Action::Refresh || action == Action::Create ||
            parent_dir(job->target) == directory) job->parent = files->snapshot.folder;
        if (action == Action::Refresh) projection(*job, true);
        if (from_list) {
            job->expected = selection;
            if (selection->location) job->parent = selection->location->parent;
        }
        job->open_after_collect = open_after_collect;
        if (action == Action::Create) {
            folder_name->set_enabled(false);
            job->tree_operation = operation;
            if (operation == Tree::Operation::Review) job->tree.input = folder_name->text();
            else job->tree = *folder_plan;
        }
        if (action == Action::Save) {
            job->save_input = path->text();
            job->destination.requirements = save_requirements;
            if (!job->parent.type && current_destination() && inspected->folder == parent_dir(job->target))
                job->parent = inspected->identity;
            if (choice != SaveChoice::Inspect) {
                job->save_choice = choice;
                if (choice == SaveChoice::KeepBoth) status = picker_text("Finding copy…");
                job->target = replacement->path;
                job->checked = replacement->approved.file;
                job->parent = replacement->approved.parent;
            } else job->save_extension = save_extension;
        }
        io->request(std::move(job));
        update();
    }

    bool can_undo_folder() const {
        return folder_plan && folder_plan->owns_entries() && folder_plan->input == folder_name->text();
    }

    bool reviewed_folder() const {
        return folder_step != FolderStep::Review && folder_plan && folder_plan->input == folder_name->text();
    }

    void update_create_label() {
        if (renaming) return;
        rename_button->set_text(pending_rename ? picker_text("Recover (F2)") : can_undo_folder() ? picker_text("Undo folders") : picker_text("Rename (F2)"));
        create->set_text(!reviewed_folder() ? picker_text("Preview path") : folder_step == FolderStep::Retry ? picker_text("Retry") :
                         folder_plan->complete() ? picker_text("Open folder") : picker_text("Create path"));
    }

    void make_folder(bool undo = false) {
        if (renaming || showing_recent || directory.empty() || (busy && active != Action::Refresh)) return;
        auto operation = undo ? Tree::Operation::Undo :
            reviewed_folder() ? Tree::Operation::Apply : Tree::Operation::Review;
        request(Action::Create, directory, -1, false, false, {}, operation);
    }

    void cancel_rename() {
        if (!renaming) return;
        renaming.reset();
        new_name->set_visible(false);
        folder_name->set_visible(true);
        update_create_label();
        status.clear();
        update();
    }

    void resolve_rename(Rename::Request action) {
        if (!pending_rename || !io || (busy && active != Action::Refresh) || closing->phase != Phase::Browsing) return;
        auto job = std::make_unique<PickerIO::Job>();
        job->pending_rename = pending_rename;
        job->rename_request = action;
        job->action = active = Action::Rename;
        job->revision = ++revision;
        cancel_replacement();
        clear_preview();
        retry.reset();
        busy = true;
        status = picker_text("Checking rename…");
        io->request(std::move(job));
        update();
    }

    void review_rename() {
        const auto &item = *pending_rename;
        bool installed = item.state == Rename::State::Installed;
        bool original = item.state == Rename::State::Original;
        auto action = installed ? Rename::Request::Sync : original ? Rename::Request::Retry : Rename::Request::Inspect;
        rename_review->present(installed ? picker_text("Renamed · folder sync pending") : original ? picker_text("Rename not applied") :
                               picker_text("Rename unresolved · folder or entries changed"),
            item.directory + "\n" + item.from + " → " + item.to,
            installed ? picker_text("Sync only") : original ? picker_text("Retry rename") : picker_text("Check again"),
            [this, action] { resolve_rename(action); }, picker_text("Forget record"), [this] { resolve_rename(Rename::Request::Forget); });
    }

    void commit_rename() {
        if (!io || !renaming || busy) return;
        if (files->choice(files->selected()) != renaming) {
            cancel_rename();
            status = picker_text("Selection changed. Choose the item again.");
            return;
        }
        auto job = std::make_unique<PickerIO::Job>();
        job->target = directory;
        job->parent = rename_parent;
        job->expected = *renaming;
        job->folder_name = new_name->text();
        if (int error = PickerIO::validate_name(*job)) {
            status = error == ENAMETOOLONG ? picker_text("Name or path too long.") : picker_text("Enter a single file or folder name.");
            new_name->set_focus();
            update();
            return;
        }
        if (job->folder_name == renaming->entry.title) {
            cancel_rename();
            files->set_focus();
            return;
        }
        job->action = active = Action::Rename;
        cancel_rename();
        clear_preview();
        clear_choices();
        selection.reset();
        files->set_selected(-1);
        files->set_focus();
        path->set_text(join_path(directory, draft));
        conflict = busy = dirty = true;
        refresh_error = false;
        job->revision = ++revision;
        status = picker_text("Renaming…");
        io->request(std::move(job));
        update();
    }

    void confirm_save(SaveChoice choice) {
        if (!save || !replacement || conflict || (busy && active != Action::Refresh)) return;
        if (blocked_destination()) return;
        if (path->text() != replacement_input) return cancel_replacement();
        if (choice == SaveChoice::Replace && blocked_replace()) return;
        request(Action::Save, replacement->path, -1, false, false, {}, Tree::Operation::Review, choice);
    }

    void submit() {
        // Enter in the path field or a repeated row activation is not consent.
        if (replacement) return;
        if (renaming || (busy && active == Action::Rename)) return;
        if (busy && active == Action::Save) return;
        if (files->multiple_) {
            if (!collection.empty()) verify_collection(false);
            else if (!collected->is_visible()) collect_selection(true);
            return;
        }
        if (showing_recent && (busy || (!selection && choices.empty()))) return;
        if (conflict || ((filter_pending || (searching && !files->item_count())) &&
                         (selection || !choices.empty()))) return;
        if (selection) {
            if (!on_directory.is_empty() && !S_ISDIR(selection->identity.type)) {
                status = picker_text("Select a folder.");
                return update();
            }
            auto action = selection->entry.icon == ":folder" ? Action::Browse : save ? Action::Save : Action::Open;
            request(action, selection->location ? selection->location->path :
                    join_path(directory, selection->entry.title), -1, true);
            return;
        }
        auto value = path->text();
        if (value.empty()) return;
        if (value.front() != '/' && !directory.empty()) value = join_path(directory, value);
        request(!on_directory.is_empty() ? Action::Browse : save ? Action::Save : Action::Open, std::move(value));
    }

    static bool notified(int fd) {
        pollfd event{fd, POLLIN, 0};
        return fd >= 0 && poll(&event, 1, 0) != 0;
    }

    void accept(const PickerIO::Job &job) {
        if (repair_source) {
            finish_repair({job.target, {*job.checked, job.parent}}, false);
            return;
        }
        bool multiple = job.action == Action::VerifyCollection;
        if ((multiple || job.action == Action::Open) && job.recent_epoch) {
            RecentEdit batch{RecentEdit::Add, {}, *job.recent_epoch};
            auto append = [&](const std::string &name, const DocumentVersion &version) {
                const auto &[id, parent] = version;
                auto item = RecentDocument::capture(name, id, parent);
                if (item.recordable()) batch.items.push_back(std::move(item));
            };
            if (multiple) {
                for (const auto &doc : job.documents) {
                    if (batch.items.size() == recent_limit) break;
                    append(doc.path, doc.approved);
                }
            } else append(job.target, {*job.checked, job.parent});
            if (!batch.items.empty()) approved = std::move(batch);
        }
        // Typed paths, recent items and recursive hits can be outside the
        // listing. Reordering a basket, however, must not redirect browsing.
        if (!multiple) {
            auto parent = parent_dir(job.target);
            PickerPosition pos{parent, job.parent, {}, {}};
            if (parent == directory && !showing_recent && !tree_search() && files->snapshot.folder == job.parent)
                pos.top = PickerPosition::cursor(files->choice(files->first_visible()));
            if (job.checked) pos.focus = PickerPosition::cursor(*job.checked, job.target.substr(job.target.rfind('/') + 1));
            accepted_position = std::move(pos);
        }
        if (multiple || job.verified_open) {
            final_check = std::make_unique<PickerIO::Job>();
            final_check->action = Action::VerifyCollection;
            final_check->project = job.project;
            if (multiple) final_check->documents = job.documents;
            else final_check->documents.push_back({job.target, {*job.checked, job.parent}});
        }
        if (multiple) deliver = [this, paths = job.paths] { picker.on_paths(paths); };
        else {
            SaveTarget target{job.target, job.parent.object, std::nullopt};
            if (job.checked) target.version = job.checked->object;
            if (job.action == Action::Save) {
                final_check = std::make_unique<PickerIO::Job>();
                final_check->destination.requirements = job.destination.requirements;
                final_check->action = Action::Save;
                final_check->save_choice = SaveChoice::Recheck;
                final_check->target = job.target;
                final_check->parent = job.parent;
                final_check->checked = job.checked;
            }
            deliver = [this, target = std::move(target), saving = job.action == Action::Save, verified = job.verified_open]() mutable {
                if (verified && !picker.on_paths.is_empty()) {
                    picker.on_paths({{target.path, *target.version, target.parent}});
                    return;
                }
                if (saving && !on_save.is_empty()) {
                    target.available_bytes = final_available;
                    on_save(target);
                }
                picker.on_path(target.path);
            };
        }
        picker.close();
    }

    void receive_collection(PickerIO::Job &job) {
        busy = false;
        update_collection_buttons();
        if (job.error) {
            if (job.relocation) {
                cancel_move();
                status = picker_text("Cannot verify moved files. Relocate again.");
                return;
            }
            status = picker_error(job.error);
            return;
        }
        if (job.accepted) {
            accept(job);
            return;
        }
        int first = -1;
        if (job.relocation) {
            if (!relocation) return;
            if (!reviewing_move()) {
                relocation = std::move(job.relocation);
                for (size_t i = 0; i < collection.size(); ++i) {
                    collection[i].issue = std::move(job.issues[i]);
                    if (first < 0 && relocation->rows[i].label) first = int(i);
                }
                status = first < 0 ? picker_text("No affected documents under this base.") : picker_text("Review matches. Include changed files individually.");
                refresh_collection(first);
                return;
            }
            for (size_t i = 0; i < collection.size(); ++i) {
                if (!relocation->rows[i].selected) continue;
                collection[i].document = std::move(job.documents[i]);
                job.issues[i] = {};
            }
            relocation.reset();
        }
        for (size_t i = 0; i < collection.size(); ++i) {
            collection[i].issue = std::move(job.issues[i]);
            if (first < 0 && collection[i].issue.reason) first = int(i);
        }
        status = job.relocation ? picker_text("List repaired. Use Update to save changes.") :
                 first >= 0 ? picker_text("Review or remove the marked documents.") : picker_text("Documents checked. Ready to open.");
        refresh_collection(first < 0 ? collected->selected() : first);
        if (first >= 0 && !collected->is_visible()) show_collection(true);
    }

    // Refreshes carry only a selection hint, never mutation arguments.
    std::unique_ptr<PickerIO::Job> rename_refresh(PickerIO::Job &job) {
        auto scan = std::make_unique<PickerIO::Job>();
        scan->action = active = Action::Refresh;
        scan->target = directory;
        scan->parent = job.parent;
        projection(*scan, false);
        scan->publication = job.publication;
        scan->restore = std::move(job.restore);
        busy = true;
        return scan;
    }

    void retarget_collection(const PickerIO::Job &job) {
        Rename::Intent item{job.target, job.expected->entry.title, job.folder_name, job.parent, job.expected->identity};
        bool changed = false;
        for (auto &entry : collection) {
            auto &doc = entry.document;
            auto next = item.destination(doc);
            if (next.empty()) continue;
            if (next.size() >= 256 || contains_document(next)) {
                entry.issue = {picker_text("Review renamed path"), {}};
            } else {
                doc.path = std::move(next);
                // Preserve the approved file and parent revisions. Descendants
                // still have to pass the normal per-document open checks.
                entry.issue = S_ISDIR(job.expected->identity.type) ? CollectionIssue{picker_text("Recheck moved file"), {}} : CollectionIssue{};
            }
            changed = true;
        }
        if (changed) {
            relocation.reset();
            refresh_collection(collected->selected());
        }
    }

    void receive_rename(PickerIO::Job &job) {
        using Publication = PickerIO::Publication;
        busy = false;
        pending_rename = std::move(job.pending_rename);
        update_create_label();
        if (pending_rename && (job.publication == Publication::Uncertain || job.publication == Publication::Unpublished)) {
            status = pending_rename->state == Rename::State::Original ? picker_text("Rename not applied · F2 to retry.") :
                     pending_rename->state == Rename::State::Installed ? picker_text("Renamed · F2 to sync.") : picker_text("Rename unresolved · F2 to review.");
            if (job.rename_request == Rename::Request::Inspect) review_rename();
        } else if (job.rename_request == Rename::Request::Forget && !job.error) {
            status = picker_text("Rename record removed. Files unchanged.");
        } else if (job.publication == Publication::Unpublished) {
            switch (job.error) {
                case EEXIST: status = picker_text("Name already in use."); break;
                case EINVAL: status = picker_text("Enter a single file or folder name."); break;
                case ENAMETOOLONG: status = picker_text("Name or path too long."); break;
                case ENOTSUP: status = picker_text("Rename requires versioned, non-link entries."); break;
                case EACCES: case EPERM: status = picker_text("Permission denied."); break;
                case EROFS: status = picker_text("Read-only file system."); break;
                case ENOENT: case ELOOP: case ENOTDIR: case EAGAIN:
                    status = picker_text("Item or folder changed. Select again."); break;
                default: status = picker_error(job.error); break;
            }
        } else {
            retarget_collection(job);
            status = pending_rename ? picker_text("Renamed · F2 to finish recovery.") : "";
            if (job.revision != revision) {
                // A newer query or sort takes precedence over revealing the item.
                filter_pending = false;
                request(Action::Refresh, directory);
                return;
            }
            // Reveal a renamed file even if its suffix, prefix or search
            // match changed. These temporary overrides do not edit preferences.
            auto key = picker_key(job.folder_name);
            if (key.front() == '.') hidden->set_checked(true);
            if (tree_search() || (S_ISREG(job.expected->identity.type) && key.find(query) == key.npos)) {
                query.clear();
                search->set_text({});
                files->snapshot.results.clear();
            }
            if (S_ISREG(job.expected->identity.type)) {
                auto type = static_cast<size_t>(types->selected());
                if (type < filters.size() && !filters[type].matches_extension(key)) {
                    types->set_selected(int(filters.size()));
                    active_filter = "all";
                }
            }
            // Only a read-only refresh is eligible for retry after this point.
            job.restore = std::move(job.expected);
            job.restore->entry.title = std::move(job.folder_name);
            if (job.target != directory || !(job.parent == files->snapshot.folder)) {
                auto browse = std::make_unique<PickerIO::Job>();
                browse->action = active = Action::Browse;
                browse->target = job.target;
                browse->rescan = job.parent;
                browse->parent = job.parent;
                browse->restore = std::move(job.restore);
                browse->publication = job.publication;
                pending_cursor = -1;
                busy = true;
                io->request(std::move(browse));
                return;
            }
            clear_choices();
            selection.reset();
            conflict = true;
            files->set_selected(-1);
            pending_view.reset();
            files->snapshot.visible.clear();
            files->update();
            dirty = filter_pending = false;
            io->request(rename_refresh(job));
            return;
        }
        if (filter_pending) project_current();
    }

    void receive() {
        if (!io) return;
        std::unique_ptr<BookmarkJob> marks;
        ProfileIO::Entries view;
        std::optional<PickerSaveResult> result, recent_save;
        std::unique_ptr<CollectionEdit> sets;
        bool finished = false;
        std::unique_ptr<PickerDraft> snapshot;
        PickerIO::Presentation presentation;
        auto job = io->take(marks, sets, snapshot, view, finished, result, recent_save, presentation);
        if (reveal->batch && reveal->batch->done) reveal->display();
        if (presentation.zone && presentation.revision == presentation_region->revision) {
            files->zone = std::move(presentation.zone);
            files->update();
            update();
        }
        // The worker may have finished before a language change. Resolve
        // retained diagnostics on delivery, without invalidating the job.
        if (job) {
            job->failure = picker_message(job->failure);
            job->preview.format = picker_message(job->preview.format);
            for (auto &issue : job->issues) issue.reason = picker_literal(issue.reason);
            for (auto &row : job->skipped_files) row.title = picker_message(row.title);
            if (job->relocation) for (auto &row : job->relocation->rows) row.label = picker_literal(row.label);
        }
        if (marks) marks->error = picker_message(marks->error);
        if (sets) translate_edit(*sets);
        if (snapshot) {
            for (auto &note : snapshot->notes) note = picker_message(note);
            draft_error.clear();
            if (snapshot->error) {
                draft_error = retiring_draft ? picker_text("Draft cleanup failed") : snapshot->scan ? picker_text("Drafts unavailable") :
                              snapshot->documents.empty() ? picker_text("Draft not removed") : picker_text("Draft not saved");
                draft_error += snapshot->error == ENOSPC ? picker_text(": disk full") :
                               snapshot->error == EACCES ? picker_text(": profile unavailable") :
                               std::string(": ") + picker_error(snapshot->error);
                draft_error += picker_text(" · F5 retry");
            } else if (snapshot->scan) {
                if (files->multiple_ && !draft_active && snapshot->lease) {
                    draft_review->offer = std::move(snapshot);
                    update_collection_buttons();
                }
            } else if (snapshot->documents.empty() && collection.empty() && closing->phase == Phase::Browsing) {
                draft_active = false;
                resume_folder.clear();
                scan_drafts();
            }
            update();
        }
        if (sets) receive_sets(*sets);
        if (recent_save) {
            switch (recent_save->state) {
                case ProfileSave::Saved: recent_error.clear(); break;
                case ProfileSave::PublishedUnsynced: recent_error = picker_text("History applied; disk sync failed"); break;
                case ProfileSave::Indeterminate: recent_error = picker_text("History save uncertain"); break;
                case ProfileSave::Conflict: recent_error = picker_text("History changed elsewhere"); break;
                case ProfileSave::Failed: recent_error = picker_text("History not saved"); break;
            }
            if (recent_save->recovery && recent_save->state == ProfileSave::Failed)
                recent_error = picker_text("History recovery failed; opens won't be recorded");
            if (!recent_error.empty()) {
                if (recent_save->error == ENOSPC) recent_error += picker_text(": disk full");
                else if (recent_save->error == EACCES) recent_error += picker_text(": permission denied");
                recent_error += picker_text(" · F5 retry");
            }
            update();
        }
        if (result) {
            switch (result->state) {
                case ProfileSave::Saved: view_error.clear(); break;
                case ProfileSave::PublishedUnsynced: view_error = picker_text("Settings sync failed"); break;
                case ProfileSave::Indeterminate: view_error = picker_text("Settings save uncertain"); break;
                case ProfileSave::Conflict: view_error = picker_text("Settings changed elsewhere"); break;
                case ProfileSave::Failed: view_error = picker_text("Settings not saved"); break;
            }
            if (result->recovery && result->state == ProfileSave::Failed) view_error = picker_text("Settings recovery failed");
            if (!view_error.empty()) {
                if (result->error == ENOSPC) view_error += picker_text(": disk full");
                else if (result->error == EIO) view_error += picker_text(": I/O error");
                else if (result->error) view_error += std::string(": ") + picker_error(result->error);
                view_error += picker_text(" · F5 retry");
            }
            update();
        }
        if (!view.empty()) restore_view(view);
        if (marks) receive_bookmarks(*marks);
        if (closing->phase != Phase::Browsing) {
            if (checking_final) {
                if (!job || job->generation != checking_final) return;
                checking_final = 0;
                if (job->action != Action::Save) {
                    bool valid = job->accepted;
                    if (job->action == Action::CheckDirectory)
                        valid = !PickerIO::check_folder(job->target, job->parent);
                    else if (valid && job->documents.size() == 1) {
                        const auto &doc = job->documents.front();
                        valid = !PickerIO::check_selection(doc.path, doc.approved.parent, doc.approved.file, true);
                    }
                    if (job->error || !valid) {
                        resume_browsing();
                        status = picker_text("Item or folder changed. Select again.");
                        update();
                    } else finish_close();
                    return;
                }
                if (stale_location()) job->error = EAGAIN;
                else if (!job->error) job->error = PickerIO::validate(*job);
                if (job->error) {
                    resume_browsing();
                    cancel_replacement();
                    inspection_ticks = 8;
                    if (job->error == ENOSPC) capacity_failed(job->destination);
                    else status = job->error == EEXIST ? picker_text("Name taken. Choose another name.") :
                             job->error == EROFS ? picker_text("Read-only file system.") :
                             job->error == EOVERFLOW ? picker_text("Space requirement too large.") :
                             job->error == EACCES || job->error == EPERM ? picker_text("Permission denied.") :
                             picker_text("Destination changed. Check the name and folder.");
                    update();
                } else {
                    final_available = job->destination.available;
                    finish_close();
                }
                return;
            }
            if (job) io->retire(std::move(job));
            if (finished || (closing->phase == Phase::Leaving && !retiring_draft)) finish_close();
            return;
        }
        if (!job) return;
        if (job->generation != io->generation) {
            io->retire(std::move(job));
            return;
        }
        if (job->working_copy) return receive_working_copy(*job);
        if (job->clipboard_export) {
            receive_copy(*job);
            io->retire(std::move(job));
            return;
        }
        if (job->action == Action::InspectDestination) return receive_destination(*job);
        if (job->action == Action::Paste && !job->error && job->rescan && clipboard->is_visible()) {
            // A dropped folder (or an existing Save target's parent) was
            // scanned under its original identity. Commit like Browse so the
            // watch, history, draft and destination checks all move together.
            busy = false;
            dismiss_paste();
            if (collected->is_visible()) show_collection(false);
            if (showing_recent) {
                showing_recent = false;
                reset_recent();
                recent_controls(false);
            }
            cancel_replacement();
            clear_preview();
            pending_cursor = -1;
            job->action = active = Action::Browse;
        } else if (clipboard->is_visible() && (job->action == Action::Paste || job->action == Action::Open ||
                                             (job->action == Action::VerifyCollection && job->project))) {
            receive_paste(*job);
            if (io) io->retire(std::move(job));
            return;
        }
        if (job->action == Action::Rename) {
            receive_rename(*job);
            io->retire(std::move(job));
            update();
            return;
        }
        if (job->action == Action::Initial) {
            pending_export = job->pending_export;
            pending_copy = job->pending_copy;
            working_copy->set_text(picker_text(pending_copy ? "Recover copy…" : "Working copy…"));
            update_collection_buttons();
        }
        if (job->action == Action::Initial && job->pending_rename) {
            pending_rename = std::move(job->pending_rename);
            update_create_label();
        }
        if (job->action == Action::Preview) {
            if (preview_generation != job->generation || !preview_target) return;
            preview_generation = 0;
            if (job->save_preview && (!save_preview_open || !replacement || job->save_input != path->text() ||
                job->save_extension != save_extension || job->target != replacement->path ||
                !job->parent.same_revision(replacement->approved.parent) ||
                !job->checked->same_revision(replacement->approved.file))) return cancel_replacement();
            // The path may have been replaced while the decoded sample waited in the mailbox.
            if (int changed = PickerIO::validate(*job)) job->error = changed;
            if (job->conflict || job->error == EAGAIN || job->error == ENOENT) {
                if (job->save_preview) return save_target_changed();
                selection_conflict();
                dirty = true;
                if (showing_recent) project_current();
            } else if (job->error) {
                current_match = requested_match = 0;
                bool denied = job->error == EACCES || job->error == EPERM;
                preview = {job->save_preview && denied ? picker_text("No permission to read this file.") :
                           PickerIO::document_error(job->error), {}};
            } else if (!job->review_only) preview = std::move(job->preview);
            else current_match = requested_match;
            bool ambiguous = preview.alternative != DocumentPreview::Encoding::Auto;
            if (ambiguous) preview_encoding->set_text(std::string(picker_text("Try ")) + DocumentPreview::name(preview.alternative));
            preview_encoding->set_visible(ambiguous);
            if (job->save_preview) update_buttons();
            update();
            return;
        }
        if (job->append_catalogue) {
            receive_append(*job);
            return;
        }
        if (job->export_plan) {
            busy = false;
            pending_export = job->pending_export;
            if (!job->error && (job->export_plan->request == PickerExportPlan::Review ||
                (job->export_plan->request == PickerExportPlan::Preview && job->export_plan->source.from_collection)))
                exporter->documents = std::move(job->documents);
            exporter->receive(std::move(*job->export_plan), job->error, job->issues, pending_export);
            auto *focus = picker.focused_widget();
            if (!focus || focus->parent() != exporter.get() || !focus->is_enabled()) {
                if (exporter->target->is_enabled()) exporter->target->set_focus();
                else exporter->cancel->set_focus();
            }
            update_collection_buttons();
            return;
        }
        if (job->action == Action::VerifyCollection) {
            receive_collection(*job);
            update();
            return;
        }
        if (job->action == Action::Collect && !job->documents.empty() && !job->error) {
            busy = false;
            if (contains_document(job->documents.front().path)) {
                status = picker_text("Document already collected.");
                update_collection_buttons();
            } else if (append_documents(job->documents) && job->open_after_collect) verify_collection(false);
            update_collection_buttons();
            update();
            return;
        }
        if (job->action == Action::Recent) {
            busy = false;
            history_version = job->history_version;
            history_review = std::move(job->history_review);
            if (job->error) history_review.reset();
            if (history_review) {
                const auto &source = history_review->move.source;
                history_base->set_text(source.empty() ? history_review->common_base() : source);
            }
            history_controls();
            repair_history->set_enabled(!job->error && job->remember);
            if (!job->error) displayed_epoch = job->displayed_epoch;
            // Allow opting out even while a previous edit is awaiting retry.
            remember->set_enabled(!job->error || (!recent_error.empty() && job->remember));
            remember->set_checked(job->remember);
            clear_recent->set_enabled(!job->error && job->remember);
            status = job->error ? (recent_error.empty() ? picker_text("Cannot read recent documents.") :
                                   picker_text("History changes pending.")) : job->failure;
            if (!job->error) files->snapshot.results.swap(job->snapshot.results);
            translate_history();
            search_info = !job->remember ? picker_text("History is off.") : files->item_count() ?
                picker_text("Select a document to preview it.") : picker_text("No matching recent documents.");
            if (history_review) search_info = history_review->move.rows.empty() ?
                picker_text("Check the old base above, then choose the new folder.") : picker_text("Include repairs or open a verified file.");
            if (!job->error && job->repaired) {
                if (job->selected >= 0) files->set_selected(job->selected, true);
                else search_info = picker_text("History updated. Document hidden by filters.");
            }
            if (auto *focus = picker.focused_widget(); focus && (!focus->is_visible() || !focus->is_enabled()))
                files->set_focus();
            files->update();
            io->retire(std::move(job));
            update();
            return;
        }
        capture_focus();
        if (job->action == Action::Search || job->action == Action::SortSearch) {
            if (dirty || notified(watch)) {
                dirty = true;
                searching = false;
                ++io->generation;
            } else publish_search(*job);
            io->retire(std::move(job));
            update();
            return;
        }
        if (job->action == Action::Filter) {
            if (job->snapshot.rows == files->snapshot.rows && job->revision == revision) {
                if (dirty || notified(watch)) {
                    dirty = true;
                    filter_pending = false;
                } else publish_filter(*job);
            }
            io->retire(std::move(job));
            update();
            return;
        }
        if (job->action == Action::Create) {
            folder_name->set_enabled(true);
            if (!job->error && job->tree_operation != Tree::Operation::Apply) {
                busy = false;
                if (job->tree_operation == Tree::Operation::Undo) {
                    dirty = true;
                    folder_plan.reset();
                    status = picker_text("Created folders removed.");
                } else {
                    folder_plan = std::move(job->tree);
                    folder_step = FolderStep::Confirm;
                    status = folder_summary = folder_plan->summary();
                }
                update_create_label();
                update_buttons();
                if (filter_pending) project_current();
                update();
                return;
            }
        }
        bool refreshing = job->action == Action::Refresh;
        if ((job->action == Action::Save || (refreshing && job->error)) && stale_location()) {
            busy = false;
            pending_cursor = -1;
            pending_parent.clear();
            drop_watch();
            update_buttons();
            if (filter_pending) project_current();
            io->retire(std::move(job));
            update();
            return;
        }
        if (job->action == Action::Save && job->save_input != path->text()) {
            busy = false;
            cancel_replacement();
            update_buttons();
            return;
        }
        if (!job->error && (job->accepted || job->expected))
            job->error = PickerIO::validate(*job);
        if (!job->error && !job->accepted) {
            job->error = PickerIO::check_folder(job->target, job->snapshot.folder, true);
            if (!job->error && job->action == Action::Create) {
                const auto &parent = job->tree.nodes[job->tree.known - 2];
                job->error = PickerIO::check_folder(parent.path, parent.identity, true);
            }
            // The new watch spans enumeration and mailbox latency. Don't
            // install an already stale projection, even on unversioned FSes.
            if (!job->error && notified(job->watch)) job->error = EAGAIN;
        }
        // Retry a moving directory on the next timer tick. Keep the original
        // navigation intent, but never repeat mkdir or follow a replacement.
        if (!refreshing && job->error == EAGAIN && !job->conflict && job->action != Action::Create && job->dropped.empty() &&
            S_ISDIR(job->snapshot.folder.type)) {
            retry = std::make_unique<PickerIO::Job>();
            retry->action = job->action;
            retry->target = std::move(job->target);
            retry->initial_name = std::move(job->initial_name);
            retry->position = std::move(job->position);
            retry->bookmark = job->bookmark;
            retry->places = std::move(job->places);
            retry->rescan = job->snapshot.folder;
            retry->parent = job->parent;
            retry->expected = std::move(job->expected);
            retry->checked = job->checked;
            retry->publication = job->publication;
            retry->restore = std::move(job->restore);
            io->retire(std::move(job));
            return;
        }
        busy = false;
        int destination = pending_cursor;
        pending_cursor = -1;
        update_buttons();
        pending_parent.clear();
        if (job->error) {
            if (job->action == Action::Save) inspection_ticks = 8;
            if (refreshing) {
                drop_watch();
                if (job->error == EAGAIN && !job->conflict) {
                    if (job->publication != PickerIO::Publication::Unpublished && job->revision == revision) {
                        retry = rename_refresh(*job);
                        io->retire(std::move(job));
                        return;
                    }
                    dirty = true;
                    if (filter_pending) project_current();
                    io->retire(std::move(job));
                    return;
                }
                if ((selection || replacement || !choices.empty()) &&
                    (job->conflict || job->error == ENOENT || job->error == ENOTDIR))
                    selection_conflict();
                if (job->publication == PickerIO::Publication::Published)
                    status = picker_text("Renamed, but cannot refresh folder.");
            }
            if (refreshing && !status.empty() && !refresh_error) {
                if (filter_pending) project_current();
                io->retire(std::move(job));
                return;
            }
            refresh_error = refreshing;
            switch (job->error) {
                case EAGAIN: status = picker_text("Folder changed. Reopen it."); break;
                case EISDIR: status = picker_text("Choose a regular file."); break;
                case EINVAL: status = job->action == Action::Create ? picker_text("Invalid relative folder path.") : picker_text("Choose a regular file."); break;
                case EEXIST: status = picker_text("Name already in use."); break;
                case ENAMETOOLONG: status = picker_text("Name or path too long."); break;
                case ENOSPC:
                    if (job->action == Action::Save) capacity_failed(job->destination);
                    else status = picker_error(ENOSPC);
                    break;
                case EOVERFLOW: status = job->action == Action::Save ? picker_text("Space requirement too large.") : picker_error(job->error); break;
                case EACCES: case EPERM: status = picker_text("Permission denied."); break;
                case ENOENT: status = picker_text("File or folder not found."); break;
                case ENOTDIR: status = picker_text("Not a folder."); break;
                case EROFS: status = picker_text("Read-only file system."); break;
                default: status = picker_error(job->error); break;
            }
            if (job->action == Action::Create) {
                auto &tree = job->tree;
                if (job->error == ELOOP) status = picker_text("Symbolic link blocked.");
                if (job->error == ENOTDIR) status = picker_text("File blocks folder path.");
                if (job->error == EAGAIN) status = picker_text("Parent or folder changed. Check path again.");
                if (job->error == ENOTSUP) status = picker_text("Use one versioned filesystem.");
                if (tree.uncertain) status = picker_text("Creation unverified. ") + status;
                else if (tree.sync_pending) status = picker_text("Sync failed. ") + status;
                if (tree.segment) {
                    auto label = std::to_string(tree.segment);
                    if (tree.segment < tree.nodes.size()) label += " · " + tree.nodes[tree.segment].name;
                    status = label + ": " + status;
                }
                if (job->tree_operation != Tree::Operation::Review || job->error == EAGAIN) dirty = true;
                bool stale = tree.uncertain || job->error == EAGAIN || job->error == EEXIST ||
                             job->error == ELOOP || job->error == ENOTDIR;
                if (tree.owns_entries() || (job->tree_operation == Tree::Operation::Apply && !stale)) {
                    folder_plan = std::move(tree);
                    folder_step = stale ? FolderStep::Review : FolderStep::Retry;
                } else if (!can_undo_folder() || job->tree_operation != Tree::Operation::Review) {
                    folder_plan.reset();
                }
                update_create_label();
            }
            if (job->bookmark) {
                locate_bookmark(*job);
            } else if (job->action == Action::Save && replacement && (job->conflict || job->error == EAGAIN)) {
                save_target_changed();
            } else if (job->conflict && !refreshing) {
                selection_conflict();
                dirty = true;
            }
            if (showing_recent && job->action == Action::Open) {
                project_current();
                io->retire(std::move(job));
                return;
            }
            if (filter_pending) project_current();
        } else if (job->accepted) {
            // Atomic sibling publication operates on the entry itself, not
            // a symlink's referent. Never export a fallback stat as a token.
            if (job->action == Action::Save && !on_save.is_empty() &&
                (job->parent.link.inode || !job->parent.object.filesystem ||
                 (job->checked && (job->checked->link.inode || !job->checked->object.filesystem)))) {
                status = picker_text("Choose a versioned folder and file without symbolic links.");
                update();
                return;
            }
            if (job->action == Action::Save && job->checked && job->save_choice == SaveChoice::Inspect) {
                // Pin the resolved name too: a typed path or automatic suffix
                // may refer to a different file than the highlighted row.
                replacement = CollectedDocument{job->target, {*job->checked, job->parent}};
                selection.reset();
                files->set_selected(-1);
                replacement_input = job->save_input;
                apply->set_text(picker_text("Replace"));
                edit_name->set_visible(true);
                keep_both->set_visible(true);
                keep_both->set_focus();
                status = picker_text("File exists.");
                inspected_path = job->target;
                inspected_suffix = save_extension;
                inspected = std::move(job->destination);
                inspection_ticks = 0;
                accessible_parent->set_visible(false);
                show_save_preview(preview_toggle->is_checked());
                update();
                return;
            }
            accept(*job);
            return;
        } else {
            drop_watch();
            watch = job->watch;
            job->watch = -1;
            if (watch >= 0) Application::instance()->watch_fd(watch, [weak = weak_from_this()] {
                if (auto self = weak.lock()) {
                    auto *content = static_cast<Content *>(self.get());
                    content->drop_watch();
                    content->dirty = true;
                    content->bookmark_ticks = 12;
                    if (!content->showing_recent) content->clear_preview();
                }
            });
            ticks = 0;
            // A notification on the previous watch may have arrived while
            // this refresh was running. Leave one trailing refresh queued.
            if (!refreshing) dirty = false;
            if (!refreshing || refresh_error) status.clear();
            refresh_error = false;
            if (!refreshing) {
                if (job->bookmark) {
                    cancel_replacement();
                    clear_preview();
                    if (showing_recent) {
                        showing_recent = false;
                        reset_recent();
                        recent_controls(false);
                    }
                }
                ++location_visit;
                visit_locations = locations;
                location_changed = false;
                if (!suggested_folder.empty()) {
                    suggested_folder.clear();
                    rebuild_places(job->target, false);
                }
                enter_directory(*job, destination);
                if (!job->bookmark || !selected_bookmark() || places->item_at(places->selected()).detail != directory)
                    places->set_selected(place_index(directory));
                create->set_enabled(true);
                folder_plan.reset();
                update_create_label();
                folder_name->set_text({});
                if (job->action == Action::Create) path->set_focus();
            } else if (!filter_pending) {
                pending_view = viewport();
            }
            if (save && refreshing && !files->snapshot.folder.same_revision(job->snapshot.folder)) {
                if (replacement && parent_dir(replacement->path) == directory) save_target_changed();
                else reset_destination();
            }
            files->snapshot.folder = job->snapshot.folder;
            update_buttons();
            files->snapshot.rows.swap(job->snapshot.rows);
            if (!refreshing && job->action != Action::Initial && !io->profile.location_key.empty())
                io->remember_position(active_filter, {directory, files->snapshot.folder, {}, {}});
            recent->set_enabled(on_directory.is_empty() && (repair_source ? replacement.has_value() : !io->temporary));
            if (!refreshing && job->publication != PickerIO::Publication::Unpublished) {
                selection.reset();
                conflict = true;
                files->set_selected(-1);
                files->snapshot.visible.clear();
                filter_pending = false;
                io->request(rename_refresh(*job));
            } else if (refreshing && tree_search() && !filter_pending) project_current(true);
            else if (refreshing && !job->recursive && job->revision == revision) publish_filter(*job);
            else project_current();
        }
        io->retire(std::move(job));
        update();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        bookmark_review->arrange({0, 0, width(), height()});
        rename_review->arrange({0, 0, width(), height()});
        set_review->arrange({0, 0, width(), height()});
        append_review->arrange({0, 0, width(), height()});
        exporter->arrange({0, 0, width(), height()});
        copy_panel->arrange({0, 0, width(), height()});
        draft_review->arrange({0, 0, width(), height()});
        clipboard->arrange({0, 0, width(), height()});
        int gap = ui_px(12);
        int button = std::min(ui_px(136), (width() - 5 * gap - ui_px(128)) / 4);
        int row = ThemeManager::instance().control_height();
        int nav = (width() - gap * 7 - ui_px(300)) / 4;
        int x = gap;
        for (const auto &control : {back, forward, up, home}) {
            control->set_bounds({x, gap, nav, row});
            x += nav + gap;
        }
        add->set_bounds({x, gap, ui_px(134), row});
        x += ui_px(134) + gap;
        remove->set_bounds({x, gap, width() - x - gap, row});
        int paste_width = !save && paste->is_visible() ? ui_px(116) + gap : 0;
        int reveal_width = show_files->is_visible() ? ui_px(180) : 0;
        int copy_width = working_copy->is_visible() ? ui_px(156) + gap : 0;
        path->set_bounds({gap, row + gap * 2, width() - gap * 2 - paste_width - copy_width - (reveal_width ? reveal_width + gap : 0), row});
        working_copy->set_bounds({width() - paste_width - copy_width, row + gap * 2, ui_px(156), row});
        show_files->set_bounds({path->bounds().right() + gap, row + gap * 2, reveal_width, row});
        paste->set_bounds({width() - paste_width, row + gap * 2, ui_px(116), row});
        int toolbar = row * 2 + gap * 3;
        int toggle = ui_px(162), action = ui_px(148);
        folder_name->set_bounds({gap, toolbar, width() - gap * 5 - toggle - action * 2, row});
        new_name->set_bounds(folder_name->bounds());
        rename_button->set_bounds({folder_name->bounds().right() + gap, toolbar, action, row});
        create->set_bounds({width() - gap * 2 - toggle - action, toolbar, action, row});
        hidden->set_bounds({width() - gap - toggle, toolbar, toggle, row});
        int filter_y = toolbar + row + gap;
        int split = save && !filters.empty() ? width() / 2 : width();
        if (!save) {
            for (auto &control : {recursive, match_case, content_search}) {
                split -= toggle + gap;
                control->set_bounds({split, filter_y, toggle, row});
            }
        }
        search->set_bounds({gap, filter_y, split - gap * 2, row});
        history_base->set_bounds(search->bounds());
        choose_base->set_bounds(content_search->bounds());
        apply_history->set_bounds(match_case->bounds());
        prune_history->set_bounds(recursive->bounds());
        if (!filters.empty()) {
            if (!save) { filter_y += row + gap; split = gap; }
            types->set_bounds({split, filter_y, width() - split - gap, row});
        }
        int sort_y = filter_y + row + gap;
        int top = sort_y + row + ui_px(28), list_height = height() - top - row - gap * 2 - ui_px(54);
        if (save) {
            list_height -= row + gap;
            int y = top + list_height + gap;
            inspect_again->set_bounds({width() - gap - ui_px(136), y, ui_px(136), row});
            accessible_parent->set_bounds({inspect_again->bounds().x - gap - ui_px(190), y, ui_px(190), row});
        }
        if (files->multiple_) {
            list_height -= row + gap;
            int y = top + list_height + gap;
            if (collected->is_visible()) {
                list_height -= row + gap;
                int controls_y = y - row - gap;
                int right = width() - gap;
                for (const auto &control : {relocate, delete_set, update_set, append_set, load_set, save_set}) {
                    int w = std::min(ui_px(106), (width() - ui_px(174)) / 6);
                    right -= w;
                    control->set_bounds({right, controls_y, w, row});
                    right -= ui_px(6);
                }
                set_name->set_bounds({gap, controls_y, right - gap, row});
                int bottom_width = (width() - 2 * button - 7 * gap) / 4;
                int bottom_x = gap;
                for (const auto &control : {reload_sets, organize_sets, copy_list, copy_marked}) {
                    control->set_bounds({bottom_x, height() - row - gap, bottom_width, row});
                    bottom_x += bottom_width + gap;
                }
                int export_width = ui_px(140);
                export_set->set_bounds({gap + width() / 3 - export_width, top - ui_px(27), export_width, ui_px(26)});
                export_list->set_bounds({width() - gap - export_width, top - ui_px(27), export_width, ui_px(26)});
                import_list->set_bounds({export_list->bounds().x - gap - export_width, top - ui_px(27), export_width, ui_px(26)});
                int space = ui_px(6), unit = (width() - gap * 2 - space * 5) / 7;
                int left = gap;
                for (const auto &control : {basket, earlier, later, discard, use_current, recheck}) {
                    int w = control == use_current ? unit * 2 : unit;
                    if (control == recheck) w = width() - left - gap;
                    control->set_bounds({left, y, w, row});
                    left += w + space;
                }
            } else {
                basket->set_bounds({width() - gap - action, y, action, row});
                collect->set_bounds({width() - 2 * (gap + action), y, action, row});
                int offer = std::min(ui_px(164), (collect->bounds().x - 3 * gap) / 2);
                recover_draft->set_bounds({gap, y, offer, row});
                recover_export->set_bounds({gap * 2 + offer, y, offer, row});
                int label = ui_px(88);
                old_base->set_bounds({gap + label, y, collect->bounds().x - 2 * gap - label, row});
            }
        }
        int sidebar = width() / 3;
        set_list->set_bounds({gap, top, sidebar, list_height});
        recent->set_bounds({gap, sort_y, sidebar, row});
        review->set_bounds({sidebar + gap * 2, sort_y, width() - sidebar - gap * 4 - toggle, row});
        repair_history->set_bounds({width() - gap - toggle, sort_y, toggle, row});
        forget->set_bounds({gap, toolbar, ui_px(144), row});
        clear_recent->set_bounds({gap * 2 + ui_px(144), toolbar, ui_px(144), row});
        remember->set_bounds({gap * 3 + ui_px(288), toolbar, width() - gap * 5 - ui_px(288) - toggle, row});
        int dir_width = ui_px(120);
        order->set_bounds({sidebar + gap * 2, sort_y, width() - sidebar - gap * 4 - dir_width, row});
        direction->set_bounds({width() - gap - dir_width, sort_y, dir_width, row});
        places->set_bounds({gap, top, sidebar, preview_toggle->is_checked() && !(save && replacement) ? list_height * 2 / 5 : list_height});
        preview_toggle->set_bounds({gap, height() - row - gap, ui_px(128), row});
        preview_encoding->set_bounds({gap + ui_px(6), places->bounds().bottom() + ui_px(6) + ui_px(3) + 2 * ui_px(18),
                                      sidebar - ui_px(12), ui_px(26)});
        files->set_bounds({sidebar + gap * 2, top, width() - sidebar - gap * 3, list_height});
        collected->set_bounds(files->bounds());
        edit_name->set_bounds({width() - (button + gap) * 4, height() - row - gap, button, row});
        preview_existing->set_bounds({gap, height() - row - gap, edit_name->bounds().x - 2 * gap, row});
        if (save_preview_open)
            preview_encoding->set_bounds({files->bounds().right() - ui_px(190), top, ui_px(184), ui_px(26)});
        keep_both->set_bounds({width() - (button + gap) * 3, height() - row - gap, button, row});
        cancel->set_bounds({width() - button * 2 - gap * 2, height() - row - gap, button, row});
        apply->set_bounds({width() - button - gap, height() - row - gap, button, row});
    }

    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        int y = places->bounds().y - ui_px(28);
        painter.draw_text({places->bounds().x, y, places->width(), ui_px(28)},
                          collected->is_visible() ? picker_text("Saved sets") : picker_text("Places"),
                          theme.caption_font(), theme.text_secondary());
        if (old_base->is_visible())
            painter.draw_text({ui_px(12), old_base->bounds().y, ui_px(88), old_base->height()}, picker_text("Old base"),
                              theme.caption_font(), theme.text_secondary());
        auto heading = reviewing_move() ? relocation->source + " → " + relocation->destination :
                       history_review ? (history_review->move.destination.empty() ? std::string(picker_text("Unavailable documents")) :
                           history_review->move.source + " → " + history_review->move.destination) :
                       collected->is_visible() ? picker_text("Opening order · ") + std::to_string(collection.size()) :
                       (files->multiple_ ? std::to_string(files->marks_.size()) + picker_text(" selected · ") : "") +
                       (showing_recent ? picker_text("Recent documents") : directory);
        int heading_width = collected->is_visible() ? import_list->bounds().x - files->bounds().x - ui_px(6) : files->width();
        painter.draw_text({files->bounds().x, y, heading_width, ui_px(28)}, heading,
                          theme.caption_font(), theme.text_secondary());
        if (!collected->is_visible() && (save && replacement ? save_preview_open : preview_toggle->is_checked())) {
            int top = places->bounds().bottom() + ui_px(6);
            Rect panel{places->bounds().x, top, places->width(), files->bounds().bottom() - top};
            if (save_preview_open) {
                panel = files->bounds();
                top = panel.y;
            }
            painter.fill_rounded_rect(panel, theme.corner_radius_input(), theme.control_bg());
            painter.push_clip(panel);
            Rect line{panel.x + ui_px(6), top + ui_px(3), panel.width - ui_px(12), ui_px(18)};
            auto draw = [&](const std::string &text, bool secondary = false) {
                if (line.bottom() <= panel.bottom())
                    painter.draw_text(line, text, theme.caption_font(), secondary ? theme.text_secondary() : theme.text_primary());
                line.y += line.height;
            };
            if (!preview_target) draw(picker_text(save_preview_open ? "Reading…" : "Select a file to preview"), true);
            else if (!preview.matches.empty()) {
                const auto &hit = preview.matches[current_match];
                draw(std::to_string(current_match + 1) + "/" + std::to_string(preview.matches.size()) +
                     (preview.truncated ? "+" : "") + picker_text(" · Line ") + std::to_string(hit.line) +
                     ":" + std::to_string(hit.column));
                // Shape each span independently so the highlight uses the same
                // advances as the displayed text, not byte or scalar counts.
                auto font = theme.caption_font();
                int before = painter.measure_text(hit.before, font).width;
                int marked = std::max(1, painter.measure_text(hit.text, font).width);
                int x = line.x + std::min(before, std::max(0, (line.width - marked) / 2));
                painter.push_clip(line);
                painter.draw_text({x - before, line.y, before, line.height}, hit.before, font, theme.text_primary());
                Rect highlight{x, line.y, marked, line.height};
                painter.fill_rect(highlight, theme.accent());
                painter.draw_text(highlight, hit.text, font, theme.accent_text());
                painter.draw_text({x + marked, line.y, line.width, line.height}, hit.after, font, theme.text_primary());
                painter.pop_clip();
                line.y += line.height;
                draw(picker_text("F3 next · Shift+F3 previous"), true);
                draw(preview.format + (preview.truncated ? picker_text(" · Partial index") : ""), true);
                draw(picker_text("Modified: ") + files->date(preview_target->approved.file.modified.tv_sec), true);
                draw(preview_target->path.substr(preview_target->path.rfind('/') + 1), true);
            } else {
                const auto &id = preview_target->approved.file;
                draw(preview_target->path.substr(preview_target->path.rfind('/') + 1));
                draw((preview.format.empty() ? picker_text("Reading…") : preview.format) + " · " + std::to_string(id.size) + " B", true);
                if (!save_preview_open && preview_encoding->is_visible()) line.y = preview_encoding->bounds().bottom();
                if (!save_preview_open) draw(picker_text("Modified: ") + files->date(id.modified.tv_sec), true);
                if (!save_preview_open && !preview_encoding->is_visible() && id.object.filesystem)
                    draw(picker_text("Revision ") + std::to_string(id.object.changes) + " · #" + std::to_string(id.object.inode), true);
                for (const auto &text : preview.lines) {
                    if (line.bottom() > panel.bottom()) break;
                    auto fits = [&](const std::string &s) {
                        return painter.measure_text(s, theme.caption_font()).width <= line.width;
                    };
                    if (fits(text)) draw(text);
                    else {
                        size_t lo = 0, hi = text.size();
                        while (lo < hi) {
                            size_t mid = (lo + hi + 1) / 2;
                            size_t end = Utf8::grapheme_ceil(text, mid);
                            if (fits(text.substr(0, end) + "…")) lo = end;
                            else hi = mid - 1;
                        }
                        draw(text.substr(0, lo) + "…");
                    }
                }
                if (auto &image = preview.thumbnail)
                    painter.draw_bitmap({panel.x + (panel.width - image->width()) / 2, line.y}, *image);
                else if (save_preview_open && (preview.format == "PNG" || preview.format == "JPEG"))
                    draw(picker_text("Thumbnail unavailable"), true);
            }
            painter.pop_clip();
        }
        if (save) {
            auto line = inspect_again->bounds();
            line.width = (accessible_parent->is_visible() ? accessible_parent : inspect_again)->bounds().x - ui_px(24);
            line.x = ui_px(12);
            bool current = current_destination();
            draw_message(painter, line, current ? inspected->message() : picker_text("Checking path…"),
                         theme.caption_font(), current && (inspected->error || inspected->cannot_replace) ? theme.danger() : theme.text_secondary(), 2);
        }
        Rect message{ui_px(12), cancel->bounds().y - ui_px(60), width() - ui_px(24), ui_px(54)};
        int rows = 3;
        if (!recent_error.empty() || !view_error.empty() || !draft_error.empty()) {
            auto error = message;
            error.height /= rows;
            draw_message(painter, error, !draft_error.empty() ? draft_error : recent_error.empty() ? view_error : recent_error,
                         theme.caption_font(), theme.danger(), 1);
            message.y += error.height;
            message.height -= error.height;
            --rows;
        }
        bool warn = location_changed && !showing_recent && !collected->is_visible();
        auto confirmation = status;
        if (replacement) {
            if (!confirmation.empty()) confirmation += " · ";
            if (save) confirmation += replacement->path + " · " + PickerDestination::size_label(replacement->approved.file.size) + " · ";
            confirmation += picker_text("Modified: ") + files->date(replacement->approved.file.modified.tv_sec);
        }
        draw_message(painter, message,
                          warn ? (suggested_folder.empty() ? picker_text("Folder changed. Choose a folder again.") :
                                  suggested_folder == directory ? picker_text("Folder replaced. Choose a folder again.") :
                                  picker_text("Choose moved folder: ") + suggested_folder) :
                          !confirmation.empty() ? confirmation : !showing_recent && !bookmark_error.empty() ? bookmark_error : search_info,
                          theme.caption_font(), !warn && status.empty() && bookmark_error.empty() ? theme.text_secondary() : theme.danger(), rows);
    }
};

FilePicker::FilePicker(std::string title, bool save, const std::string &initial, Window *parent)
    : FilePicker(std::move(title), save, initial, parent, {}) {}

FilePicker::FilePicker(std::string title, bool save, const std::string &initial, Window *parent,
                       std::vector<Filter> filters)
    : Window({ui_px(864), ui_px(!save && !filters.empty() ? 648 : 600)}, picker_caption(title)),
      content_(std::make_shared<Content>(*this, save, std::move(filters))) {
    set_root_widget(content_);
    set_file_drop_handler([this](const auto &paths) { return drop_files(paths); });
    set_close_guard([this] { return content_->request_close(); });
    on_close.connect([this] { content_->stop(); });
    std::string application = getprogname();
    auto *handle = static_cast<X11WindowData *>(backend_handle());
    auto *owner = parent ? static_cast<X11WindowData *>(parent->backend_handle()) : nullptr;
    auto *display = X11Backend::instance().display();
    if (handle && display) {
        if (owner) XSetTransientForHint(display, handle->x_win, owner->x_win);
        Atom kind = static_cast<Atom>(X11Backend::instance().atom_net_wm_window_type_dialog());
        Atom property = static_cast<Atom>(X11Backend::instance().atom_net_wm_window_type());
        XChangeProperty(display, handle->x_win, property, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(&kind), 1);
        // Publish modality before the first MapRequest.
        Atom state_property = XInternAtom(display, "_NET_WM_STATE", False);
        Atom modal_state = XInternAtom(display, "_NET_WM_STATE_MODAL", False);
        XChangeProperty(display, handle->x_win, state_property, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(&modal_state), 1);
        XClassHint hint{};
        if (owner && XGetClassHint(display, owner->x_win, &hint)) {
            if (hint.res_class && *hint.res_class) application = hint.res_class;
            XSetClassHint(display, handle->x_win, &hint);
            if (hint.res_name) XFree(hint.res_name);
            if (hint.res_class) XFree(hint.res_class);
        }
    }
    content_->start(initial, application, title);
    content_->path->set_focus();
}

FilePicker::~FilePicker() { content_->stop(); }

Signal<const FilePicker::SaveTarget &> &FilePicker::on_save() { return content_->on_save; }

Signal<const std::string &, file_version_t> &FilePicker::choose_directory() {
    content_->working_copy->set_visible(false);
    content_->dismiss_paste();
    content_->show_files->set_visible(false);
    content_->paste->set_visible(false);
    content_->arrange(content_->bounds());
    set_multiple(false);
    content_->apply->set_text(picker_text("Use folder"));
    content_->recent->set_enabled(false);
    return content_->on_directory;
}

void FilePicker::set_save_requirements(SaveRequirements requirements) {
    if (!content_->save || content_->closing->phase != Content::Phase::Browsing) return;
    auto &current = content_->save_requirements;
    if (current.minimum_bytes == requirements.minimum_bytes && current.workspace_bytes == requirements.workspace_bytes &&
        current.workspace_files == requirements.workspace_files) return;
    if (content_->busy && content_->active == Content::Action::Save) content_->invalidate_request();
    current = requirements;
    content_->reset_destination();
}

void FilePicker::set_save_extension(std::string extension) {
    if (content_->closing->phase != Content::Phase::Browsing) return;
    if (extension.find('/') != std::string::npos) return;
    if (!extension.empty() && extension.front() != '.') extension.insert(0, 1, '.');
    extension = picker_key(extension);
    if (extension != content_->save_extension) {
        if (content_->busy && content_->active == Content::Action::Save) content_->invalidate_request();
        content_->cancel_replacement();
        content_->save_extension = std::move(extension);
        if (content_->save) content_->reset_destination();
    }
}

void FilePicker::set_multiple(bool enabled) {
    if (content_->closing->phase != Content::Phase::Browsing) return;
    if (content_->save || content_->files->multiple_ == enabled) return;
    content_->dismiss_paste();
    content_->dismiss_append();
    if (content_->checking_collection() || (content_->busy && content_->active == Content::Action::Open))
        content_->invalidate_request();
    bool reset = !content_->choices.empty();
    content_->clear_choices();
    if (reset) {
        content_->clear_preview();
        content_->files->set_selected(-1);
        content_->path->set_text({});
    }
    content_->files->set_multiple(enabled);
    if (enabled) content_->scan_drafts();
    if (!enabled) {
        content_->dismiss_draft();
        content_->draft_review->offer.reset();
        content_->dismiss_set_review();
        content_->relocation.reset();
        content_->restored_name.clear();
        content_->restored_base.clear();
        content_->collection.clear();
        content_->saved_sets = {};
        content_->sets_loaded = false;
        content_->set_list->set_entries({});
        content_->set_name->set_text({});
        content_->refresh_collection(-1);
    }
    content_->show_collection(false);
}

bool FilePicker::begin_working_copy() {
    auto &c = *content_;
    if (c.save || !c.on_directory.is_empty() || !c.io || c.closing->phase != Content::Phase::Browsing ||
        c.repair_source || c.renaming || c.relocation || c.reselect_index >= 0 || c.sets_busy ||
        c.filter_pending || c.searching || (c.busy && c.active != PickerIO::Action::Refresh) ||
        c.copy_panel->is_visible() || c.collected->is_visible() || c.clipboard->is_visible() ||
        c.exporter->is_visible() || (c.locator && c.locator->is_visible())) return false;
    auto &panel = *c.copy_panel;
    panel.plan = {};
    panel.source = {};
    panel.folder.clear();
    panel.ready = panel.confirming = false;
    panel.recovery = c.pending_copy;
    std::string leaf;
    if (!c.pending_copy) {
        auto row = c.files->choice(c.files->selected());
        if (!row || !S_ISREG(row->identity.type) || row->changed || c.files->marks_.size() > 1 ||
            (!c.files->marks_.empty() && !c.files->marks_.count(c.files->selected()))) {
            c.status = picker_text("Choose a regular file.");
            c.update();
            return false;
        }
        panel.source = {row->location ? row->location->path : join_path(c.directory, row->entry.title),
                        {row->identity, row->location ? row->location->parent : c.files->snapshot.folder}};
        panel.folder = parent_dir(panel.source.path);
        panel.plan.parent = panel.source.approved.parent.object;
        leaf = panel.source.path.substr(panel.source.path.rfind('/') + 1);
        auto dot = leaf.rfind('.');
        leaf.insert(dot && dot != leaf.npos ? dot : leaf.size(), " (1)");
    }
    c.retry.reset();
    c.clear_preview();
    panel.name->set_text(leaf);
    panel.invalidate_preview();
    panel.set_visible(true);
    set_focus_scope(&panel);
    c.submit_working_copy(c.pending_copy ? PickerExportPlan::Review : PickerExportPlan::Preview);
    return true;
}

bool FilePicker::begin_rename() {
    auto &c = *content_;
    if (c.closing->phase != Content::Phase::Browsing) return false;
    if (!c.io || c.busy || c.filter_pending || c.searching || c.showing_recent || c.collected->is_visible())
        return false;
    if (c.pending_rename) {
        c.review_rename();
        return true;
    }
    int index = c.files->selected();
    auto row = c.files->choice(index);
    if (!row || row->location || c.files->marks_.size() > 1 ||
        (!c.files->marks_.empty() && !c.files->marks_.count(index))) {
        c.status = picker_text("Select one item in the current folder.");
        c.update();
        return false;
    }
    if (!c.renaming) {
        c.cancel_replacement();
        c.clear_preview();
        c.renaming = row;
        c.rename_parent = c.files->snapshot.folder;
        c.folder_name->set_visible(false);
        c.new_name->set_text(row->entry.title);
        c.new_name->set_visible(true);
        c.rename_button->set_text(picker_text("Apply name"));
        c.create->set_text(picker_text("Cancel edit"));
        c.status = picker_text("Enter to rename · Esc to cancel");
        c.update();
    }
    c.new_name->set_focus();
    return true;
}

void FilePicker::paste_files() { content_->begin_paste(); }

bool FilePicker::drop_files(const std::vector<std::string> &paths) {
    return !paths.empty() && content_->begin_paste(&paths);
}

void FilePicker::on_key_down(KeyEvent &event) {
    if (content_->copy_panel->is_visible()) {
        if (event.keysym() == XK_Escape) content_->dismiss_working_copy();
        event.accept();
        return;
    }
    if (content_->reveal->batch) {
        if (event.keysym() == XK_Escape) content_->back_from_reveal();
        if (event.keysym() == XK_F5) content_->retry_reveal();
        event.accept();
        return;
    }
    if (content_->append_review->is_visible()) {
        if (event.keysym() == XK_Escape) content_->dismiss_append();
        event.accept();
        return;
    }
    if (content_->rename_review->is_visible()) {
        if (event.keysym() == XK_Escape) content_->rename_review->dismiss();
        event.accept();
        return;
    }
    if (content_->clipboard->is_visible()) {
        if (event.keysym() == XK_Escape) content_->dismiss_paste();
        event.accept();
        return;
    }
    if (event.modifiers().ctrl && !event.modifiers().alt && (event.keysym() == XK_c || event.keysym() == XK_C) &&
        content_->collected->is_focused()) {
        content_->begin_copy(!event.modifiers().shift);
        event.accept();
        return;
    }
    if (event.modifiers().ctrl && !event.modifiers().alt && (event.keysym() == XK_v || event.keysym() == XK_V) &&
        (content_->files->is_focused() || content_->collected->is_focused())) {
        paste_files();
        event.accept();
        return;
    }
    if (content_->exporter->is_visible()) {
        if (event.keysym() == XK_Escape) content_->dismiss_export();
        event.accept();
        return;
    }
    if (content_->draft_review->is_visible()) {
        if (event.keysym() == XK_Escape) content_->dismiss_draft();
        event.accept();
        return;
    }
    if (content_->set_review->is_visible()) {
        if (event.keysym() == XK_Escape) content_->dismiss_set_review();
        if (event.keysym() == XK_F3) content_->set_review->move_hit(event.modifiers().shift ? -1 : 1);
        event.accept();
        return;
    }
    if (content_->bookmark_review->is_visible()) {
        if (event.keysym() == XK_Escape) content_->bookmark_review->dismiss();
        event.accept();
        return;
    }
    if (content_->closing->phase != Content::Phase::Browsing) {
        if (event.keysym() == XK_F5) content_->retry_close();
        if (event.keysym() == XK_Escape) content_->stay_open();
        event.accept();
        return;
    }
    if (event.keysym() == XK_F3 && !event.modifiers().ctrl && !event.modifiers().alt &&
        content_->move_match(event.modifiers().shift)) {
        event.accept();
        return;
    }
    if (event.keysym() == XK_F5 && content_->io && !content_->draft_error.empty()) {
        if (content_->draft_active) content_->save_draft();
        else content_->scan_drafts();
        event.accept();
        return;
    }
    if (event.keysym() == XK_F5 && content_->io &&
        (!content_->view_error.empty() || !content_->recent_error.empty())) {
        bool recent = !content_->recent_error.empty();
        content_->io->retry_profiles(!content_->view_error.empty(), recent);
        if (recent && content_->showing_recent && (!content_->busy || content_->active == Content::Action::Recent))
            content_->project_current();
        event.accept();
        return;
    }
    if (event.keysym() == XK_F5 && content_->save) {
        content_->refresh_destination();
        event.accept();
        return;
    }
    if (event.keysym() == XK_F2) {
        begin_rename();
        event.accept();
        return;
    }
    if (event.keysym() == XK_Escape && content_->save_preview_open) {
        content_->show_save_preview(false);
        content_->preview_existing->set_focus();
        event.accept();
        return;
    }
    if (event.keysym() == XK_Escape && content_->renaming) {
        content_->cancel_rename();
        content_->files->set_focus();
        event.accept();
        return;
    }
    if (event.modifiers().ctrl && (event.keysym() == XK_f || event.keysym() == XK_F)) {
        (content_->history_review ? content_->history_base : content_->search)->set_focus();
        event.accept();
        return;
    }
    if (event.modifiers().alt) {
        switch (event.keysym()) {
            case XK_Left: content_->travel(-1); event.accept(); return;
            case XK_Right: content_->travel(1); event.accept(); return;
            case XK_Home: content_->request(Content::Action::Browse, content_->home_path); event.accept(); return;
            case XK_Up: content_->go_up(); event.accept(); return;
        }
    }
    if (event.keysym() == XK_Escape && content_->relocation) {
        event.accept();
        content_->cancel_move();
        return;
    }
    if (event.keysym() == XK_Escape) { event.accept(); close(); }
    else Window::on_key_down(event);
}

Switch::Switch(std::string text, bool checked)
    : Widget("Switch"), text_(std::move(text)), checked_(checked) {
    set_focusable(true);
}

void Switch::set_text(std::string text) {
    text_ = std::move(text);
    update();
}

void Switch::set_checked(bool checked, bool notify) {
    if (checked_ == checked) return;
    checked_ = checked;
    if (notify) on_toggled(checked_);
    update();
}

Size Switch::measure(Size) {
    BitmapSurface dummy(1, 1);
    Painter painter(dummy);
    Size ts = painter.measure_text(text_, current_theme().default_font());
    int tw = ui_px(42);
    return Size{tw + (text_.empty() ? 0 : ui_px(10) + ts.width),
                std::max(ThemeManager::instance().control_height(), ui_px(28))};
}

void Switch::on_paint(Painter &painter) {
    auto &theme = current_theme();
    const int track_w = ui_px(42);
    const int track_h = ui_px(22);
    const int track_y = (height() - track_h) / 2;
    const int track_x = text_.empty() ? 0 : width() - track_w;
    Rect track{track_x, track_y, track_w, track_h};

    if (!text_.empty()) {
        painter.draw_text({0, 0, std::max(0, track_x - ui_px(10)), height()}, text_,
                          theme.default_font(), is_enabled() ? theme.text_primary() : theme.text_muted(),
                          TextAlignment::Left, VerticalAlignment::Center);
    }

    Color bg = checked_ ? theme.accent() : theme.control_bg();
    Color border = is_focused() ? theme.accent_hover() : (checked_ ? theme.accent() : theme.control_border());
    painter.fill_rounded_rect(track, track_h / 2, is_enabled() ? bg : bg.with_opacity(0.5f));
    painter.draw_rounded_rect(track, track_h / 2, border, is_focused() ? ui_px(2) : 1);

    int pad = std::max(2, ui_px(3));
    int knob = track_h - 2 * pad;
    int kx = checked_ ? track.right() - pad - knob : track.x + pad;
    Color knob_col = checked_ ? theme.accent_text() : theme.text_secondary();
    painter.fill_rounded_rect({kx, track_y + pad, knob, knob}, knob / 2, knob_col);
}

void Switch::on_mouse_down(MouseEvent &event) {
    if (event.button() == MouseButton::Left && is_enabled()) {
        set_focus();
        set_checked(!checked_, true);
    }
}

void Switch::on_key_down(KeyEvent &event) {
    if (is_enabled() && (event.keysym() == XK_space || event.keysym() == XK_Return || event.keysym() == XK_KP_Enter)) {
        event.accept();
        set_checked(!checked_, true);
    }
}

SegmentedControl::SegmentedControl() : Widget("SegmentedControl") {
    set_focusable(true);
}

void SegmentedControl::set_options(std::vector<std::string> options) {
    options_ = std::move(options);
    if (options_.empty()) selected_ = -1;
    else selected_ = std::clamp(selected_, 0, static_cast<int>(options_.size()) - 1);
    hovered_ = -1;
    update();
}

void SegmentedControl::set_selected(int index, bool notify) {
    if (options_.empty()) { selected_ = -1; return; }
    int clamped = std::clamp(index, 0, static_cast<int>(options_.size()) - 1);
    if (selected_ == clamped) return;
    selected_ = clamped;
    if (notify) on_selected(selected_);
    update();
}

Size SegmentedControl::measure(Size) {
    return Size{ui_px(240), ThemeManager::instance().control_height()};
}

void SegmentedControl::on_paint(Painter &painter) {
    auto &theme = current_theme();
    Rect bounds{0, 0, width(), height()};
    int r = theme.corner_radius_button();
    painter.fill_rounded_rect(bounds, r, theme.control_bg());

    const int n = static_cast<int>(options_.size());
    if (n > 0) {
        const int pad = ui_px(3);
        const int inner_w = std::max(1, width() - 2 * pad);
        const int seg_h = std::max(1, height() - 2 * pad);
        for (int i = 0; i < n; ++i) {
            int x0 = pad + (inner_w * i) / n;
            int x1 = pad + (inner_w * (i + 1)) / n;
            Rect cell{x0, pad, std::max(1, x1 - x0), seg_h};
            bool is_sel = (i == selected_);
            if (is_sel) {
                painter.fill_rounded_rect(cell, std::max(2, r - pad), theme.accent());
            } else if (i == hovered_) {
                painter.fill_rounded_rect(cell, std::max(2, r - pad), theme.surface_hover());
            }
            painter.push_clip(cell);
            painter.draw_text(cell, options_[i], theme.default_font(),
                              is_sel ? theme.accent_text() : theme.text_primary(),
                              TextAlignment::Center, VerticalAlignment::Center);
            painter.pop_clip();
        }
    }

    painter.draw_rounded_rect(bounds, r, is_focused() ? theme.accent() : theme.control_border(),
                              is_focused() ? ui_px(2) : 1);
}

void SegmentedControl::on_mouse_down(MouseEvent &event) {
    if (event.button() != MouseButton::Left || !is_enabled() || options_.empty()) return;
    set_focus();
    int n = static_cast<int>(options_.size());
    int idx = std::clamp((event.x() * n) / std::max(1, width()), 0, n - 1);
    set_selected(idx, true);
}

void SegmentedControl::on_mouse_move(MouseEvent &event) {
    if (options_.empty()) return;
    int n = static_cast<int>(options_.size());
    int idx = std::clamp((event.x() * n) / std::max(1, width()), 0, n - 1);
    if (idx != hovered_) { hovered_ = idx; update(); }
}

void SegmentedControl::on_mouse_leave(MouseEvent &) {
    if (hovered_ != -1) { hovered_ = -1; update(); }
}

void SegmentedControl::on_key_down(KeyEvent &event) {
    if (!is_enabled() || options_.empty()) return;
    if (event.keysym() == XK_Left) {
        set_selected(std::max(0, selected_ - 1), true);
        event.accept();
    } else if (event.keysym() == XK_Right) {
        set_selected(std::min(static_cast<int>(options_.size()) - 1, selected_ + 1), true);
        event.accept();
    }
}

ScrollView::ScrollView() : Widget("ScrollView") {}

void ScrollView::set_content(std::shared_ptr<Widget> content) {
    if (content_) remove_child(content_);
    content_ = std::move(content);
    if (content_) add_child(content_);
    scroll_y_ = 0;
    sync_content_bounds();
    update();
}

void ScrollView::set_content_height(int h) {
    content_height_ = std::max(0, h);
    scroll_y_ = std::clamp(scroll_y_, 0, max_scroll_y());
    sync_content_bounds();
    update();
}

int ScrollView::max_scroll_y() const {
    return std::max(0, content_height_ - height());
}

int ScrollView::scrollbar_gutter() const {
    return ui_px(10);
}

int ScrollView::viewport_width() const {
    return std::max(1, width() - scrollbar_gutter());
}

void ScrollView::set_scroll_y(int y) {
    int next = std::clamp(y, 0, max_scroll_y());
    if (next == scroll_y_) return;
    scroll_y_ = next;
    sync_content_bounds();
    update();
}

void ScrollView::sync_content_bounds() {
    if (!content_) return;
    int h = std::max(height(), content_height_);
    content_->arrange({0, -scroll_y_, viewport_width(), h});
}

void ScrollView::arrange(Rect bounds) {
    Widget::arrange(bounds);
    scroll_y_ = std::clamp(scroll_y_, 0, max_scroll_y());
    sync_content_bounds();
}

Rect ScrollView::thumb_rect() const {
    int max_s = max_scroll_y();
    if (max_s <= 0 || content_height_ <= 0 || height() <= 0) return {};
    int track_h = std::max(1, height() - ui_px(8));
    int thumb_h = std::clamp(track_h * height() / content_height_, ui_px(24), track_h);
    int thumb_y = ui_px(4) + (track_h - thumb_h) * scroll_y_ / std::max(1, max_s);
    int bar_w = ui_px(5);
    return {width() - bar_w - ui_px(2), thumb_y, bar_w, thumb_h};
}

void ScrollView::on_paint(Painter &painter) {
    if (max_scroll_y() <= 0) return;
    auto &theme = current_theme();
    Rect thumb = thumb_rect();
    if (thumb.is_empty()) return;
    Color track_col = theme.surface_border().with_opacity(0.25f);
    painter.fill_rounded_rect({thumb.x, ui_px(4), thumb.width, std::max(1, height() - ui_px(8))},
                              thumb.width / 2, track_col);
    painter.fill_rounded_rect(thumb, thumb.width / 2,
                              dragging_thumb_ ? theme.accent() : theme.control_border());
}

void ScrollView::on_mouse_down(MouseEvent &event) {
    if (event.button() != MouseButton::Left || max_scroll_y() <= 0) return;
    if (event.x() >= width() - scrollbar_gutter() - ui_px(4)) {
        Rect thumb = thumb_rect();
        if (thumb.contains(event.pos())) {
            dragging_thumb_ = true;
            drag_start_y_ = event.y();
            drag_start_scroll_ = scroll_y_;
        } else {
            int track_h = std::max(1, height() - ui_px(8));
            float ratio = std::clamp(static_cast<float>(event.y() - ui_px(4)) / track_h, 0.0f, 1.0f);
            set_scroll_y(static_cast<int>(ratio * max_scroll_y()));
        }
        update();
    }
}

void ScrollView::on_mouse_move(MouseEvent &event) {
    if (!dragging_thumb_) return;
    int max_s = max_scroll_y();
    Rect thumb = thumb_rect();
    int usable = std::max(1, height() - ui_px(8) - thumb.height);
    int dy = event.y() - drag_start_y_;
    set_scroll_y(drag_start_scroll_ + dy * max_s / usable);
}

void ScrollView::on_mouse_up(MouseEvent &event) {
    if (dragging_thumb_ && event.button() == MouseButton::Left) {
        dragging_thumb_ = false;
        update();
    }
}

void ScrollView::on_mouse_wheel(MouseEvent &event) {
    if (max_scroll_y() <= 0) return;
    set_scroll_y(scroll_y_ + event.wheel() * ui_px(36));
    event.accept();
}

} // namespace SzpontUI
