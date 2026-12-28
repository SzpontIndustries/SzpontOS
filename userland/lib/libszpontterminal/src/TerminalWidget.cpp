#include <SzpontTerminal/TerminalWidget.hpp>
#include "TerminalWidgetLocale.hpp"
#include "ExportCollection.hpp"
#include "ExportRecovery.hpp"
#include "AppendDocument.hpp"
#include "SearchBookmarkMerge.hpp"
#include "SearchBookmarkTransfer.hpp"
#include "TerminalDocumentOpen.hpp"
#include "../../../szpontdesktop/include/DocumentLaunch.hpp"
#include "../../../szpontdesktop/include/LegacyText.hpp"
#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Core/TextLimits.hpp>
#include <SzpontUI/Font/FontDatabase.hpp>
#include <SzpontUI/Font/GlyphCache.hpp>
#include <SzpontUI/Font/TextShaper.hpp>
#include <X11/keysym.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <tuple>
#include <unistd.h>
#include <utility>

namespace SzpontTerminal {

using namespace SzpontUI;
using WidgetLocale::tr;

TerminalWidget::Message::Message(const char *id) {
    if (id && *id) parts.push_back({Kind::Identifier, id});
}

TerminalWidget::Message TerminalWidget::Message::literal(std::string text) {
    Message result;
    if (!text.empty()) result.parts.push_back({Kind::Literal, std::move(text)});
    return result;
}

std::string TerminalWidget::Message::text() const {
    const bool polish = WidgetLocale::polish();
    std::string result;
    for (const auto &part : parts) {
        if (part.kind == Kind::ExportError) {
            auto reason = ExportRecovery::reason(part.code);
            result += polish ? WidgetLocale::translation(reason.c_str()) : reason.c_str();
        } else if (polish && part.kind == Kind::Identifier) {
            result += WidgetLocale::translation(part.value.c_str());
        } else result += part.value;
    }
    return result;
}

TerminalWidget::Message TerminalWidget::export_error(int code) {
    Message result;
    result.parts.push_back({Message::Kind::ExportError, {}, code});
    return result;
}

void TerminalWidget::translate_controls() {
    search_box_->set_placeholder(tr("Find in terminal…"));
    search_case_->set_text(tr("Match case (Ctrl+I)"));
    search_words_->set_text(tr("Whole words (Ctrl+W)"));
    search_regex_->set_text(tr("Regex (Ctrl+R)"));
    search_copy_->set_text(tr("Copy match"));
    search_export_->set_text(tr("Export lines…"));
    start_error_ = start_failure_.text();
    if (refresh_dialog_ && replace_dialog_->is_visible()) refresh_dialog_();
    update();
}

void TerminalWidget::present_dialog(Message title, Message detail, Message action, std::function<void()> accept,
                                    Message alternative, std::function<void()> other) {
    replace_dialog_->present(title.text(), detail.text(), action.text(), std::move(accept),
                             alternative.text(), std::move(other));
    // Relabel in place: keep keyboard focus and the original decision callbacks.
    refresh_dialog_ = [this, title = std::move(title), detail = std::move(detail),
                       action = std::move(action), alternative = std::move(alternative)] {
        replace_dialog_->set_labels(title.text(), detail.text(), action.text(), alternative.text(), tr("Cancel"));
    };
    refresh_dialog_();
}

namespace {

bool same_link(const Link &a, const Link &b) {
    return a == b || (a && b && a->first.line >= 0 && a->first == b->first &&
                      a->last == b->last && a->path == b->path &&
                      a->line == b->line && a->column == b->column);
}

Color brighten_bold(Color c) {
    return Color(
        static_cast<uint8_t>(std::min(255, c.r + 36)),
        static_cast<uint8_t>(std::min(255, c.g + 36)),
        static_cast<uint8_t>(std::min(255, c.b + 36)),
        c.a);
}

void draw_underline(Painter &painter, Rect cell, int grid_x, int baseline,
                    UnderlineStyle style, Color color) {
    const int stroke = std::max(1, std::min(ui_px(1), cell.height / 3));
    const int height = style == UnderlineStyle::Double || style == UnderlineStyle::Wavy
                     ? 3 * stroke : stroke;
    const int y = cell.y + std::clamp(baseline + ui_px(2) - (height - stroke) / 2,
                                      0, std::max(0, cell.height - height));
    if (style == UnderlineStyle::Single || style == UnderlineStyle::Double) {
        painter.fill_rect({cell.x, y, cell.width, stroke}, color);
        if (style == UnderlineStyle::Double)
            painter.fill_rect({cell.x, y + 2 * stroke, cell.width, stroke}, color);
        return;
    }

    // Anchor patterns to the grid so cell boundaries and wide clusters do
    // not restart the pattern, even when repainting just the cursor column.
    const int end = cell.x + cell.width;
    if (style == UnderlineStyle::Wavy) {
        for (int x = cell.x; x < end; ++x) {
            int phase = (x - grid_x) % (4 * stroke);
            int offset = std::abs(phase - 2 * stroke);
            painter.fill_rect({x, y + offset, 1, stroke}, color);
        }
    } else {
        const int mark = style == UnderlineStyle::Dotted ? stroke : 4 * stroke;
        const int period = mark + 2 * stroke;
        for (int x = cell.x - (cell.x - grid_x) % period; x < end; x += period) {
            int left = std::max(cell.x, x), right = std::min(end, x + mark);
            if (left < right) painter.fill_rect({left, y, right - left, stroke}, color);
        }
    }
}

int mouse_button(MouseButton button) {
    return button == MouseButton::Middle ? 1 : button == MouseButton::Right ? 2 : 0;
}

int control_byte(uint32_t sym) {
    if (sym >= 'a' && sym <= 'z') return sym - 'a' + 1;
    if (sym >= '@' && sym <= '_') return sym - '@';
    if (sym == ' ') return 0;
    if (sym == '6') return 30;
    if (sym == '/') return 31;
    return -1;
}

std::string modified_key(uint32_t sym, int modifier, std::string_view text, int level) {
    if (!level || modifier == 1 || !sym) return {};
    uint32_t code;
    switch (sym) {
    case XK_Return: case XK_KP_Enter: code = 13; break;
    case XK_Tab: case XK_ISO_Left_Tab: code = 9; break;
    case XK_BackSpace:
        if (level == 1) return {};
        code = 127;
        break;
    case XK_Escape: code = 27; break;
    default:
        // Shift normally selects the printable XKB level. At level 1,
        // keep conventional Ctrl bytes (including NUL and SIGINT) too.
        if (modifier == 2 && (level == 1 || sym != XK_space)) return {};
        if (level == 1 && modifier == 5 && control_byte(sym) >= 0) return {};

        // XIM may already have folded Ctrl+letter to a C0 byte. Recover
        // the printable symbol, never the physical X keycode.
        size_t offset = 0;
        code = StringUtils::decode_utf8(text, offset);
        if (offset != text.size()) return {};
        if (code < 32 || (code >= 127 && code < 160)) {
            if (sym >= 32 && sym <= 126) code = sym;
            else return {};
        }
    }
    return "\033[27;" + std::to_string(modifier) + ";" + std::to_string(code) + "~";
}

std::string special_key(uint32_t sym, int modifier, const TerminalSession &session, std::string_view text) {
    auto final = [modifier](char letter, bool application) {
        if (modifier != 1) return "\033[1;" + std::to_string(modifier) + letter;
        return std::string(application ? "\033O" : "\033[") + letter;
    };
    auto tilde = [modifier](int number) {
        auto seq = "\033[" + std::to_string(number);
        if (modifier != 1) seq += ";" + std::to_string(modifier);
        return seq + '~';
    };
    if (sym >= XK_F1 && sym <= XK_F4) return final('P' + sym - XK_F1, true);
    if (sym >= XK_F5 && sym <= XK_F12) {
        static constexpr int codes[] = {15, 17, 18, 19, 20, 21, 23, 24};
        return tilde(codes[sym - XK_F5]);
    }
    if (session.app_keypad()) {
        if (sym >= XK_KP_0 && sym <= XK_KP_9) return final('p' + sym - XK_KP_0, true);
        if (sym >= XK_KP_Multiply && sym <= XK_KP_Divide) return final('j' + sym - XK_KP_Multiply, true);
        switch (sym) {
        case XK_KP_Enter: return final('M', true);
        case XK_KP_Equal: return final('X', true);
        case XK_KP_Insert: return final('p', true);
        case XK_KP_End: return final('q', true);
        case XK_KP_Down: return final('r', true);
        case XK_KP_Page_Down: return final('s', true);
        case XK_KP_Left: return final('t', true);
        case XK_KP_Begin: return final('u', true);
        case XK_KP_Right: return final('v', true);
        case XK_KP_Home: return final('w', true);
        case XK_KP_Up: return final('x', true);
        case XK_KP_Page_Up: return final('y', true);
        case XK_KP_Delete: return final('n', true);
        }
    }
    bool app = session.app_cursor();
    switch (sym) {
    case XK_Up: case XK_KP_Up: return final('A', app);
    case XK_Down: case XK_KP_Down: return final('B', app);
    case XK_Right: case XK_KP_Right: return final('C', app);
    case XK_Left: case XK_KP_Left: return final('D', app);
    case XK_Begin: case XK_KP_Begin: return final('E', app);
    case XK_End: case XK_KP_End: return final('F', app);
    case XK_Home: case XK_KP_Home: return final('H', app);
    case XK_Insert: case XK_KP_Insert: return tilde(2);
    case XK_Delete: case XK_KP_Delete: return tilde(3);
    case XK_Page_Up: case XK_KP_Page_Up: return tilde(5);
    case XK_Page_Down: case XK_KP_Page_Down: return tilde(6);
    case XK_ISO_Left_Tab:
        if (!session.modify_other_keys()) return "\033[Z";
        modifier = 1 + ((modifier - 1) | 1);
        [[fallthrough]];
    case XK_Tab:
        if (modifier == 2 && session.modify_other_keys() < 2) return "\033[Z";
        break;
    }
    return modified_key(sym, modifier, text, session.modify_other_keys());
}

constexpr size_t paste_limit = 1024 * 1024;

// One POSIX sh word per path. Bound the expanded bytes even outside bracketed mode.
bool append_path_argument(std::string &text, const std::string &path) {
    if (path.size() > paste_limit) return false;
    size_t bytes = path.size() + (text.empty() ? 2 : 3) + 3 * std::count(path.begin(), path.end(), '\'');
    if (bytes > paste_limit - text.size()) return false;
    if (!text.empty()) text += ' ';
    text += '\'';
    for (char ch : path) {
        if (ch == '\'') text += "'\\''";
        else text += ch;
    }
    text += '\'';
    return true;
}

struct FileGuard {
    int fd;
    ~FileGuard() { close(fd); }
};

} // namespace

struct TerminalWidget::BookmarkPanel {
    enum class Action { Browse, Add, Rename, Replace, Remove } action{Action::Browse};
    SearchBookmarks::Catalog entries;
    std::unique_ptr<SearchBookmarks::Merge> pending;
    std::unique_ptr<SearchBookmarks::Transfer> transfer;
    std::shared_ptr<FilePicker> picker;
    bool unconfirmed{};
    size_t selected{}, offset{};
    std::string name;
    Message message;
    bool writable{};
};

struct TerminalWidget::SearchReview {
    TerminalSession::SearchExport snapshot;
    size_t current{};
    struct Position { size_t line, byte; };
    std::vector<Position> pages;
    Position next{};
    std::vector<std::pair<Rect, uint32_t>> buttons;
    Message message;
    bool painted{};

    void reset_page() {
        pages.assign(1, {snapshot.groups[current].first, 0});
        painted = false;
    }
};

struct TerminalWidget::ExportJob {
    std::weak_ptr<TerminalSession> session;
    std::string text;
    // Share the final image across attempts without copying it on the PTY
    // event loop. The old attempt stays available if the picker is cancelled.
    std::shared_ptr<const std::string> frozen;
    const std::string &image() const { return frozen ? *frozen : text; }
    std::shared_ptr<const std::string> freeze() {
        if (!frozen) frozen = std::make_shared<const std::string>(std::move(text));
        return frozen;
    }
    ExportFormat format;
    unsigned unsupported{};
    bool encoded{};
    bool transcript{};
    bool positions{};
    std::shared_ptr<const DocumentOpen::Diagnostics> diagnostics;
    std::shared_ptr<DocumentReview> position_review;
    bool stale_positions{};
    bool legacy_positions{};
    bool searches{};
    bool belongs_to(const TerminalWidget &widget) const {
        return transcript || session.lock() == widget.state_.session;
    }
    bool append{}, alternate{}, copy_only{};
    bool reprepare{};
    AppendDocument document;
    std::string snapshot;
    std::shared_ptr<ExportJob> new_append() const {
        auto next = std::make_shared<ExportJob>();
        next->session = session;
        next->kind = kind;
        next->append = true;
        next->snapshot = snapshot;
        return next;
    }
    FilePicker::SaveTarget target;
    using Outcome = ExportJournal::Outcome;
    using Kind = ExportJournal::Kind;
    Kind kind{};
    Message label() const {
        if (searches) return "search bookmarks";
        if (positions) return "xdg-open positions";
        // Generic journal records can contain raw bytes, including NULs.
        return kind == Kind::Legacy ? Message("Export") : Message::literal(format.label());
    }
    enum class Action { Save, Discover, Review, Resume, Forget, Recent };
    enum class Operation { List, Check, Remove, Clear, Toggle, Locate, Repair, Verify };
    Operation operation{};
    ExportHistory history;
    size_t index{};
    int history_error{};
    static constexpr size_t page_size = 10;
    size_t page{}, repaired{};
    int profile_error{}, scan_error{};
    std::vector<ExportHistory::Entry> reviewed;
    std::vector<int> checks;
    std::vector<Message> rows;
    Action action{Action::Save};
    Outcome outcome{Outcome::Unpublished};
    std::string folder, temp, id;
    file_version_t staged{}, manifest{};
    struct stat selected{};
    pthread_t thread{};
    std::atomic<bool> done{}, cancelled{};
    bool running{}, confirmed{}, synced{};
    bool split_approved{};
    bool split() const { return selected.st_nlink > 1; }
    Message split_detail() const {
        return Message::literal(std::to_string(selected.st_nlink)) + " hard links. Other names keep the original.\n" + target.path;
    }
    int error{};

    ~ExportJob() { if (running) pthread_join(thread, nullptr); }

    // The sibling is the final image, not an additional copy. Checkpoint
    // replacement briefly needs both the manifest and its .new sibling.
    // Recent history is updated separately, after durable publication.
    static constexpr uint64_t checkpoint_bytes = sizeof(ExportJournal::Record);
    FilePicker::SaveRequirements requirements() const {
        return {image().size(), 2 * checkpoint_bytes};
    }

    // The picker cannot know which volume will be selected. Once the journal
    // is locked, charge each file to its actual volume in whole blocks.
    int check_space(int directory, bool staged_already) const {
        const char *home = std::getenv("HOME");
        if (!home || *home != '/') return EINVAL;
        char root[256];
        if (std::snprintf(root, sizeof(root), "%s/.szponterm-exports", home) >= int(sizeof(root)))
            return ENAMETOOLONG;
        file_version_t journal{};
        if (szpont_lversion(root, &journal)) return errno;
        const bool shared = journal.filesystem == target.parent.filesystem;
        auto check = [&](const struct statvfs &fs, bool include_image, bool records) -> int {
            if (fs.f_flag & ST_RDONLY) return EROFS;
            uint64_t unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
            if (!unit || !fs.f_blocks || fs.f_bavail > fs.f_blocks) return 0;
            auto blocks = [unit](uint64_t bytes) { return bytes / unit + (bytes % unit != 0); };
            uint64_t available = fs.f_bavail;
            if (include_image) {
                if (!available || blocks(image().size()) > available) return ENOSPC;
                available -= blocks(image().size());
            }
            if (records && blocks(checkpoint_bytes) * (staged_already ? 1 : 2) > available) return ENOSPC;
            return 0;
        };
        struct statvfs fs{};
        if (!fstatvfs(directory, &fs)) {
            if (int rc = check(fs, !staged_already, shared)) return rc;
            if (shared) return 0;
        } else if (!staged_already) {
            if (int rc = ExportRecovery::capacity(folder, image().size())) return rc;
        }
        return statvfs(root, &fs) ? 0 : check(fs, shared && !staged_already, true);
    }

    static bool same_object(const file_version_t &a, const file_version_t &b) {
        return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
    }

    int check_destination(int directory, const char *leaf) {
        file_version_t current{};
        if (szpont_lversion(target.path.c_str(), &current)) {
            if (errno != ENOENT) return errno;
            return target.version ? EAGAIN : 0;
        }
        if (!target.version || !same_object(*target.version, current) ||
            current.changes != target.version->changes) return EAGAIN;

        // Check write access without truncating or following the selected name.
        int fd = openat(directory, leaf, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return errno;
        struct stat st{};
        int result = (fstat(fd, &st) || fversion(fd, &current)) ? errno : 0;
        if (close(fd) && !result) result = errno;
        if (result) return result;
        if (!same_object(*target.version, current) || current.changes != target.version->changes) return EAGAIN;
        if (selected.st_nlink && (st.st_uid != selected.st_uid || st.st_gid != selected.st_gid ||
                          st.st_mode != selected.st_mode || st.st_nlink != selected.st_nlink)) return EAGAIN;
        if (!S_ISREG(st.st_mode) || !st.st_nlink || st.st_uid != geteuid() ||
            (st.st_mode & (S_ISUID | S_ISGID | S_ISVTX))) return EACCES;
        if (!selected.st_nlink) selected = st;
        return 0;
    }

    int stage(int fd, file_version_t &version) {
        const auto &text = image();
        for (size_t pos = 0; pos < text.size();) {
            if (cancelled) return ECANCELED;
            ssize_t n = write(fd, text.data() + pos, std::min<size_t>(65536, text.size() - pos));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n ? errno : EIO;
            pos += n;
        }
        struct stat st{};
        auto inspect = [&]() -> int {
            if (fstat(fd, &st)) return errno;
            if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size != static_cast<off_t>(text.size())) return EAGAIN;
            if (st.st_uid != geteuid() || (target.version &&
                (st.st_uid != selected.st_uid || st.st_gid != selected.st_gid))) return EACCES;
            return 0;
        };
        if (int cause = inspect()) return cause;
        mode_t permissions = target.version ? selected.st_mode & 0777 : st.st_mode & 0600;
        if (target.version && fchmod(fd, permissions)) return errno;
        if (fversion(fd, &version)) return errno;
        if (fsync(fd)) return errno;
        if (int cause = inspect()) return cause;
        if ((st.st_mode & 07777) != permissions) return EAGAIN;
        char buffer[8192];
        for (size_t pos = 0; pos < text.size();) {
            if (cancelled) return ECANCELED;
            ssize_t n = pread(fd, buffer, std::min(sizeof(buffer), text.size() - pos), pos);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return errno;
            if (!n || std::memcmp(buffer, text.data() + pos, n)) return EIO;
            pos += n;
        }
        return 0;
    }

    static bool matches(const file_version_t &a, const file_version_t &b) {
        return same_object(a, b) && a.changes == b.changes;
    }

    int update_history() {
        ExportJournal journal;
        if (int rc = journal.acquire(true)) return rc;
        // Pending manifests remain inspectable even when history itself cannot be read.
        if (operation == Operation::List) {
            profile_error = history.load(journal);
        } else if (!profile_error) {
            if (int rc = history.load(journal)) return rc;
        }
        if (operation == Operation::Repair) {
            repaired = 0;
            history_error = 0;
            if (profile_error) {
                history = {};
                if (int rc = history.load(journal)) return rc;
                profile_error = 0;
                if (int rc = history.collect(journal)) return rc;
            }
            if (!history.enabled()) return EACCES;
            for (size_t i = 0; i < history.waiting() && !cancelled; ++i) {
                if (int rc = history.retry(journal, i)) history_error = rc;
                else ++repaired;
            }
            // A failed save may have installed the file but failed its fsync.
            history = {};
            profile_error = history.load(journal);
            page = 0;
        }
        if (operation == Operation::List || operation == Operation::Verify || operation == Operation::Repair) {
            scan_error = history.collect(journal);
            if (!history.total() && (profile_error || scan_error)) return profile_error ? profile_error : scan_error;
            reviewed.clear();
            checks.clear();
            for (size_t i = 0; i < history.total(); ++i) {
                if (cancelled) return ECANCELED;
                ExportHistory::Entry e{};
                checks.push_back(history.check(i, e));
                reviewed.push_back(e); // Keep unavailable rows addressable for repair.
            }
            return 0;
        }
        if (operation == Operation::Clear || operation == Operation::Toggle) {
            if (profile_error || scan_error) return profile_error ? profile_error : scan_error;
            for (size_t i = history.size(); i < history.total(); ++i)
                if (int rc = history.discard(journal, i)) return rc;
            history.reset(operation == Operation::Clear ? history.enabled() : !history.enabled());
        } else {
            if (index >= history.total()) return EAGAIN;
            const auto &entry = history[index];
            if (operation == Operation::Check) {
                target = {};
                history_error = history.verify(index, entry.path, entry.parent);
                // Other exports can advance the same folder's revision. Offer
                // explicit approval only if the original document still matches.
                if (history_error == EAGAIN) {
                    target.path = entry.path;
                    auto parent = target.path.substr(0, std::max<size_t>(1, target.path.rfind('/')));
                    if (!szpont_lversion(parent.c_str(), &target.parent) && same_object(entry.parent, target.parent) &&
                        !history.verify(index, entry.path, target.parent)) target.version = entry.document;
                }
                return 0;
            }
            if (operation == Operation::Locate) {
                if (!target.version || !matches(*target.version, entry.document)) return EINVAL;
                return history.relocate(journal, index, target.path, target.parent);
            }
            if (index >= history.size()) return history.discard(journal, index);
            history.remove(index);
        }
        return history.save(journal);
    }

    ExportJournal::Record record() const {
        ExportJournal::Record r{};
        r.parent = target.parent;
        r.staged = staged;
        r.outcome = outcome;
        if (target.version) {
            r.previous = *target.version;
            r.owner = selected.st_uid;
            r.group = selected.st_gid;
            r.mode = selected.st_mode;
        }
        r.set_format(format, kind, append, selected.st_nlink);
        std::memcpy(r.path, target.path.c_str(), target.path.size() + 1);
        return r;
    }

    void restore(const ExportJournal::Record &r) {
        format = r.format();
        append = r.append();
        kind = r.kind();
        positions = kind == Kind::Positions;
        target.path = r.path;
        target.parent = r.parent;
        if (r.previous.filesystem) {
            target.version = r.previous;
            selected.st_uid = r.owner;
            selected.st_gid = r.group;
            selected.st_mode = r.mode & 0xffffffffUL;
            selected.st_nlink = r.links();
        }
        auto prefix = target.path.substr(0, target.path.rfind('/') + 1);
        temp = prefix + ".szponterm-" + id;
        folder = prefix.size() == 1 ? prefix : prefix.substr(0, prefix.size() - 1);
        staged = r.staged;
        outcome = r.outcome;
    }

    // A crash can leave the prepared checkpoint on either side of rename.
    // Only the exact original pair may be published, never a reversed rename.
    int inspect(int directory) {
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            file_version_t pinned{}, parent{}, document{}, source{};
            if (fversion(directory, &pinned) || szpont_lversion(folder.c_str(), &parent)) return errno;
            if (!same_object(target.parent, pinned) || !matches(pinned, parent)) return EAGAIN;
            bool exists = !szpont_lversion(target.path.c_str(), &document);
            if (!exists && errno != ENOENT) return errno;
            bool temporary = !szpont_lversion(temp.c_str(), &source);
            if (!temporary && errno != ENOENT) return errno;
            if (epoch != szpont_tree_epoch()) continue;
            if (exists && matches(staged, document) && !temporary) {
                // An append or split's staged inode at the destination is conclusive
                // even if unrelated directory entries changed since the crash.
                if (!append && !split() && (outcome == Outcome::SyncPending || outcome == Outcome::Published)) {
                    if (!matches(target.parent, pinned)) return EAGAIN;
                } else if (!append && !split()) {
                    // Same-directory rename advances the parent once. The
                    // initramfs replacement also counts unlinking the victim.
                    auto delta = pinned.changes - target.parent.changes;
                    if (delta != 1 && !(target.version && delta == 2)) return EAGAIN;
                }
                target.parent = pinned;
                outcome = Outcome::SyncPending;
                return 0;
            }
            bool original = target.version ? exists && matches(*target.version, document) : !exists;
            if (append && !split() && original && temporary && matches(staged, source)) target.parent = pinned;
            if (outcome == Outcome::SyncPending || outcome == Outcome::Published ||
                !matches(target.parent, pinned) || !original || !temporary || !matches(staged, source))
                return EAGAIN;
            if (split()) {
                if (int rc = check_destination(directory, target.path.c_str() + target.path.rfind('/') + 1)) return rc;
                if (epoch != szpont_tree_epoch()) continue;
            }
            outcome = Outcome::Unpublished;
            return 0;
        }
        return EAGAIN;
    }

    int synchronize(int directory, ExportJournal &journal) {
        if (int cause = inspect(directory)) return cause;
        int result = fsync(directory) ? errno : 0;
        if (int cause = inspect(directory)) return cause;
        if (result) return result;
        if (outcome != Outcome::SyncPending) return EAGAIN;
        outcome = Outcome::Published;
        synced = true; // Journal cleanup is separate from durable publication.
        auto pending = record();
        pending.outcome = Outcome::HistoryPending;
        pending.owner = time(nullptr);
        // Never retire the sync checkpoint until the registration intent is durable.
        history_error = journal.store(id, pending, manifest);
        if (history_error) return history_error;
        history_error = history.remember(journal, id, pending);
        if (history_error) return 0;
        return journal.erase(id, manifest);
    }

    int publish(int directory, ExportJournal &journal, bool allow_split) {
        if (split() && !allow_split) return EAGAIN;
        if (fsync(directory)) return errno;
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            if (int rc = journal.verify(id, manifest)) return rc;
            if (int rc = check_space(directory, true)) return rc;
            if (int rc = check_destination(directory, target.path.c_str() + target.path.rfind('/') + 1)) return rc;
            if (cancelled) return ECANCELED;
            // Check inside the publication epoch as well: journal I/O can
            // outlast the source check performed before staging.
            if (diagnostics && !diagnostics->current()) {
                stale_positions = true;
                return EAGAIN;
            }
            outcome = Outcome::Ambiguous;
            int failure = szpont_publish_sibling(temp.c_str(), target.path.c_str(), &staged,
                target.version ? &*target.version : nullptr, &target.parent, epoch) ? errno : 0;
            if (append && failure == EAGAIN) outcome = Outcome::Unpublished;
            if (int rc = inspect(directory)) return rc;
            if (outcome == Outcome::SyncPending) {
                // Even if checkpointing fails, the prepared record and the
                // two names prove publication. Always try the directory sync.
                journal.store(id, record(), manifest);
                return synchronize(directory, journal);
            }
            if (!failure) return EAGAIN;
            if (failure != EAGAIN || epoch == szpont_tree_epoch()) return failure;
        }
        return EAGAIN;
    }

    int recover() {
        const bool allow_split = std::exchange(split_approved, false);
        ExportJournal journal;
        if (int rc = journal.acquire(false)) return rc;
        ExportJournal::Record r{};
        std::string pins;
        bool scan = action == Action::Discover || (action == Action::Review && !manifest.filesystem);
        if (scan) {
            if (int rc = journal.next(id, r, manifest, action == Action::Discover)) return rc;
            if (action == Action::Discover) { outcome = r.outcome; return 0; }
        } else {
            // Never act on a stale dialog after another instance resolved it.
            if (int rc = journal.load(id, r, manifest, &pins)) {
                if (rc == ENOENT || rc == EAGAIN) manifest = {};
                return rc;
            }
            if (r.outcome == Outcome::HistoryPending) { manifest = {}; return EAGAIN; }
            if (action == Action::Forget) return journal.erase(id, manifest);
        }
        // Keep a previously observed publication and its exact directory
        // revision even if the durable record predates the rename.
        if (outcome != Outcome::SyncPending) restore(r);
        int directory = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (directory < 0) return errno;
        FileGuard guard{directory};
        if (journal.contains(directory)) return EACCES;
        if (int cause = inspect(directory)) return cause;
        if (positions && outcome == Outcome::Unpublished && !diagnostics) {
            if (scan) {
                if (int rc = journal.load(id, r, manifest, &pins)) return rc;
            }
            legacy_positions = pins.empty();
            if (!legacy_positions) {
                auto batch = std::make_shared<DocumentOpen::Diagnostics>();
                if (!batch->restore_checkpoint(pins)) return EINVAL;
                diagnostics = std::move(batch);
            }
        }
        if (diagnostics && outcome == Outcome::Unpublished && !diagnostics->current()) return EAGAIN;
        if (action == Action::Review) return 0;
        if (int rc = journal.sync()) return rc;
        if (outcome == Outcome::Unpublished) return publish(directory, journal, allow_split);
        return synchronize(directory, journal);
    }

    int prepare_append(int directory, const char *leaf) {
        if (!target.version) return EAGAIN;
        if (selected.st_size < 0 || size_t(selected.st_size) > max_text_bytes) return EFBIG;
        int fd = openat(directory, leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return errno;
        FileGuard guard{fd};
        file_version_t current{};
        if (fversion(fd, &current) || !matches(*target.version, current)) return EAGAIN;
        std::string bytes(selected.st_size, '\0');
        for (size_t pos = 0; pos < bytes.size();) {
            if (cancelled) return ECANCELED;
            auto n = read(fd, bytes.data() + pos, std::min<size_t>(65536, bytes.size() - pos));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n ? errno : EAGAIN;
            pos += n;
        }
        char extra;
        ssize_t tail;
        do { tail = read(fd, &extra, 1); } while (tail < 0 && errno == EINTR);
        if (tail < 0) return errno;
        if (tail || fversion(fd, &current) || !matches(*target.version, current)) return EAGAIN;
        int rc = document.prepare(bytes, snapshot, format, alternate, unsupported, cancelled);
        if (!rc && reprepare && encoded && bytes != image()) return EAGAIN;
        if (!rc) {
            if (!frozen) text.swap(bytes);
            encoded = true;
            reprepare = false;
        }
        if (int cause = check_destination(directory, leaf)) return cause;
        return rc;
    }

    int save() {
        const bool allow_split = std::exchange(split_approved, false);
        if (cancelled) return ECANCELED;
        if (diagnostics && !diagnostics->revalidate(cancelled)) {
            if (cancelled) return ECANCELED;
            stale_positions = true;
            return EAGAIN;
        }
        // Allocate before creating the staging file. The checkpoint is needed
        // only until publication; subsequent sync/history records are compact.
        auto pins = diagnostics ? diagnostics->checkpoint() : std::string{};
        if (append && !target.version) return EINVAL;
        if (!encoded && !append) {
            if (int rc = format.convert(text, unsupported, cancelled)) return rc;
            encoded = true;
            // Size the final bytes (including BOM and line endings) before
            // asking the picker to assess any destination.
            if (target.path.empty()) return 0;
        }
        const auto &path = target.path;
        auto slash = path.rfind('/');
        if (slash == std::string::npos || slash + 1 == path.size()) return EINVAL;
        folder = path.substr(0, slash ? slash : 1);
        const char *leaf = path.c_str() + slash + 1;
        temp = folder + (folder == "/" ? "" : "/") + ".szponterm-XXXXXXXXXXXX";
        if (temp.size() >= 256 || path.size() >= 256) return ENAMETOOLONG;
        int directory = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (directory < 0) return errno;
        FileGuard guard{directory};
        file_version_t current{};
        if (fversion(directory, &current)) return errno;
        if (!same_object(target.parent, current)) return EAGAIN;
        if (int cause = check_destination(directory, leaf)) return cause;
        if (append && (!encoded || reprepare)) {
            if (int rc = prepare_append(directory, leaf)) return rc;
        }
        if (int rc = ExportRecovery::capacity(folder, image().size())) return rc;
        ExportJournal journal;
        if (split() && !confirmed) {
            // First use can create the journal in the destination directory.
            // Pin the revision shown for approval after that change.
            if (int rc = journal.acquire(true)) return rc;
            if (journal.contains(directory)) return EACCES;
            if (fversion(directory, &target.parent)) return errno;
        }
        // Return to the UI for consent before creating any staging file.
        if (target.version && !confirmed) return 0;
        if (cancelled) return ECANCELED;
        if (split() && (!allow_split || !matches(target.parent, current))) return EAGAIN;
        if (int rc = journal.acquire(true)) return rc;
        if (journal.contains(directory)) return EACCES;
        // Creating the journal can change HOME. Pin the staging interval
        // after that operation without refreshing a hard-link approval.
        if (fversion(directory, &current)) return errno;
        if (!same_object(target.parent, current) || (split() && !matches(target.parent, current))) return EAGAIN;
        target.parent = current;
        int out = -1;
        for (int attempt = 0; attempt < 16; ++attempt) {
            unsigned char random[12];
            if (getentropy(random, sizeof(random))) return errno;
            for (size_t i = 0; i < sizeof(random); ++i)
                temp[temp.size() - sizeof(random) + i] = "0123456789abcdef"[random[i] & 15];
            if (temp == path) continue;
            out = openat(directory, temp.c_str() + temp.rfind('/') + 1,
                         O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_RDWR, 0600);
            if (out >= 0) break;
            if (errno != EEXIST) return errno;
        }
        if (out < 0) return EEXIST;
        // Capture the directory revision immediately after our exclusive
        // create, before the potentially long write and read-back.
        int result = fversion(directory, &current) ? errno : 0;
        // Only our exclusive create may advance the approved directory.
        if (!result && (!same_object(target.parent, current) ||
            current.changes != target.parent.changes + 1)) result = EAGAIN;
        if (!result) {
            target.parent = current;
            // Journal initialization and exclusive creation may themselves
            // consume the last free blocks. Recheck the pinned name as well.
            result = check_space(directory, false);
            if (!result) result = check_destination(directory, leaf);
            if (!result) result = stage(out, staged);
        }
        if (result && !staged.filesystem) fversion(out, &staged);
        if (close(out) && !result) result = errno;

        // A durable checkpoint must refer to a durable staging name.
        if (!result && (append || split() || positions) && fsync(directory)) result = errno;
        if (!result && (append || split())) result = check_destination(directory, leaf);
        if (!result && cancelled) result = ECANCELED;
        if (!result) {
            id = temp.substr(temp.size() - 12);
            result = journal.store(id, record(), manifest, pins);
            if (result && manifest.filesystem) return result;
            if (!result) {
                result = inspect(directory);
                if (!result && outcome == Outcome::SyncPending) return synchronize(directory, journal);
                if (!result) result = publish(directory, journal, allow_split);
                // The lock excludes recovery by another instance. Only a
                // rejected publication with its exact staging file intact
                // can give ownership back to the frozen in-memory export.
                if (outcome != Outcome::Unpublished || !ExportRecovery::destination_error(result) ||
                    journal.verify(id, manifest) || szpont_lversion(temp.c_str(), &current) ||
                    !matches(staged, current) || journal.erase(id, manifest)) return result;
                manifest = {};
            }
            id.clear();
        }
        // Only incomplete writes are disposable. A checkpoint owns its file.
        for (int attempt = 0; staged.filesystem && attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            if (fversion(directory, &current) || !same_object(target.parent, current)) break;
            if (!szpont_publish_sibling(temp.c_str(), nullptr, &staged, nullptr, &current, epoch) || errno != EAGAIN) break;
        }
        return result;
    }
};

static bool paste_control(uint32_t cp) {
    return cp < 32 || (cp >= 0x7f && cp <= 0x9f) || (cp >= 0x2028 && cp <= 0x202e) ||
           (cp >= 0x2066 && cp <= 0x2069) || cp == 0x200e || cp == 0x200f || cp == 0x061c;
}

struct TerminalWidget::DocumentJob {
    struct Selection {
        FilePicker::OpenFile file;
        std::string folder;
    };
    DocumentPaste kind;
    std::optional<X11Backend::SelectionData> clipboard;
    std::weak_ptr<TerminalSession> target;
    std::vector<Selection> selected;
    std::string text, alternate_text;
    const char *encoding{}, *alternate_encoding{}, *error{};
    size_t bytes{}, breaks{};
    bool controls{};
    uint64_t epoch{};
    pid_t foreground{};
    std::atomic<bool> cancelled{}, done{};
    pthread_t thread{};
    TimerId timer{};
    bool running{};

    ~DocumentJob() {
        // Application shutdown can discard the completion timer.
        if (running) {
            cancelled = true;
            pthread_join(thread, nullptr);
        }
    }

    static bool matches(const file_version_t &expected, const file_version_t &actual) {
        return ExportJob::same_object(expected, actual) && expected.changes == actual.changes;
    }

    bool current() const {
        file_version_t version{};
        for (const auto &[file, folder] : selected) {
            if (cancelled || szpont_lversion(folder.c_str(), &version) || !matches(file.parent, version) ||
                szpont_lversion(file.path.c_str(), &version) || !matches(file.version, version)) return false;
        }
        return !selected.empty();
    }

    static constexpr auto changed = "Paste cancelled: document or folder changed";
    static constexpr auto too_large = "Document exceeds the 1 MiB paste limit";

    const char *load() {
        if (clipboard) {
            X11Backend::FileOffer offer;
            if (!X11Backend::decode_files(clipboard->format, clipboard->bytes, offer))
                return "Invalid clipboard file list";
            // Copy and cut both describe names only. Never acquire or complete a cut.
            selected.reserve(offer.files.size());
            for (auto &source : offer.files)
                selected.push_back({{std::move(source.path), source.version, {}}, {}});
        }
        for (auto &[file, folder] : selected) {
            if (cancelled) return nullptr;
            const auto &path = file.path;
            auto slash = path.rfind('/');
            if (path.empty() || path.front() != '/' || slash + 1 == path.size() || path.find('\0') != path.npos)
                return "Invalid local document path";
            if (kind == DocumentPaste::Paths) {
                // Quoting cannot stop the terminal line discipline from acting on control bytes.
                if (!Utf8::valid(path)) return "Document path is not valid UTF-8";
                for (size_t i = 0; i < path.size();)
                    if (paste_control(StringUtils::decode_utf8(path, i))) return "Control character in document path";
                if (!append_path_argument(text, path)) return "Paths exceed the 1 MiB paste limit";
            }
            folder = path.substr(0, slash ? slash : 1);
            if (clipboard) {
                // Standard URI offers lack revision tokens. Preserve native tokens
                // so current() rejects replacements since the original copy.
                if (szpont_lversion(folder.c_str(), &file.parent) ||
                    (!file.version.filesystem && szpont_lversion(path.c_str(), &file.version))) return changed;
            }
        }
        if (kind == DocumentPaste::Paths) return current() ? nullptr : changed;

        const auto &[source, folder] = selected.front();
        const auto &path = source.path;
        auto slash = path.rfind('/');
        int dir = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) return errno == EACCES || errno == EPERM ? "Access denied" : "Cannot open document folder";
        FileGuard directory{dir};
        file_version_t version{};
        if (fversion(dir, &version) || !matches(source.parent, version) || !current()) return changed;
        int fd = openat(dir, path.c_str() + slash + 1, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return errno == EACCES || errno == EPERM ? "Access denied" : "Cannot open document";
        FileGuard file{fd};
        struct stat st{};
        if (fversion(fd, &version) || !matches(source.version, version)) return changed;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0) return "Select a regular text file";
        bytes = st.st_size;
        if (bytes > paste_limit) return too_large;
        std::string raw(bytes, '\0');
        for (size_t pos = 0; pos < bytes;) {
            if (cancelled) return nullptr;
            auto n = read(fd, raw.data() + pos, std::min<size_t>(65536, bytes - pos));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return "Cannot read document";
            if (!n) return changed;
            pos += n;
        }
        char extra;
        ssize_t tail;
        do { tail = read(fd, &extra, 1); } while (tail < 0 && errno == EINTR);
        if (tail < 0) return "Cannot read document";
        if (tail || fversion(fd, &version) || !matches(source.version, version) ||
            fversion(dir, &version) || !matches(source.parent, version) || !current()) return changed;
        return decode(raw);
    }

    const char *decode(std::string_view raw) {
        bool le = raw.substr(0, 2) == "\xff\xfe", wide = le || raw.substr(0, 2) == "\xfe\xff";
        bool bom = raw.substr(0, 3) == "\xef\xbb\xbf";
        encoding = wide ? (le ? "UTF-16 LE" : "UTF-16 BE") : (bom ? "UTF-8 BOM" : "UTF-8");
        raw.remove_prefix(wide ? 2 : bom ? 3 : 0);
        namespace Legacy = SzpontDesktop::LegacyText;
        const Legacy::CodePage *page = nullptr, *alternate = nullptr;
        if (!wide && !Utf8::valid(raw)) {
            if (bom) return "Invalid UTF-8 document";
            // As in FilePicker, prefer the reading with more Polish letters.
            // Probe the entire snapshot: even a late C1 byte rules out Latin-2.
            constexpr std::u32string_view polish = U"ĄĆĘŁŃÓŚŹŻąćęłńóśźż";
            bool latin2 = true, differs = false;
            int preference = 0;
            for (unsigned char byte : raw) {
                if (cancelled) return nullptr;
                auto w = Legacy::windows1250.decode(byte), l = Legacy::iso88592.decode(byte);
                if (!w && !l) return "Binary document or undefined character";
                if (!l) latin2 = false;
                if (w == l) continue;
                differs = true;
                preference += (polish.find(w) != polish.npos) - (polish.find(l) != polish.npos);
            }
            page = &Legacy::windows1250;
            encoding = "Windows-1250";
            if (latin2 && differs) {
                alternate = &Legacy::iso88592;
                alternate_encoding = "ISO-8859-2";
                if (preference < 0) {
                    std::swap(page, alternate);
                    std::swap(encoding, alternate_encoding);
                }
                alternate_text.reserve(raw.size());
            }
        }
        constexpr auto invalid = "Invalid UTF-16 document";
        if (wide && raw.size() % 2) return invalid;
        auto unit = [&](size_t i) -> unsigned {
            unsigned char a = raw[i], b = raw[i + 1];
            return le ? a + 256u * b : b + 256u * a;
        };
        text.reserve(raw.size());
        bool cr = false;
        for (size_t i = 0; i < raw.size();) {
            if (cancelled) return nullptr;
            unsigned cp;
            if (page) cp = page->decode(raw[i++]);
            else if (!wide) cp = StringUtils::decode_utf8(raw, i);
            else {
                cp = unit(i);
                i += 2;
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    if (i == raw.size() || unit(i) < 0xdc00 || unit(i) > 0xdfff) return invalid;
                    cp = 0x10000 + ((cp - 0xd800) << 10) + unit(i) - 0xdc00;
                    i += 2;
                } else if (cp >= 0xdc00 && cp <= 0xdfff) return invalid;
            }
            if (cr && cp == '\n') { cr = false; continue; }
            cr = cp == '\r';
            if (cr || cp == '\n') { cp = '\n'; ++breaks; }
            else if ((cp < 32 && cp != '\t') || (cp >= 127 && cp < 160))
                return "Binary document or unsupported control characters";
            else if (paste_control(cp)) controls = true;
            if (cp < 128) text.push_back(static_cast<char>(cp));
            else text += Utf8::encode(cp);
            // Both pages share ASCII (including normalized newlines); all
            // differing scalars passed the printable-byte probe above.
            if (alternate) {
                if (cp < 128) alternate_text.push_back(static_cast<char>(cp));
                else alternate_text += Utf8::encode(alternate->decode(raw[i - 1]));
            }
            if (text.size() > paste_limit || alternate_text.size() > paste_limit) return too_large;
        }
        return text.empty() ? "Document is empty" : nullptr;
    }
};

TerminalWidget::TerminalWidget(Mode mode) : Widget("TerminalWidget"), mode_(mode) {
    set_focusable(mode == Mode::Interactive);
    set_wants_tab(mode == Mode::Interactive);

    translate_controls();
    search_box_->set_visible(false);
    search_case_->set_visible(false);
    search_words_->set_visible(false);
    search_regex_->set_visible(false);
    search_copy_->set_visible(false);
    search_export_->set_visible(false);
    search_prev_->set_visible(false);
    search_next_->set_visible(false);
    search_close_->set_visible(false);

    search_box_->on_text_changed.connect([this](const std::string &) { run_search(); });
    search_box_->on_return_pressed.connect([this](const std::string &) { run_search(1); });
    auto change_mode = [this](bool) {
        if (bookmarks_) return; // Restore all three options before rebuilding the index.
        run_search(0, true);
        search_box_->set_focus();
    };
    search_case_->on_toggled.connect(change_mode);
    search_words_->on_toggled.connect(change_mode);
    search_regex_->on_toggled.connect(change_mode);
    search_copy_->on_click.connect([this]() { copy_match(); search_box_->set_focus(); });
    search_export_->on_click.connect([this] { export_text(TerminalSession::ExportRange::MatchingLines); });
    search_prev_->on_click.connect([this]() { run_search(-1); });
    search_next_->on_click.connect([this]() { run_search(1); });
    search_close_->on_click.connect([this]() { toggle_search(); });

    add_child(search_box_);
    add_child(search_case_);
    add_child(search_words_);
    add_child(search_regex_);
    add_child(search_copy_);
    add_child(search_export_);
    add_child(search_prev_);
    add_child(search_next_);
    add_child(search_close_);

    auto &tm = ThemeManager::instance();
    // weak_from_this() is not bound yet during construction. Check the token
    // before accessing this, then pin the widget across reentrant UI calls.
    auto observe = [this, life = std::weak_ptr(observer_lifetime_)](auto callback) {
        return [this, life, callback](auto &&...) {
            if (life.expired()) return;
            auto owner = weak_from_this().lock();
            callback();
        };
    };
    region_conn_ = tm.region_changed.connect(observe([this] { translate_controls(); }));
    if (mode_ == Mode::Interactive) {
        add_menu_action("Open selection  Ctrl+Shift+E", [this] { open_selection(false); });
        add_menu_action("Show in folder  Ctrl+Shift+G", [this] { open_selection(true); });
        add_menu_action("Paste document…  Ctrl+Shift+I", [this] { pick_document(DocumentPaste::Contents); });
        add_menu_action("Insert paths…  Ctrl+Shift+B", [this] { pick_document(DocumentPaste::Paths); });
        add_menu_action("Insert clipboard paths  Ctrl+Alt+B", [this] { paste_clipboard_paths(); });
        add_menu_action("Browse history  Ctrl+Shift+M", [this] { toggle_history(); });
        add_menu_action("Document links  Ctrl+Shift+L", [this] { review_documents(); });
        add_menu_action("Export selection…  Ctrl+Shift+S", [this] { export_text(TerminalSession::ExportRange::Selection); });
        add_menu_action("Export history…  Ctrl+Shift+H", [this] { export_text(TerminalSession::ExportRange::History); });
        add_menu_action("Export matching lines…", [this] { export_text(TerminalSession::ExportRange::MatchingLines); });
        add_menu_action("Export / append command output…", [this] { begin_export(std::nullopt); });
        add_menu_action("Recent exports…", [this] { recent_exports(); });
        add_menu_action("Review unfinished exports…", [this] { find_export(false); });
        builtin_menu_count_ = menu_items_.size();
        replace_dialog_ = std::make_shared<DialogPanel>();
        add_child(replace_dialog_);
        replace_dialog_->on_dismissed.connect([this] {
            refresh_dialog_ = {};
            if (is_visible()) focus_input();
            if (auto job = std::move(transcript_replace_)) {
                // The Replace callback runs after dismissal.
                Application::instance()->set_timeout(0, [weak = weak_from_this(), job] {
                    auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
                    if (self && !self->export_needs_review() && !job->confirmed && !job->copy_only) self->notify_transcript_cancelled();
                });
            }
        });
        auto &profiles = TerminalProfiles::instance();
        profile_ = profiles.current();
        term_conn_ = profiles.changed.connect(observe([this] { apply_profile(TerminalProfiles::instance().current()); }));
    }
    sync_profile_defaults();
    update_font_metrics();
    theme_conn_ = tm.changed.connect(observe([this] { apply_profile(profile_); }));
}

TerminalWidget::~TerminalWidget() {
    observer_lifetime_.reset();
    ThemeManager::instance().region_changed.disconnect(region_conn_);
    ThemeManager::instance().changed.disconnect(theme_conn_);
    if (term_conn_) TerminalProfiles::instance().changed.disconnect(term_conn_);
    cancel_export();
    if (starting_ && start_timer_ && Application::instance()) {
        Application::instance()->unwatch_fd(starting_->ready_fd_);
        Application::instance()->cancel_timer(start_timer_);
    }
    if (export_timer_ && Application::instance()) Application::instance()->cancel_timer(export_timer_);
    stop_events();
}

void TerminalWidget::request_close(TerminalSession::Activity reviewed) {
    if (export_needs_review()) return review_export();
    if (export_pending()) return show_notice("Finish or cancel export before closing");
    auto session = state_.session;
    if (reviewed.leader <= 1 || session->closing() || reviewed.leader != session->child_pid()) return;
    close_requested_ = true;
    cancel_export();
    stop_drag();
    session->begin_close(std::move(reviewed));
    cancel_paste();
    if (auto *app = Application::instance()) app->watch_writable(session->master_fd(), false);
}

void TerminalWidget::stop_events() {
    stop_drag();
    if (document_) cancel_paste();
    state_.requesting_paste = false;
    state_.review.reset();
    auto &session = *state_.session;
    session.end_update();
    session.cancel_resize();
    if (auto *app = Application::instance()) {
        if (session.master_fd() >= 0) app->unwatch_fd(session.master_fd());
        if (blink_timer_) app->cancel_timer(blink_timer_);
        if (child_timer_) app->cancel_timer(child_timer_);
        if (bell_timer_) app->cancel_timer(bell_timer_);
        X11Backend::instance().cancel_pastes(&session);
    }
    blink_timer_ = child_timer_ = bell_timer_ = 0;
    bell_flash_ = false;
}

bool TerminalWidget::cursor_focused() const {
    return mode_ == Mode::Preview || state_.session->input_focused_;
}

void TerminalWidget::sync_blink() {
    const auto &session = *state_.session;
    auto *app = Application::instance();
    if (!cursor_focused() || !session.cursor_visible() || !session.cursor_blink() ||
        state_.browse || session.scroll_offset() || (mode_ != Mode::Preview && !session.alive())) {
        if (app && blink_timer_) app->cancel_timer(blink_timer_);
        blink_timer_ = 0;
        reset_blink();
    } else if (app && !blink_timer_) {
        reset_blink();
        blink_timer_ = app->set_interval(520, [this] { tick_cursor_blink(); });
    }
}

void TerminalWidget::set_preview(const TerminalProfile &draft, std::string_view sample) {
    if (mode_ != Mode::Preview) return;
    preview_sample_ = sample;
    apply_profile(draft);
}

void TerminalWidget::add_menu_action(std::string label, std::function<void()> action) {
    menu_items_.push_back(std::move(label));
    menu_actions_.push_back(std::move(action));
}

void TerminalWidget::sync_profile_defaults() {
    auto pal = profile_palette();
    state_.session->profile_colors_ = {pal.fg.to_argb(), pal.bg.to_argb(), pal.cursor.to_argb()};
    state_.session->profile_shape_ = profile_.cursor_style == "underline" ? CursorShape::Underline :
                                     profile_.cursor_style == "beam" ? CursorShape::Beam : CursorShape::Block;
    state_.session->profile_blink_ = profile_.cursor_blink;
}

TerminalWidget::Palette TerminalWidget::profile_palette() const {
    auto &theme = current_theme();
    Palette pal{
        theme.background(),
        theme.text_primary(),
        theme.accent(),
        theme.accent_text(),
        theme.surface(),
        theme.surface_border(),
        theme.accent()
    };
    if (profile_.palette == "emerald") {
        pal.bg = Color::from_hex("#06120E");
        pal.fg = Color::from_hex("#DCFCE7");
        pal.cursor = Color::from_hex("#22E568");
        pal.cursor_text = Color::from_hex("#04210E");
        pal.accent = pal.cursor;
    } else if (profile_.palette == "cyber") {
        pal.bg = Color::from_hex("#091119");
        pal.fg = Color::from_hex("#E2F1F8");
        pal.cursor = Color::from_hex("#22D3EE");
        pal.cursor_text = Color::from_hex("#041E26");
        pal.accent = pal.cursor;
    } else if (profile_.palette == "contrast") {
        pal.bg = Color::from_hex("#000000");
        pal.fg = Color::from_hex("#FFFFFF");
        pal.cursor = Color::from_hex("#5EEAD4");
        pal.cursor_text = Color::from_hex("#000000");
        pal.accent = pal.cursor;
    }
    return pal;
}

Size TerminalWidget::chrome_size() const {
    int pad = profile_.padding == "compact" ? ui_px(8) : (profile_.padding == "relaxed" ? ui_px(18) : ui_px(12));
    int bot_h = profile_.status_bar ? ui_px(24) : 0;
    int sb_w = ui_px(10);
    return {pad * 2 + sb_w, bot_h + pad * 2};
}

void TerminalWidget::update_font_metrics() {
    int pt = font_size_override_ > 0 ? font_size_override_ : profile_.font_size;
    pt = std::clamp(pt, 10, 28);
    mono_font_ = Font("DejaVu Sans Mono", ui_px(pt), FontWeight::Regular);

    auto fm = FontDatabase::instance().get_metrics(mono_font_);
    BitmapSurface dummy(1, 1);
    Painter p(dummy);
    int w = p.measure_text("M", mono_font_).width;
    cell_w_ = std::max(5, w);
    cell_h_ = std::max(10, fm.height + ui_px(3));
    baseline_ = fm.ascent + ui_px(1);

    ascii_cache_.fill(nullptr);
    ascii_resolved_.fill(false);
    unicode_cache_.clear();
}

std::shared_ptr<GlyphBitmap> TerminalWidget::resolve_glyph(uint32_t codepoint) {
    if (codepoint < 32) return nullptr;
    if (codepoint < 127) {
        if (!ascii_resolved_[codepoint]) {
            ascii_resolved_[codepoint] = true;
            uint32_t gi = FontDatabase::instance().glyph_index(mono_font_, codepoint);
            if (gi) ascii_cache_[codepoint] = GlyphCache::instance().get_glyph(mono_font_, gi);
        }
        return ascii_cache_[codepoint];
    }
    auto it = unicode_cache_.find(codepoint);
    if (it != unicode_cache_.end()) return it->second;
    uint32_t gi = FontDatabase::instance().glyph_index(mono_font_, codepoint);
    std::shared_ptr<GlyphBitmap> bmp;
    if (gi) bmp = GlyphCache::instance().get_glyph(mono_font_, gi);
    if (unicode_cache_.size() > 1024) unicode_cache_.clear();
    unicode_cache_[codepoint] = bmp;
    return bmp;
}

void TerminalWidget::apply_profile(const TerminalProfile &next) {
    if (next.font_size != profile_.font_size) font_size_override_ = 0;
    profile_ = next;
    sync_profile_defaults();
    update_font_metrics();
    state_.session->set_scrollback_limit(profile_.scrollback);
    update_layout_metrics();
    sync_blink();
    update();
}

void TerminalWidget::update_layout_metrics() {
    const int pad = profile_.padding == "compact" ? ui_px(8) : (profile_.padding == "relaxed" ? ui_px(18) : ui_px(12));
    const int bot_h = profile_.status_bar ? ui_px(24) : 0;
    const int sb_w = ui_px(10);

    status_rect_ = {0, std::max(0, height() - bot_h), width(), bot_h};
    canvas_rect_ = {0, 0, width(), std::max(cell_h_ + 2 * pad, height() - bot_h)};
    scrollbar_rect_ = {std::max(0, width() - sb_w), canvas_rect_.y, sb_w, canvas_rect_.height};
    grid_rect_ = {pad, canvas_rect_.y + pad,
                  std::max(cell_w_, canvas_rect_.width - 2 * pad - sb_w),
                  std::max(cell_h_, canvas_rect_.height - 2 * pad)};

    if (width() > 0 && height() > 0 && is_visible()) {
        state_.session->resize(grid_rect_.width / cell_w_, grid_rect_.height / cell_h_,
                               cell_w_, cell_h_);
    } else {
        state_.session->cancel_resize();
    }
    if (mode_ == Mode::Preview) {
        state_.session->feed("\033c");
        state_.session->feed(preview_sample_);
    }

    if (search_open_) {
        int sw = std::min(width() - ui_px(24), ui_px(420));
        bool stacked = sw < ui_px(370);
        int sh = ui_px(stacked ? 174 : 118);
        search_bar_rect_ = {width() - sw - ui_px(16), canvas_rect_.y + ui_px(8), sw, sh};
        int btn = ui_px(26);
        int inner_h = ui_px(28);
        int by = search_bar_rect_.y + ui_px(5);
        int left = search_bar_rect_.x + ui_px(8);
        int available = sw - ui_px(16);
        int split = stacked ? 0 : available * 47 / 100;
        search_case_->arrange({left, by + inner_h, stacked ? available : split, inner_h});
        search_words_->arrange({left + split, by + (stacked ? 2 : 1) * inner_h, available - split, inner_h});
        int options_y = by + (stacked ? 3 : 2) * inner_h;
        int actions_y = options_y + (stacked ? inner_h : 0);
        int actions_width = stacked ? available : std::min(ui_px(242), available * 62 / 100);
        int actions_left = left + available - actions_width;
        int copy_width = actions_width * 45 / 100;
        search_regex_->arrange({left, options_y, stacked ? available : available - actions_width, inner_h});
        search_copy_->arrange({actions_left, actions_y, copy_width, inner_h});
        search_export_->arrange({actions_left + copy_width + ui_px(4), actions_y,
                                 actions_width - copy_width - ui_px(4), inner_h});
        search_close_->arrange({search_bar_rect_.right() - btn - ui_px(6), by, btn, inner_h});
        search_next_->arrange({search_close_->pos().x - btn - ui_px(4), by, btn, inner_h});
        search_prev_->arrange({search_next_->pos().x - btn - ui_px(4), by, btn, inner_h});
        search_box_->arrange({search_bar_rect_.x + ui_px(8), by,
                              std::max(ui_px(80), search_prev_->pos().x - search_bar_rect_.x - ui_px(14)),
                              inner_h});
    }

    metrics_changed();
}

void TerminalWidget::arrange(Rect bounds) {
    if (search_review_ && (bounds.width != width() || bounds.height != height())) search_review_->reset_page();
    if (state_.review && (bounds.width != width() || bounds.height != height())) {
        state_.review->pages.resize(1);
        state_.review->next = 0;
    }
    Widget::arrange(bounds);
    if (replace_dialog_) {
        if (!is_visible() && replace_dialog_->is_visible()) replace_dialog_->dismiss();
        replace_dialog_->arrange({0, 0, width(), height()});
    }
    update_layout_metrics();
}

std::string TerminalWidget::exit_label() const {
    auto status = state_.session->exit_status();
    if (!status) return {};
    if (*status >= 0 && WIFEXITED(*status)) return tr("Exit ") + std::to_string(WEXITSTATUS(*status));
    if (*status >= 0 && WIFSIGNALED(*status)) return tr("Signal ") + std::to_string(WTERMSIG(*status));
    return tr("Exited");
}

void TerminalWidget::restart() {
    if (!finished() || closing() || starting_) return;
    if (export_needs_review()) return review_export();
    start_async(command_, custom_title_, {}, [this](bool ok) {
        if (!ok) show_toast(Message("Restart failed: ") + start_failure_);
    });
}

bool TerminalWidget::start(const std::vector<std::string> &exec_args, const std::string &custom_title,
                           const std::string &directory) {
    return launch(exec_args, custom_title, directory, {});
}

void TerminalWidget::start_async(const std::vector<std::string> &args, const std::string &title,
                                 const std::string &directory, std::function<void(bool)> complete,
                                 std::optional<file_version_t> approved) {
    if (!launch(args, title, directory, complete, approved) && complete) complete(false);
}

bool TerminalWidget::launch(const std::vector<std::string> &exec_args, const std::string &custom_title,
                            const std::string &directory, std::function<void(bool)> complete,
                            std::optional<file_version_t> approved) {
    auto *app = Application::instance();
    if (!app || mode_ != Mode::Interactive || weak_from_this().expired() || state_.session->alive() || starting_ || export_pending()) {
        int code = state_.session->alive() || starting_ || export_pending() ? EBUSY : EINVAL;
        if (export_needs_review()) review_export();
        start_failure_ = std::strerror(code);
        start_error_ = start_failure_.text();
        error(code);
        errno = code;
        return false;
    }
    TerminalProfiles::instance().refresh();
    update_layout_metrics();
    int cols = state_.session->cols();
    int rows = state_.session->rows();

    starting_ = std::make_shared<TerminalSession>();
    starting_->set_scrollback_limit(profile_.scrollback);
    // Capture at launch, including retries and restarts of long-lived widgets.
    // A profile install can precede delivery of the region_changed signal.
    if (!starting_->begin_spawn(cols, rows, profile_.shell, exec_args, custom_title, cell_w_, cell_h_, directory,
                                ThemeManager::instance().region(), approved))
        return commit_start(errno, exec_args, custom_title);
    if (!complete) return commit_start(*starting_->finish_spawn(true), exec_args, custom_title);

    int fd = starting_->ready_fd_;
    std::weak_ptr<TerminalWidget> weak = std::static_pointer_cast<TerminalWidget>(shared_from_this());
    auto check = [weak, app, fd, exec_args, custom_title, complete] {
        auto self = weak.lock();
        if (!self || !self->starting_) return;
        auto code = self->starting_->finish_spawn(false);
        if (!code) return;
        app->unwatch_fd(fd);
        app->cancel_timer(self->start_timer_);
        self->start_timer_ = 0;
        complete(self->commit_start(*code, exec_args, custom_title));
    };
    app->watch_fd(fd, check);
    start_timer_ = app->set_timeout(TerminalSession::spawn_timeout_ms, check);
    return true;
}

bool TerminalWidget::commit_start(int code, const std::vector<std::string> &exec_args,
                                  const std::string &custom_title) {
    auto session = std::move(starting_);
    if (code) {
        const auto &program = exec_args.empty() ? profile_.shell : exec_args.front();
        const char *reason = code == ETIMEDOUT ? "Timed out" : code == EPROTO ? "Incomplete startup report" :
                             code == ENOEXEC ? "Invalid executable" : std::strerror(code);
        start_failure_ = Message(session->spawn_stage()) + ": " + reason + " (" + program + ")";
        start_error_ = start_failure_.text();
        error(code);
        start_failed(start_error_);
        errno = code;
        return false;
    }
    auto *app = Application::instance();
    start_failure_.clear();
    start_error_.clear();
    start_notice_.clear();
    cancel_paste();
    stop_drag();
    cancel_export();
    links_.reset();
    state_ = ViewState(session);
    command_ = exec_args;
    custom_title_ = custom_title;
    close_requested_ = false;
    dragging_scrollbar_ = menu_open_ = false;
    pressed_link_.reset();
    menu_link_.reset();
    click_streak_ = 0;
    toast_text_.clear();
    cursor_blink_on_ = true;
    if (search_open_) toggle_search();
    else update_layout_metrics();
    sync_profile_defaults();
    sync_input_focus();
    int fd = session->master_fd();
    session->on_pty_error = [this](int code) { error(code); };
    session->on_hangup = [this, app, fd] { app->unwatch_fd(fd); cancel_paste(); };
    session->on_dirty = [this] {
        auto &session = state_.session;
        if ((state_.review && state_.review->epoch != session->paste_epoch_) ||
            (document_ && document_->epoch != session->paste_epoch_)) {
            cancel_paste();
            show_toast("Paste cancelled: terminal mode changed");
        }
        auto &frame = session->frame_;
        if (state_.browse) {
            if (session->alt_screen()) state_.browse.reset();
            else if (!frame) reveal_history_cursor();
        }
        if (frame || (drag_timer_ && !session->selection().origin)) stop_drag();
        bool alternate = frame ? frame->alternate : session->alt_screen();
        if (!session->mouse_tracking() || state_.alternate != alternate) {
            state_.mouse_buttons = 0;
            state_.last_mouse = {-1, -1};
        }
        if (state_.alternate != alternate) {
            state_.alternate = alternate;
            pressed_link_.reset();
            reset_blink();
            stop_drag();
            dragging_scrollbar_ = false;
            session->screen_.search_anchor = {-1, 0};
            state_.active_match = -1;
            state_.select_latest = true;
        }
        // A single PTY dispatch can end one frame and begin another.
        if (frame && !std::exchange(frame->needs_paint, false)) return;
        sync_blink();
        if (search_open_ && state_.search && (state_.search_pending ||
            state_.search_revision != session->text_revision_)) refresh_search();
        update();
        if (state_.displayed_title != session->title()) {
            state_.displayed_title = session->title();
            title_changed(state_.displayed_title);
        }
    };
    session->on_write_pending = [fd](bool pending) {
        if (auto *app = Application::instance()) app->watch_writable(fd, pending);
    };
    session->on_input_error = [this](int error) {
        if (error == EMSGSIZE) show_toast("Paste rejected: 1 MiB limit");
        else if (error == EILSEQ) show_toast("Paste rejected: embedded end marker or NUL");
        else show_toast(error == ENOBUFS ? "Terminal input queue full" : "PTY write failed");
        this->error(error);
    };
    session->on_bell = [this, app] {
        // Report every BEL: the tab or window can lose focus during a flash.
        bell();
        if (bell_timer_ || !is_visible()) return;
        bell_flash_ = true;
        update();
        bell_timer_ = app->set_timeout(120, [this] {
            bell_timer_ = 0;
            bell_flash_ = false;
            update();
        });
    };
    session->on_closed = [this](int status) {
        stop_events();
        menu_open_ = false;
        state_.mouse_buttons = 0;
        update();
        process_exited(status);
    };
    // A signal handler may remove the widget during dispatch.
    std::weak_ptr<TerminalWidget> weak = std::static_pointer_cast<TerminalWidget>(shared_from_this());
    app->watch_fd(fd, [weak] {
        if (auto self = weak.lock()) {
            auto session = self->state_.session;
            session->read_pty();
            session->check_exited();
        }
    });
    child_timer_ = app->set_interval(250, [weak] {
        if (auto self = weak.lock()) {
            auto session = self->state_.session;
            session->check_exited();
            if (self->state_.session != session) return;
            if ((self->state_.review && self->state_.review->foreground != session->foreground_group()) ||
                (self->document_ && self->document_->foreground != session->foreground_group())) {
                self->cancel_paste();
                self->show_toast("Paste cancelled: foreground process changed");
            }
        }
    });
    state_.displayed_title = session->title();
    static bool checked_exports = false;
    if (!checked_exports) {
        checked_exports = true;
        find_export(true);
    }
    title_changed(state_.displayed_title);
    update();
    return true;
}

void TerminalWidget::show_search_controls(bool visible) {
    search_box_->set_visible(visible);
    search_case_->set_visible(visible);
    search_words_->set_visible(visible);
    search_regex_->set_visible(visible);
    search_copy_->set_visible(visible);
    search_export_->set_visible(visible && mode_ == Mode::Interactive);
    search_prev_->set_visible(visible);
    search_next_->set_visible(visible);
    search_close_->set_visible(visible);
}

static bool read_search_set(const FilePicker::OpenFile &file, SearchBookmarks::Catalog &entries) {
    auto slash = file.path.rfind('/');
    if (slash == file.path.npos || file.path.front() != '/' || file.path.find('\0') != file.path.npos) return false;
    auto folder = file.path.substr(0, slash ? slash : 1);
    int dir = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return false;
    FileGuard directory{dir};
    file_version_t actual{};
    auto matches = [&](const file_version_t &expected) {
        return SzpontDesktop::DocumentLaunch::same_object(actual, expected) && actual.changes == expected.changes;
    };
    if (fversion(dir, &actual) || !matches(file.parent)) return false;
    int fd = openat(dir, file.path.c_str() + slash + 1, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    FileGuard input{fd};
    return !fversion(fd, &actual) && matches(file.version) && SearchBookmarks::unpack(fd, entries) &&
           !fversion(fd, &actual) && matches(file.version) &&
           !szpont_lversion(file.path.c_str(), &actual) && matches(file.version) &&
           !szpont_lversion(folder.c_str(), &actual) && matches(file.parent);
}

void TerminalWidget::open_bookmarks() {
    if (export_pending() || starting_ || state_.mouse_buttons) return;
    auto panel = std::make_unique<BookmarkPanel>();
    ProfileRead status;
    panel->entries = ProfileIO::read_profile(SearchBookmarks::profile, SearchBookmarks::Catalog{},
                                             SearchBookmarks::load, &status);
    panel->writable = status == ProfileRead::Loaded || status == ProfileRead::Missing;
    if (!panel->writable) panel->message = "Cannot read private bookmarks. F5: retry";
    bookmarks_ = std::move(panel);
    menu_open_ = false;
    stop_drag();
    cancel_paste();
    show_search_controls(false);
    set_focus();
    sync_input_focus();
    update();
}

void TerminalWidget::bookmark_key(KeyEvent &event) {
    using namespace SearchBookmarks;
    using Action = BookmarkPanel::Action;
    auto &panel = *bookmarks_;
    if ((panel.picker && panel.picker->is_visible()) || export_pending()) return;
    auto &entries = panel.entries;
    auto &index = panel.selected;
    auto key = event.keysym();
    bool enter = key == XK_Return || key == XK_KP_Enter;
    auto close_panel = [&] {
        bookmarks_.reset();
        show_search_controls(true);
        search_box_->set_focus();
    };
    update();
    if (key == XK_Escape) {
        if (panel.unconfirmed) return open_bookmarks();
        if (panel.pending) {
            if (panel.pending->step == Merge::Step::CopyName) panel.pending->step = Merge::Step::Conflict;
            else panel.pending.reset();
            panel.message.clear();
            return;
        }
        if (panel.transfer) {
            if (panel.transfer->editing) panel.transfer->editing = false;
            else panel.transfer.reset();
            panel.message.clear();
            return;
        }
        if (panel.action == Action::Browse) return close_panel();
        panel.action = Action::Browse;
        panel.message.clear();
        return;
    }
    if (key == XK_F5 && panel.action == Action::Browse && !panel.transfer) return open_bookmarks();
    if (!panel.writable) return;
    auto message = [&](Message text) { panel.message = std::move(text); };
    if (panel.action == Action::Browse && !panel.transfer) {
        if ((key == XK_e || key == XK_E) && !entries.empty()) {
            panel.transfer = std::make_unique<Transfer>(entries, false, index);
            return message({});
        }
        if (key == XK_i || key == XK_I) {
            auto picker = std::make_shared<FilePicker>("Import search bookmarks", false, "", window(),
                std::vector<FilePicker::Filter>{{"Search bookmarks", {".szb"}}});
            panel.picker = picker;
            picker->set_multiple(true); // Only on_paths supplies both approved versions.
            picker->on_paths.connect([weak = weak_from_this(), origin = std::weak_ptr(picker)]
                (const std::vector<FilePicker::OpenFile> &files) {
                auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
                if (!self || self->closing() || !self->bookmarks_ || self->bookmarks_->picker != origin.lock()) return;
                auto &panel = *self->bookmarks_;
                Catalog source;
                if (files.size() != 1) panel.message = "Select one search bookmark file.";
                else if (!read_search_set(files.front(), source)) panel.message = "Invalid, unreadable or changed bookmark file.";
                else {
                    panel.transfer = std::make_unique<Transfer>(std::move(source), true);
                    panel.message.clear();
                }
                self->set_focus();
                self->update();
            });
            return picker->show();
        }
        if (enter && !entries.empty()) {
            const auto &entry = entries[index];
            search_case_->set_checked(entry.exact);
            search_words_->set_checked(entry.words);
            search_regex_->set_checked(entry.regex);
            search_box_->set_text(entry.query);
            close_panel();
            return run_search(); // Always discard the anchor and index, even for the same query.
        }
        if (!entries.empty() && (key == XK_Left || key == XK_Right)) {
            panel.offset = Utf8::character_step(entries[index].query, panel.offset, key == XK_Left);
            return;
        }
        if (key == XK_Up || key == XK_Down) {
            if (!entries.empty()) index = (index + (key == XK_Down ? 1 : entries.size() - 1)) % entries.size();
        } else if (key == XK_Delete && !entries.empty()) panel.action = Action::Remove;
        else if ((key == XK_r || key == XK_R) && !entries.empty()) {
            panel.name = entries[index].name;
            panel.action = Action::Rename;
        } else if (key == XK_n || key == XK_N || ((key == XK_u || key == XK_U) && !entries.empty())) {
            if (!valid(search_box_->text(), query_limit)) return message("Enter a query of 1–4096 UTF-8 bytes first.");
            if (state_.search && !state_.search->error.empty()) return message(state_.search->error.c_str());
            if (key == XK_n || key == XK_N) {
                panel.name.clear();
                panel.action = Action::Add;
            } else panel.action = Action::Replace;
        } else return;
        panel.offset = 0;
        panel.message.clear();
        return;
    }
    auto edit_name = [&](std::string &text) {
        if (key == XK_BackSpace) text.resize(Utf8::character_step(text, text.size(), true));
        else if (!event.text().empty() && !event.modifiers().ctrl && !event.modifiers().meta) {
            auto name = text + std::string(event.text());
            if (!valid(name, name_limit)) return message("Name must fit in 80 UTF-8 bytes.");
            text = std::move(name);
        } else return;
        panel.message.clear();
    };
    if (panel.transfer && !panel.pending) {
        auto &t = *panel.transfer;
        const auto &entry = t.source[t.row];
        auto &choice = t.choices[t.row];
        auto existing = t.importing ? named(entries, entry.name) : nullptr;
        if (t.editing) {
            if (!enter) return edit_name(panel.name);
            auto name = ProfileIO::trim(panel.name);
            if (!t.available(entries, name)) return message("Enter a new, unused name.");
            choice = {true, name};
            t.editing = false;
        } else if (key == XK_Up || key == XK_Down) {
            t.row = (t.row + (key == XK_Down ? 1 : t.source.size() - 1)) % t.source.size();
            t.offset = t.existing_offset = 0;
        } else if (key == XK_Left || key == XK_Right) {
            t.offset = Utf8::character_step(Merge::preview(entry), t.offset, key == XK_Left);
            if (existing) t.existing_offset = Utf8::character_step(Merge::preview(*existing), t.existing_offset, key == XK_Left);
        } else if (existing && (key == XK_k || key == XK_K)) choice = {};
        else if (existing && (key == XK_r || key == XK_R)) choice = {true, {}};
        else if (t.importing && (key == XK_n || key == XK_N)) {
            panel.name = choice.rename.empty() ? entry.name : choice.rename;
            t.editing = true;
        } else if (key == XK_space) {
            if (existing && !choice.selected) return message("R replace or N rename to import this entry.");
            choice = {!choice.selected, {}};
        } else if (enter) {
            if (!t.count()) return message("Select at least one bookmark.");
            auto draft = std::make_unique<Merge>();
            if (t.importing) draft->base = draft->proposal = entries;
            if (!t.collect(draft->proposal, draft->target)) return message("Cannot create bookmark ID. Retry.");
            if (!t.importing) {
                auto job = std::make_shared<ExportJob>();
                job->session = state_.session;
                job->searches = job->encoded = job->copy_only = true;
                if (!pack(draft->proposal, job->text)) return message("Invalid bookmark selection.");
                close_panel();
                return pick_destination(job);
            }
            if (draft->proposal.size() > capacity) return message("Not enough slots. Select fewer entries (32 total).");
            panel.pending = std::move(draft);
        }
        if (!panel.pending) return message({});
    } else if (!panel.pending) {
        if (!enter) {
            if (panel.action == Action::Add || panel.action == Action::Rename) edit_name(panel.name);
            return;
        }
        auto draft = std::make_unique<Merge>();
        draft->base = draft->proposal = entries;
        auto &next = draft->proposal;
        if (panel.action == Action::Add || panel.action == Action::Rename) {
            auto name = ProfileIO::trim(panel.name);
            if (!valid(name, name_limit)) return message("Enter a name.");
            if (named(entries, name)) return message("Name already used. Choose another.");
            if (panel.action == Action::Add) {
                auto &added = next.emplace_back();
                added.id = new_id();
                if (added.id.empty()) return message("Cannot create bookmark ID. Enter: retry");
                added.name = name;
            } else next[index].name = name;
        }
        draft->target = panel.action == Action::Add ? next.back().id : entries[index].id;
        if (panel.action == Action::Remove) next.erase(next.begin() + index);
        else if (panel.action != Action::Rename) {
            auto &entry = panel.action == Action::Add ? next.back() : next[index];
            entry.query = search_box_->text();
            entry.exact = search_case_->is_checked();
            entry.words = search_words_->is_checked();
            entry.regex = search_regex_->is_checked();
        }
        panel.pending = std::move(draft);
    } else {
        auto &m = *panel.pending;
        if (m.step == Merge::Step::CopyName) {
            if (!enter) return edit_name(m.copy_name);
            if (!m.resolve(Merge::Choice::Both)) return message("Enter a new, unused name.");
        } else if (m.step == Merge::Step::Conflict) {
            auto local = m.local_version(), disk = m.disk_version();
            if (key == XK_Left || key == XK_Right) {
                if (local) m.local_offset = Utf8::character_step(Merge::preview(*local), m.local_offset, key == XK_Left);
                if (disk) m.disk_offset = Utf8::character_step(Merge::preview(*disk), m.disk_offset, key == XK_Left);
                return;
            }
            if (key == XK_l || key == XK_L) m.resolve(Merge::Choice::Local);
            else if (key == XK_d || key == XK_D) m.resolve(Merge::Choice::Disk);
            else if ((key == XK_b || key == XK_B) && local && disk) {
                if (local->name != disk->name && !named(m.merged, local->name)) m.copy_name = local->name;
                m.step = Merge::Step::CopyName;
            }
            else return;
        } else if (m.step == Merge::Step::Limit) {
            if (key == XK_Up || key == XK_Down) {
                m.row = (m.row + (key == XK_Down ? 1 : m.merged.size() - 1)) % m.merged.size();
                m.local_offset = 0;
            } else if (key == XK_Left || key == XK_Right)
                m.local_offset = Utf8::character_step(m.merged[m.row].query, m.local_offset, key == XK_Left);
            else if (key == XK_space) m.omitted[m.row] = !m.omitted[m.row];
            else if (enter) {
                if (m.kept() > capacity) return message("Omit more entries to fit 32 slots.");
                m.accept_limit();
            } else return;
        } else if (!enter && key != XK_F5) return;
    }
    panel.message.clear();
    auto &m = *panel.pending;
    if (m.step != Merge::Step::Publish) return;
    // Bound retries on a busy profile; keep the rebased draft for a manual retry.
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (m.proposal.size() <= capacity) {
            std::string error;
            auto result = panel.unconfirmed ? ProfileSave::Indeterminate : SearchBookmarks::save(m.base, m.proposal, error);
            if (result == ProfileSave::Indeterminate || result == ProfileSave::PublishedUnsynced) {
                panel.unconfirmed = true;
                if (!confirm_publication(m.proposal)) return message("Unconfirmed. Enter: check again   Esc: reload disk");
                m.base = m.proposal;
                panel.unconfirmed = false;
                result = ProfileSave::Saved;
            }
            if (result == ProfileSave::Saved) {
                entries = std::move(m.base);
                panel.offset = 0;
                index = entries.empty() ? 0 : std::min(index, entries.size() - 1);
                if (auto selected = identified(entries, m.target)) index = selected - entries.data();
                panel.pending.reset();
                panel.transfer.reset();
                panel.action = Action::Browse;
                return message("Bookmarks saved");
            }
            if (result != ProfileSave::Conflict) return message(error.c_str());
        }
        ProfileRead status;
        auto latest = ProfileIO::read_profile(profile, Catalog{}, SearchBookmarks::load, &status);
        if (status != ProfileRead::Loaded && status != ProfileRead::Missing)
            return message("Cannot read the latest bookmarks.");
        m.rebase(std::move(latest));
        if (m.step != Merge::Step::Publish) return;
    }
    message("Bookmarks keep changing. Draft retained.");
}

void TerminalWidget::paint_bookmarks(Painter &p) {
    using Action = BookmarkPanel::Action;
    const auto &panel = *bookmarks_;
    const auto &entries = panel.entries;
    auto &theme = current_theme();
    const int h = ui_px(24), pad = ui_px(8), w = width() - 2 * pad;
    p.fill_rect({0, 0, width(), height()}, theme.surface());
    auto line = [&](int row, const std::string &text, Color color) {
        p.draw_text({pad, row * h, w, h}, text, theme.caption_font(), color,
                    TextAlignment::Left, VerticalAlignment::Center);
    };
    if (w < ui_px(300) || height() < 8 * h) return line(0, tr("Enlarge or Esc to cancel"), theme.text_primary());
    auto name_line = [&](int row, const std::string &label, const std::string &name) {
        std::string text = label + name + "|";
        size_t start = 0;
        while (start < text.size() && p.measure_text(text.substr(start), theme.caption_font()).width > w)
            start = Utf8::character_step(text, start, false);
        line(row, text.substr(start), theme.accent());
    };
    auto options = [](bool exact, bool words, bool regex) {
        return std::string(regex ? tr("Regex") : tr("Literal")) + (words ? tr(" · Whole words") : tr(" · Substrings")) +
               (exact ? tr(" · Match case") : tr(" · Ignore case"));
    };
    if (panel.pending) {
        using namespace SearchBookmarks;
        const auto &m = *panel.pending;
        auto variant = [&](int row, const std::string &label, const Entry *e, size_t offset) {
            line(row, label + (e ? options(e->exact, e->words, e->regex) : tr("Deleted")), theme.text_secondary());
            if (e) {
                auto text = m.step == Merge::Step::Limit ? e->query : Merge::preview(*e);
                line(row + 1, (offset ? "…" : "") + text.substr(offset), theme.text_primary());
            }
        };
        if (m.step == Merge::Step::Publish) {
            line(0, panel.unconfirmed ? tr("Checking bookmark publication") : tr("Bookmark draft retained"), theme.accent());
            line(1, panel.unconfirmed ? tr("Enter verify and sync   Esc reload") : tr("Enter retry   Esc back to edit"), theme.text_secondary());
        } else if (m.step == Merge::Step::Limit) {
            const auto &entry = m.merged[m.row];
            line(0, tr("Keep ") + std::to_string(m.kept()) + "/32   ·   " + std::to_string(m.row + 1) +
                    tr(" of ") + std::to_string(m.merged.size()), theme.accent());
            line(1, (m.omitted[m.row] ? tr("[Omit] ") : tr("[Keep] ")) + entry.name,
                 m.omitted[m.row] ? theme.warning() : theme.text_primary());
            variant(2, "", &entry, m.local_offset);
            line(4, tr("↑ ↓ select   ← → preview   Space toggle"), theme.text_secondary());
            line(5, tr("Enter save kept entries   Esc back"), theme.text_secondary());
        } else {
            auto local = m.local_version(), disk = m.disk_version();
            line(0, m.collision.empty() ? tr("Bookmark conflict") : tr("Name already taken"), theme.warning());
            variant(1, tr("Local: "), local, m.local_offset);
            variant(3, tr("Disk: "), disk, m.disk_offset);
            if (m.step == Merge::Step::CopyName) {
                name_line(5, tr("Local copy: "), m.copy_name);
                line(6, tr("Enter keep both   Esc back"), theme.text_secondary());
            } else {
                line(5, !m.collision.empty() ? tr("L replace disk entry   D cancel name   B keep both") :
                      local && disk ? tr("L local   D disk   B keep both") : tr("L local   D disk"), theme.accent());
                line(6, tr("← → preview   Esc back to edit"), theme.text_secondary());
            }
        }
        return line(7, panel.message.text(), theme.warning());
    }
    if (panel.transfer) {
        using namespace SearchBookmarks;
        const auto &t = *panel.transfer;
        const auto &entry = t.source[t.row];
        const auto &choice = t.choices[t.row];
        auto existing = t.importing ? named(entries, entry.name) : nullptr;
        std::string decision = !choice.selected ? (existing ? tr("Keep existing") : tr("Skip")) :
            !choice.rename.empty() ? tr("As: ") + choice.rename : existing ? tr("Replace") : tr("Selected");
        line(0, std::string(t.importing ? tr("Import ") : tr("Export ")) + std::to_string(t.row + 1) + "/" +
             std::to_string(t.source.size()) + "   ·   " + std::to_string(t.count()) + tr(" selected   ·   ") + decision,
             existing && choice.selected && choice.rename.empty() ? theme.warning() : theme.accent());
        auto preview = [&](int row, const std::string &label, const Entry &e, size_t offset) {
            line(row, label + options(e.exact, e.words, e.regex), theme.text_secondary());
            line(row + 1, (offset ? "…" : "") + Merge::preview(e).substr(offset), theme.text_primary());
        };
        preview(1, t.importing ? tr("File: ") : "", entry, t.offset);
        if (existing) preview(3, tr("Current: "), *existing, t.existing_offset);
        if (t.editing) {
            name_line(5, tr("Name: "), panel.name);
            line(6, tr("Enter accept name   Esc back"), theme.text_secondary());
        } else {
            line(5, existing ? tr("K keep   R replace   N rename") : t.importing ? tr("Space toggle   N rename") : tr("Space toggle"), theme.accent());
            line(6, t.importing ? tr("↑ ↓ move   ← → preview   Enter import   Esc cancel") :
                                  tr("↑ ↓ move   ← → preview   Enter export   Esc cancel"), theme.text_secondary());
        }
        return line(7, panel.message.text(), theme.warning());
    }
    line(0, tr("Search bookmarks   ·   ") + std::to_string(entries.size()) + "/32" +
            (panel.action == Action::Browse ? tr("     F5 reload") : "") + tr("   Esc back"), theme.accent());
    if (!entries.empty()) {
        const auto &entry = entries[panel.selected];
        line(1, std::to_string(panel.selected + 1) + ".  " + entry.name, theme.text_primary());
        line(2, options(entry.exact, entry.words, entry.regex), theme.text_secondary());
        line(3, (panel.offset ? "…" : "") + entry.query.substr(panel.offset), theme.text_primary());
    } else if (panel.writable) line(1, tr("No bookmarks yet. N saves the current search."), theme.text_primary());
    if (panel.action == Action::Browse) {
        line(4, tr("↑ ↓ select   ← → preview   Enter run in this tab"), theme.text_secondary());
        line(5, tr("N save new   R rename   U update   Del delete"), theme.text_secondary());
        line(6, tr("I import   E export selected searches"), theme.accent());
    } else if (panel.action == Action::Remove) line(4, tr("Enter: delete this bookmark"), theme.warning());
    else if (panel.action == Action::Rename) name_line(4, tr("Enter renames · Name: "), panel.name);
    else {
        line(4, options(search_case_->is_checked(), search_words_->is_checked(), search_regex_->is_checked()), theme.text_secondary());
        line(5, tr("Current: ") + search_box_->text(), theme.text_primary());
        if (panel.action == Action::Add) name_line(6, tr("Enter saves · Name: "), panel.name);
        else line(6, tr("Enter: replace selected search"), theme.accent());
    }
    line(7, panel.message.text(), theme.warning());
}

void TerminalWidget::toggle_search() {
    if (links_) return;
    bookmarks_.reset();
    if (search_review_) return search_review_key(XK_Escape);
    if (state_.browse) toggle_history();
    if (state_.review) cancel_paste();
    search_open_ = !search_open_;
    show_search_controls(search_open_);
    update_layout_metrics();
    if (search_open_) {
        search_box_->set_focus();
        run_search();
    } else {
        state_.search.reset();
        state_.search_pending = false;
        state_.session->screen_.search_anchor = {-1, 0};
        state_.active_match = -1;
        set_focus();
    }
    update();
}

void TerminalWidget::run_search(int steps, bool preserve_anchor) {
    if (!search_open_) return;
    const auto &q = search_box_->text();
    if (!steps || !state_.search) {
        search_export_->set_enabled(false);
        state_.search.reset();
        if (!preserve_anchor) state_.session->screen_.search_anchor = {-1, 0};
        state_.active_match = -1;
        state_.search_steps = 0;
        state_.select_latest = true;
        state_.search_pending = !q.empty();
        if (!q.empty()) state_.search.emplace(q, search_case_->is_checked(), search_words_->is_checked(),
                                              search_regex_->is_checked());
    } else {
        state_.search_steps += steps;
    }
    state_.reveal_match = true;
    refresh_search();
    update();
}

void TerminalWidget::refresh_search() {
    if (!state_.search) return;
    auto &sess = *state_.session;
    auto &index = *state_.search;
    if (sess.frame_) {
        search_export_->set_enabled(false);
        state_.search_pending = true;
        return;
    }
    if (state_.search_timer) return;
    if (state_.search_pending || state_.search_revision != sess.text_revision_) {
        if (index.epoch != sess.history_epoch_ && sess.screen_.search_anchor.line >= 0)
            state_.reveal_match = true;
        auto *app = Application::instance();
        if (!app) {
            while (!sess.scan(index, sess.total_lines())) {}
        } else if (!sess.scan(index, 256)) {
            search_export_->set_enabled(false);
            state_.search_pending = true;
            state_.search_timer = app->set_timeout(1, [weak = weak_from_this(), session = std::weak_ptr(state_.session)] {
                auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
                if (!self || self->state_.session != session.lock()) return;
                self->state_.search_timer = 0;
                self->refresh_search();
                self->update();
            });
            return;
        }
        state_.search_revision = sess.text_revision_;
        state_.search_pending = false;
    }
    auto &anchor = sess.screen_.search_anchor;
    const auto &hits = index.matches;
    const int count = int(hits.size());
    search_export_->set_enabled(count > 0 && index.error.empty());
    const int steps = std::exchange(state_.search_steps, 0);
    const bool reveal = std::exchange(state_.reveal_match, false);
    if (!count) {
        if (!state_.select_latest) anchor = {-1, 0};
        state_.active_match = -1;
        return;
    }
    auto begin = hits.begin();
    auto it = anchor.line < 0 ? hits.end() : std::lower_bound(begin, hits.end(),
        TermCoord{anchor.line + index.origin, anchor.col},
        [](const SearchMatch &hit, TermCoord pos) { return hit.first < pos; });
    const bool found = it != hits.end() && it->first == TermCoord{anchor.line + index.origin, anchor.col};
    // A lower_bound successor is not the same occurrence. After eviction keep
    // the remaining hits navigable, but select one only on explicit navigation.
    if (!found && !state_.select_latest && !steps) {
        anchor = {-1, 0};
        state_.active_match = -1;
        return;
    }
    // On a mode change retain the occurrence, or its nearest successor if filtered out.
    int current = state_.select_latest ? std::min(int(it - begin), count - 1) :
                  found ? int(it - begin) : (steps > 0 ? -1 : 0);
    state_.select_latest = false;
    state_.active_match = ((current + steps) % count + count) % count;
    const auto &hit = hits[state_.active_match];
    anchor = {hit.first.line - index.origin, hit.first.col};
    if (!reveal) return; // Background output must not pull the viewport back.
    const int top = sess.visible_first_line();
    const int bottom = hit.last.line - index.origin;
    if (anchor.line < top || bottom >= top + sess.rows()) {
        const int spare = std::max(0, sess.rows() - (bottom - anchor.line + 1));
        sess.scroll_to(sess.scrollback_count() - anchor.line + spare / 2);
    }
}

void TerminalWidget::copy_match() {
    const auto &sess = *state_.session;
    if (!window() || mode_ == Mode::Preview || !state_.search || state_.search_pending || sess.frame_ ||
        state_.search_revision != sess.text_revision_ || state_.active_match < 0) return;
    const auto &index = *state_.search;
    if (size_t(state_.active_match) >= index.matches.size()) return;
    auto hit = index.matches[state_.active_match];
    hit.first.line -= index.origin;
    hit.last.line -= index.origin;
    auto text = sess.extract_range({hit.first, hit.last}, max_text_bytes, false);
    if (!text) return show_toast("Match too large");
    bool copied = X11Backend::instance().copy_text(window()->backend_handle(), *text, X11Backend::Channel::Clipboard);
    show_toast(copied ? "Copied" : "Copy failed");
}

void TerminalWidget::zoom(int delta) {
    int base = font_size_override_ > 0 ? font_size_override_ : profile_.font_size;
    font_size_override_ = std::clamp(base + delta, 10, 28);
    update_font_metrics();
    update_layout_metrics();
    show_toast(Message("Font ") + std::to_string(font_size_override_) + "pt");
    update();
}

void TerminalWidget::reset_zoom() {
    font_size_override_ = 0;
    update_font_metrics();
    update_layout_metrics();
    show_toast(Message("Font ") + std::to_string(profile_.font_size) + "pt");
    update();
}

void TerminalWidget::copy_selection() {
    if (search_review_) return search_review_key(XK_c);
    if (state_.browse) {
        if (!history_selection_valid()) return;
        if (!state_.browse->text) return show_toast("Selection too large");
        if (state_.browse->text->empty()) return show_toast("Empty selection");
        publish_selection(X11Backend::Channel::Primary);
    }
    publish_selection(X11Backend::Channel::Clipboard);
}

void TerminalWidget::publish_selection(X11Backend::Channel channel) {
    if (mode_ == Mode::Preview || !window() || state_.session->frame_) return;
    const auto &sel = state_.session->selection();
    if (!sel.active) return;
    std::string extracted;
    if (!state_.browse) extracted = *state_.session->extract_range(sel, SIZE_MAX);
    const auto &text = state_.browse ? *state_.browse->text : extracted;
    if (!text.empty()) {
        bool copied = X11Backend::instance().copy_text(window()->backend_handle(), text, channel);
        if (channel == X11Backend::Channel::Clipboard) show_toast(copied ? "Copied" : "Copy failed");
    }
}

void TerminalWidget::show_notice(Message message) {
    if (state_.notice_timer) Application::instance()->cancel_timer(state_.notice_timer);
    state_.notice_timer = 0;
    state_.notice_message = std::move(message);
    update();
}

void TerminalWidget::export_text(TerminalSession::ExportRange range) {
    begin_export(range);
}

const char *TerminalWidget::append_transcript(std::string &document, bool history) const {
    const auto &session = *state_.session;
    // A selected pane keeps its final screen and scrollback after PTY exit.
    if (closing() || starting_) return tr("Terminal changed; select the panes again");
    if (session.frame_) return tr("Screen updating; retry export");
    if (document.size() > max_text_bytes) return tr("Transcript exceeds 2 MiB");
    const int first = session.visible_first_line();
    const int last = first + session.rows() - 1;
    const auto remaining = max_text_bytes - document.size();
    auto text = history ? session.export_snapshot(TerminalSession::ExportRange::History) :
        session.extract_range({{first, 0}, {last, session.cols() - 1}}, remaining);
    if (!text || text->size() > remaining) return tr("Transcript exceeds 2 MiB; select fewer panes or visible rows");
    document += *text;
    return nullptr;
}

void TerminalWidget::export_transcript(std::string document) try {
    if (export_needs_review()) return review_export();
    if (!window() || closing() || starting_ || export_pending() || state_.review || links_ || bookmarks_)
        return show_notice("Finish the current operation before exporting");
    if (document.size() > max_text_bytes || !Utf8::valid(document)) return show_notice("Invalid or oversized transcript");
    cancel_paste();
    auto job = std::make_shared<ExportJob>();
    // No source session (even a weak one) is needed past the capture boundary.
    job->transcript = job->encoded = true;
    job->kind = ExportJob::Kind::History;
    job->text = std::move(document);
    pick_destination(std::move(job));
} catch (const std::bad_alloc &) {
    show_notice("Not enough memory for export");
}

// Command output uses shell markers rather than a screen range.
void TerminalWidget::begin_export(std::optional<TerminalSession::ExportRange> range) try {
    if (links_ || bookmarks_) return;
    if (!window() || mode_ != Mode::Interactive || closing() || starting_ || state_.review) return;
    if (export_needs_review()) return review_export();
    if (export_pending())
        return show_notice("Export already in progress");
    menu_open_ = false;
    if (state_.session->frame_) return show_notice("Screen updating; retry export");
    const bool matching = range == TerminalSession::ExportRange::MatchingLines;
    if (matching) {
        if (!search_open_ || !state_.search) return show_notice("Enter a search query first");
        refresh_search();
        if (state_.search_pending || state_.search_revision != state_.session->text_revision_)
            return show_notice("Search still in progress");
        if (!state_.search->error.empty()) return show_notice(state_.search->error.c_str());
        if (state_.search->matches.empty()) return show_notice("No matches to export");
        auto review = std::make_unique<SearchReview>();
        review->snapshot = state_.session->matching_lines(*state_.search);
        review->reset_page();
        cancel_paste();
        stop_drag();
        search_review_ = std::move(review);
        show_search_controls(false);
        set_focus();
        return update();
    }
    auto text = range ? state_.session->export_snapshot(*range) : state_.session->command_output();
    if (!text) return show_notice(range ? "Export exceeds SzpontEdit's 2 MiB limit; select less text" :
                                          "Command output unavailable or too large");
    if (text->empty()) return show_notice("No text to export");
    pick_export(range, std::move(*text));
} catch (const std::bad_alloc &) {
    show_notice("Not enough memory for export");
}

void TerminalWidget::search_review_key(uint32_t key) try {
    auto &r = *search_review_;
    auto &snapshot = r.snapshot;
    auto &groups = snapshot.groups;
    auto &group = groups[r.current];
    if (key == XK_Escape) {
        search_review_.reset();
        show_search_controls(true);
        search_box_->set_focus();
        return update();
    }
    // Only approve the exact snapshot and selection last drawn. A queued
    // click after changing context must not accept the new grouping unseen.
    if (!r.painted) return;
    r.message.clear();
    switch (key) {
    case XK_Left: case XK_Right: case XK_Home: case XK_End:
        if (key == XK_Home) r.current = 0;
        else if (key == XK_End) r.current = groups.size() - 1;
        else if (key == XK_Left) r.current = r.current ? r.current - 1 : groups.size() - 1;
        else r.current = (r.current + 1) % groups.size();
        r.reset_page();
        break;
    case XK_Page_Up:
        if (r.pages.size() > 1) r.pages.pop_back();
        break;
    case XK_Page_Down:
        if (r.next.line <= group.last) r.pages.push_back(r.next);
        break;
    case XK_bracketleft: case XK_bracketright: case XK_minus: case XK_plus: case XK_equal: {
        size_t before = snapshot.before, after = snapshot.after;
        auto &value = key == XK_bracketleft || key == XK_bracketright ? before : after;
        if (key == XK_bracketleft || key == XK_minus) {
            if (value) --value;
        } else if (value + 1 < snapshot.lines.size()) ++value;
        size_t anchor = group.first;
        while (!snapshot.lines[anchor].hits) ++anchor;
        snapshot.regroup(before, after);
        r.current = std::lower_bound(groups.begin(), groups.end(), anchor,
            [](const auto &g, size_t line) { return g.last < line; }) - groups.begin();
        r.reset_page();
        break;
    }
    case XK_space: group.selected = !group.selected; break;
    case XK_a: case XK_n:
        for (auto &g : groups) g.selected = key == XK_a;
        break;
    case XK_c: case XK_s: {
        if (!window() || closing()) return;
        auto text = snapshot.selected_text();
        if (!text) r.message = "Over 2 MiB — select fewer groups";
        else if (text->empty()) r.message = "No text selected";
        else if (key == XK_c) {
            bool copied = X11Backend::instance().copy_text(window()->backend_handle(), *text,
                                                          X11Backend::Channel::Clipboard);
            r.message = copied ? "Copied selected groups" : "Copy failed";
        } else {
            search_review_key(XK_Escape);
            return pick_export(TerminalSession::ExportRange::MatchingLines, std::move(*text));
        }
        break;
    }
    default: return;
    }
    r.painted = false;
    update();
} catch (const std::bad_alloc &) {
    if (search_review_) search_review_key(XK_Escape);
    show_notice("Not enough memory for export");
}

void TerminalWidget::paint_search_review(Painter &p) {
    auto &r = *search_review_;
    const auto &snapshot = r.snapshot;
    const auto &group = snapshot.groups[r.current];
    auto &theme = current_theme();
    const int h = ui_px(25), pad = ui_px(6), w = width() - 2 * pad;
    p.fill_rect({0, 0, width(), height()}, theme.surface());
    r.buttons.clear();
    r.painted = false;
    if (w < ui_px(340) || height() < 7 * h) {
        p.draw_text({0, 0, width(), height()}, tr("Enlarge or Esc to cancel"), theme.caption_font(),
                    theme.text_primary(), TextAlignment::Center, VerticalAlignment::Center);
        return;
    }
    auto button = [&](int y, int slot, int count, uint32_t key, const std::string &label, bool active = false) {
        Rect box{pad + slot * w / count, y + 1, w / count - 2, h - 2};
        r.buttons.emplace_back(box, key);
        p.fill_rounded_rect(box, ui_px(4), active ? theme.accent() : theme.background());
        p.draw_text(box, label, theme.caption_font(), active ? theme.accent_text() : theme.text_primary(),
                    TextAlignment::Center, VerticalAlignment::Center);
    };
    auto label = [&](int y, const std::string &text) {
        p.draw_text({pad, y, w, h}, text, theme.caption_font(), theme.text_primary(),
                    TextAlignment::Left, VerticalAlignment::Center);
    };
    const auto selected = std::count_if(snapshot.groups.begin(), snapshot.groups.end(),
                                        [](const auto &g) { return g.selected; });
    label(0, tr("Group ") + std::to_string(r.current + 1) + "/" + std::to_string(snapshot.groups.size()) +
             tr("  ·  Hits: ") + std::to_string(group.hits) + tr("  ·  Selected: ") + std::to_string(selected));
    button(h, 0, 4, XK_bracketleft, tr("Before −"));
    button(h, 1, 4, XK_bracketright, std::to_string(snapshot.before) + " +");
    button(h, 2, 4, XK_minus, tr("After −"));
    button(h, 3, 4, XK_plus, std::to_string(snapshot.after) + " +");
    button(2*h, 0, 5, XK_Left, tr("Prev"));
    button(2*h, 1, 5, XK_Right, tr("Next"));
    button(2*h, 2, 5, XK_space, group.selected ? tr("✓ In") : tr("Out"), group.selected);
    button(2*h, 3, 5, XK_a, tr("All"));
    button(2*h, 4, 5, XK_n, tr("None"));

    const Font font("DejaVu Sans Mono", ui_px(13), FontWeight::Regular);
    const int cols = w / std::max(1, p.measure_text("M", font).width) - 3;
    auto pos = r.pages.back();
    for (int y = 3*h; y + h <= height() - 2*h && pos.line <= group.last; y += h) {
        const auto &line = snapshot.lines[pos.line];
        std::string row = line.hits ? "> " : "  ";
        int used = 0;
        while (pos.byte < line.text.size() && used < cols - 1) {
            size_t start = pos.byte;
            auto cp = StringUtils::decode_utf8(line.text, pos.byte);
            if (paste_control(cp)) row += "�";
            else row.append(line.text, start, pos.byte - start);
            used += cp >= 0x1100 ? 2 : 1;
        }
        p.draw_text({pad, y, w, h}, row, font, line.hits ? theme.text_primary() : theme.text_secondary(),
                    TextAlignment::Left, VerticalAlignment::Center);
        if (pos.byte == line.text.size()) pos = {pos.line + 1, 0};
    }
    r.next = pos;
    label(height() - 2*h, !r.message.empty() ? r.message.text() : tr("Snapshot  ·  Page ") + std::to_string(r.pages.size()) +
          (pos.line <= group.last ? tr("  ·  More below") : tr("  ·  End")));
    button(height()-h, 0, 5, XK_Page_Up, "PgUp");
    button(height()-h, 1, 5, XK_Page_Down, "PgDn");
    button(height()-h, 2, 5, XK_Escape, tr("Cancel"));
    button(height()-h, 3, 5, XK_c, tr("Copy"));
    button(height()-h, 4, 5, XK_s, tr("Save…"), true);
    r.painted = true;
}

void TerminalWidget::pick_export(std::optional<TerminalSession::ExportRange> range, std::string text) {
    const bool matching = range == TerminalSession::ExportRange::MatchingLines;
    auto job = std::make_shared<ExportJob>();
    job->session = state_.session;
    job->text = std::move(text);
    bool selection = range == TerminalSession::ExportRange::Selection;
    job->kind = !range ? ExportJob::Kind::Command : matching ? ExportJob::Kind::Matches :
                selection ? ExportJob::Kind::Selection : ExportJob::Kind::History;
    cancel_paste();
    present_dialog(!range ? "Export command output" : matching ? "Export matching lines" :
        selection ? "Export selection" : "Export history",
        "Save separately or append to an existing document\nusing its encoding and line endings.",
        "Save as…", [this, job] { choose_export_format(job); }, "Append…", [this, job] {
            job->append = true;
            job->snapshot = std::move(job->text);
            pick_destination(job);
        });
}

void TerminalWidget::pick_destination(std::shared_ptr<ExportJob> job, std::string suggestion) try {
    if (closing() || !job->belongs_to(*this) || exporting_) return;
    using Kind = ExportJob::Kind;
    auto name = job->searches ? "searches.szb" : job->positions ? "diagnostics.positions0" : job->transcript ? "session.txt" : job->kind == Kind::Command ? "output.txt" : job->kind == Kind::Matches ? "matches.txt" :
                job->kind == Kind::Selection ? "selection.txt" : "history.txt";
    FilePicker::Filter filter = job->searches ? FilePicker::Filter{"Search bookmarks", {".szb"}} :
        job->positions ? FilePicker::Filter{"Document positions", {".positions0"}} :
        FilePicker::Filter{"Text", {".txt", ".md", ".log", ".csv"}};
    // Open only to pin the prefix. Once prepared, the append goes through
    // the same capacity-aware save picker as every other frozen image.
    const bool select_prefix = job->append && !job->encoded;
    const std::string initial = select_prefix ? "" : job->append ? job->target.path :
                                suggestion.empty() ? name : suggestion;
    // FilePicker owns live translation of its standard title and filter IDs.
    export_picker_ = std::make_shared<FilePicker>(job->searches ? "Export search bookmarks" : job->positions ? "Export diagnostic positions" :
        select_prefix ? "Append to one text document" : job->append ? "Save as document" :
        job->copy_only ? "Save a new copy" : "Export text", !select_prefix, initial, window(),
        std::vector<FilePicker::Filter>{std::move(filter)});
    if (job->searches) export_picker_->set_save_extension(".szb");
    if (job->positions) export_picker_->set_save_extension(".positions0");
    if (!select_prefix) export_picker_->set_save_requirements(job->requirements());
    if (select_prefix) {
        export_picker_->set_multiple(true);
        export_picker_->on_paths.connect([weak = weak_from_this(), job](const std::vector<FilePicker::OpenFile> &files) {
            auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
            if (!self || self->closing() || self->exporting_ || !job->belongs_to(*self)) return;
            if (files.size() != 1) return self->show_notice("Select one document to append to");
            const auto &file = files.front();
            job->target = {file.path, file.parent, file.version};
            self->start_export(job);
        });
    } else export_picker_->on_save().connect([weak = weak_from_this(), job](const FilePicker::SaveTarget &target) {
        auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
        if (!self || self->closing() || self->exporting_ || !job->belongs_to(*self)) return;
        try {
            if (job->diagnostics && target.version) {
                for (const auto &item : job->diagnostics->items) {
                    if (!ExportJob::same_object(item.source.version, *target.version)) continue;
                    self->present_dialog("Cannot replace a diagnostic source", "Choose a new name to keep both documents.",
                        "Choose name…", [weak, job] {
                            if (auto widget = std::static_pointer_cast<TerminalWidget>(weak.lock())) widget->pick_destination(job);
                        });
                    return;
                }
            }
            if (job->append && target.path == job->target.path) {
                // Never substitute a fresh picker token for the version whose
                // bytes supplied the prefix, even if the name is now absent.
                if (!target.version || !job->target.version ||
                    !ExportJob::matches(*target.version, *job->target.version) ||
                    !ExportJob::same_object(target.parent, job->target.parent)) {
                    job->error = EAGAIN;
                    self->failed_export_ = job;
                    return self->review_export();
                }
                job->confirmed = true;
                if (job->split()) {
                    self->exporting_ = job;
                    return self->confirm_export();
                }
                return self->start_export(job);
            }
            if ((job->copy_only || job->append) && target.version) {
                self->present_dialog("Copy already exists", "Choose a new name to keep both documents.",
                    "Choose name…", [weak, job] {
                        if (auto widget = std::static_pointer_cast<TerminalWidget>(weak.lock())) widget->pick_destination(job);
                    });
                return;
            }
            if (job->append) {
                // A new name receives the entire prepared image, never just
                // the suffix or the permissions of the source document.
                job->append = false;
                job->copy_only = true;
                job->selected = {};
            }
            job->target = target;
            if (job->positions && self->links_ == job->position_review) self->links_.reset();
            self->start_export(job);
        } catch (const std::bad_alloc &) {
            self->show_notice("Not enough memory for export");
        }
    });
    // FilePicker emits on_save just after on_close. Release cancelled snapshots
    // only after that dispatch has finished.
    export_picker_->on_close.connect([weak = weak_from_this(), job] {
        Application::instance()->set_timeout(0, [weak, job] {
            auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
            if (self && self->export_picker_ && !self->export_picker_->is_visible()) self->export_picker_.reset();
            if (self && !self->export_needs_review() && job->transcript && job->target.path.empty()) self->notify_transcript_cancelled();
        });
    });
    export_picker_->show();
} catch (const std::bad_alloc &) {
    show_notice("Not enough memory for export");
}

void TerminalWidget::review_append(std::shared_ptr<ExportJob> job) {
    auto retry = [this, job] { pick_destination(job->new_append()); };
    auto copy = [this, job] {
        auto next = std::make_shared<ExportJob>();
        next->session = job->session;
        next->kind = job->kind;
        next->copy_only = true;
        next->encoded = job->encoded;
        if (job->encoded) {
            next->frozen = std::move(job->frozen);
            next->text = std::move(job->text);
            next->format = job->format;
        } else {
            next->text = std::move(job->snapshot);
            if (next->text.compare(0, 3, "\xef\xbb\xbf") == 0) next->format.encoding = ExportFormat::Utf8Bom;
            return start_export(next);
        }
        pick_destination(next);
    };
    auto toggle = [this, job] {
        if (closing() || job->session.lock() != state_.session || exporting_) return;
        job->alternate = !job->alternate;
        job->encoded = false;
        job->frozen.reset();
        job->text.clear();
        start_export(job);
    };
    if (job->error == EILSEQ) {
        char code[16];
        std::snprintf(code, sizeof(code), "U+%04X", job->unsupported);
        auto message = Message::literal(job->format.name()) + " cannot preserve " + std::string(code);
        present_dialog("Append cancelled", message + ".\nSave only the fragment as UTF-8?", "Save UTF-8…", copy,
            job->document.ambiguous ? "Other encoding" : "Pick another…",
            job->document.ambiguous ? std::function<void()>(toggle) : retry);
    } else if (job->error) {
        present_dialog(job->error == EFBIG ? "Append exceeds 2 MiB" :
            job->error == EINVAL ? "Invalid text document" : "Append conflict: file changed",
            Message(job->encoded ? "Copy includes the original and the fragment.\n" : "Copy saves only the UTF-8 fragment.\n") + job->target.path,
            "Prepare again…", retry, "Save copy…", copy);
    } else {
        present_dialog(Message("Append · ") + job->format.label(),
            Message(job->document.separator ? "Insert a line break. " : "Keep existing bytes. ") +
                std::to_string(job->image().size()) + " bytes total.\n" + job->target.path,
            "Append…", [this, job] { pick_destination(job); },
            job->format.encoding == ExportFormat::Windows1250 ? "ISO-8859-2" : "Windows-1250",
            job->document.ambiguous ? std::function<void()>(toggle) : nullptr);
    }
}

void TerminalWidget::choose_export_format(std::shared_ptr<ExportJob> job, bool endings) try {
    if (closing() || job->session.lock() != state_.session || exporting_) return;
    cancel_paste();
    auto &format = job->format;
    if (!endings) {
        present_dialog(Message("Encoding: ") + std::string(format.name()),
            "UTF-8 · UTF-8 BOM · UTF-16LE · UTF-16BE\nWindows-1250 · ISO-8859-2",
            "Continue", [this, job] { choose_export_format(job, true); },
            "Next encoding", [this, job] {
                auto &f = job->format;
                f.encoding = f.encoding == ExportFormat::Iso88592 ? ExportFormat::Utf8 : ExportFormat::Encoding(f.encoding + 1);
                choose_export_format(job);
            });
        return;
    }
    present_dialog(Message("Export: ") + format.label(), "Line endings: LF (Unix) · CRLF (Windows) · CR",
        "Choose file…", [this, job] {
            if (!closing() && job->session.lock() == state_.session && !exporting_) start_export(job);
        }, "Next ending", [this, job] {
            auto &f = job->format;
            f.ending = f.ending == ExportFormat::CR ? ExportFormat::LF : ExportFormat::Ending(f.ending + 1);
            choose_export_format(job, true);
        });
} catch (const std::bad_alloc &) {
    show_notice("Not enough memory for export");
}

void TerminalWidget::cancel_export() {
    if (exporting_) {
        exporting_->cancelled = true;
        // A worker may already have crossed the rename boundary. Its result
        // must still be collected before releasing the recovery context.
        if (exporting_->running) return;
        exporting_.reset();
    }
    // Dismissing recovery abandons only the review, never either file.
    unresolved_export_.reset();
}

void TerminalWidget::confirm_export() {
    if (!exporting_ || exporting_->running || !is_visible() || !window()) return;
    auto job = std::move(exporting_);
    if (closing() || !job->belongs_to(*this)) return;
    cancel_paste();
    if (job->transcript && job->synced) {
        Hyperlink link;
        link.path = job->target.path;
        link.version = job->staged;
        link.parent = job->target.parent;
        link.line = link.column = 1;
        auto detail = Message::literal(job->target.path);
        if (job->error || job->history_error) {
            detail += job->error ? "\nCheck export journal" : "\nRetry registration via Recent exports";
            detail += Message(": ") + export_error(job->error ? job->error : job->history_error);
        }
        present_dialog("Transcript saved", detail,
            "Open in editor", [this, link] { open_link(link, false, true); });
        return;
    }
    if (job->append && (!job->confirmed || job->error)) return review_append(job);
    if (!job->encoded) {
        if (!job->error) return choose_export_format(job);
        if (job->error == EFBIG) {
            present_dialog("Export exceeds 2 MiB", Message::literal(job->format.label()) + " exceeds SzpontEdit's size limit.",
                "Change format", [this, job] { choose_export_format(job); });
            return;
        }
        char code[16];
        std::snprintf(code, sizeof(code), "U+%04X", job->unsupported);
        auto message = Message::literal(job->format.name()) + " cannot preserve " + std::string(code);
        bool bom = job->text.compare(0, 3, "\xef\xbb\xbf") == 0;
        present_dialog("Choose another format", message + ".\nDestination untouched.",
            "Change format", [this, job] { choose_export_format(job); },
            bom ? "Use UTF-8 BOM" : "Use UTF-8", [this, job, bom] {
                if (closing() || job->session.lock() != state_.session || exporting_) return;
                job->format.encoding = bom ? ExportFormat::Utf8Bom : ExportFormat::Utf8;
                start_export(job);
            });
        return;
    }
    if (job->target.path.empty()) return pick_destination(job);
    if (job->transcript) transcript_replace_ = job;
    if (job->split()) {
        present_dialog(job->append ? "Append to this name only?" : "Separate this hard link?",
            job->split_detail(), "Replace this name", [this, job] {
                if (closing() || !job->belongs_to(*this) || exporting_) return;
                job->confirmed = job->split_approved = true;
                start_export(job);
            }, "Save copy…", [this, job] {
                if (closing() || !job->belongs_to(*this) || exporting_) return;
                // Keep the exact encoded bytes (including any prepared append),
                // but require an absent name and discard the old selection.
                job->target = {};
                job->selected = {};
                job->append = job->confirmed = job->split_approved = false;
                job->copy_only = true;
                pick_destination(job);
            });
        return;
    }
    present_dialog("Replace existing document?", job->label() + " · Previous contents will be replaced.\n" + job->target.path,
        "Replace", [this, job] {
            if (closing() || !job->belongs_to(*this)) return;
            job->confirmed = true;
            start_export(job);
        });
}

void TerminalWidget::find_export(bool startup) try {
    if (mode_ != Mode::Interactive || closing() || starting_) return;
    if (export_needs_review()) return review_export();
    if (export_pending()) return show_notice("Export already in progress");
    auto job = std::make_shared<ExportJob>();
    job->action = startup ? ExportJob::Action::Discover : ExportJob::Action::Review;
    job->id = export_cursor_;
    start_export(std::move(job));
} catch (const std::bad_alloc &) {
    show_notice("Not enough memory for export review");
}

// Keep the failed attempt until its successor is published. Cancelling a
// picker or a replacement prompt must not lose the only copy of the bytes.
void TerminalWidget::retry_export(const std::shared_ptr<ExportJob> &job, ExportRetry choice) try {
    if (exporting_ || closing() || !job->belongs_to(*this)) return;
    const bool relocate = choice == ExportRetry::Elsewhere;
    if (job != failed_export_ && !(relocate && job == unresolved_export_ && job->encoded)) return;
    auto next = std::make_shared<ExportJob>();
    next->session = job->session;
    next->kind = job->kind;
    next->format = job->format;
    if (job->encoded) next->frozen = job->freeze();
    next->encoded = job->encoded;
    next->transcript = job->transcript;
    next->positions = job->positions;
    next->diagnostics = job->diagnostics;
    next->position_review = job->position_review;
    next->searches = job->searches;
    next->copy_only = job->copy_only || job == unresolved_export_ || (relocate && (job->append || job->split()));
    if (relocate) {
        if (next->encoded) return pick_destination(next);
        // The original could not even be read. Only the captured UTF-8
        // fragment exists; encode it before requesting picker capacity.
        next->text = job->snapshot;
        next->format = {};
        if (next->text.compare(0, 3, "\xef\xbb\xbf") == 0) next->format.encoding = ExportFormat::Utf8Bom;
        return start_export(next);
    }
    // A previous path is only a suggestion. Acquire a new picker token and
    // require replacement consent even if the old revision still exists.
    if (!job->append) return pick_destination(next, job->target.path);
    // The append prefix must still match before offering the save picker.
    next->target = job->target;
    next->selected = job->selected;
    next->append = true;
    next->snapshot = job->snapshot;
    next->alternate = job->alternate;
    next->reprepare = true;
    start_export(next);
} catch (const std::bad_alloc &) {
    show_notice("Not enough memory; export retained");
}

void TerminalWidget::review_export() {
    if (!export_needs_review() || !is_visible() || !window() || replace_dialog_->is_visible()) return;
    if (export_picker_ && export_picker_->is_visible()) return;
    menu_open_ = false;
    if (exporting_) return show_notice("Checking export…");
    cancel_paste();
    if (auto job = failed_export_) {
        if (job->stale_positions && job->position_review) {
            return present_dialog("Document or folder changed", Message::literal(job->target.path),
                "R Recheck", [this, job] {
                    if (failed_export_ != job || !job->belongs_to(*this)) return;
                    failed_export_.reset();
                    links_ = job->position_review;
                    invalidate_diagnostics();
                    document_key(XK_r);
                }, "Retry…", [this, job] { retry_export(job, ExportRetry::SameName); });
        }
        auto detail = (job->encoded ? job->label() : "UTF-8 fragment") + " · " +
            std::to_string(job->encoded ? job->image().size() : job->snapshot.size()) + " bytes\n" + job->target.path;
        present_dialog(export_error(job->error), detail,
            !job->encoded ? "Save fragment…" : job->append ? "Save full copy…" : "Save elsewhere…",
            [this, job] { retry_export(job, ExportRetry::Elsewhere); },
            "Retry / discard…", [this, job, detail] {
                present_dialog("Unsaved export", detail,
                    "Retry…", [this, job] {
                        if (!job->append) return retry_export(job, ExportRetry::SameName);
                        present_dialog("Prepare append again?", "Retry checks the original version.\nPick another to append only the captured fragment.",
                            "Retry", [this, job] { retry_export(job, ExportRetry::SameName); },
                            "Pick another…", [this, job] { pick_destination(job->new_append()); });
                    },
                    "Discard export", [this, job] {
                        if (failed_export_ == job) failed_export_.reset();
                        show_notice("Export discarded");
                    });
            });
        return;
    }
    auto job = unresolved_export_;
    const bool sync_pending = job->outcome == ExportJob::Outcome::SyncPending;
    const bool ambiguous = job->outcome == ExportJob::Outcome::Ambiguous;
    // A missing checkpoint cannot authorize another rename or sync. Keep
    // the in-memory image until the user saves a separate copy or drops it.
    if (!job->manifest.filesystem && job->encoded) {
        present_dialog(sync_pending ? "Export sync unverified" : "Export status unknown",
            Message("Recovery record changed. Check the original before saving a copy.\n") + job->target.path,
            "Save copy…", [this, job] { retry_export(job, ExportRetry::Elsewhere); },
            "Discard snapshot", [this, job] {
                if (unresolved_export_ != job || exporting_) return;
                unresolved_export_.reset();
                show_notice("Snapshot discarded; files untouched");
            });
        return;
    }
    bool prepared = !job->error && job->outcome == ExportJob::Outcome::Unpublished;
    if (!job->encoded) unresolved_export_.reset();
    bool split = prepared && job->split();
    Message detail = job->error ? export_error(job->error) :
        prepared ? (job->append ? "Resume the prepared append" : job->target.version ? "Resume replaces the approved document" : "Resume saves the prepared document") :
                   "Confirm the saved document without rewriting it";
    present_dialog(split ? (job->append ? "Resume append to one name?" : "Resume and separate hard link?") :
        sync_pending ? "Export saved; sync pending" : ambiguous ? "Export status unknown" :
        job->error ? "Unfinished export" : "Resume export?",
        (prepared && job->legacy_positions ? Message("Legacy report: sources cannot be verified.\n") : Message{}) +
            (split ? job->split_detail() : job->label() + " · " + detail + "\n" + job->target.path),
        split ? "Replace this name" : job->error ? "Recheck" : prepared ? "Resume" : "Retry sync", [this, job, split] {
            if (exporting_) return;
            job->split_approved = split;
            job->action = job->error ? ExportJob::Action::Review : ExportJob::Action::Resume;
            start_export(job);
        }, job->encoded ? "More…" : "Forget record", [this, job] {
            if (exporting_) return;
            auto forget = [this, job] {
                job->action = ExportJob::Action::Forget;
                start_export(job);
            };
            if (!job->encoded) return forget();
            present_dialog("Retained export", Message("Saving a new copy keeps the original journal record.\n") + job->target.path,
                "Save copy…", [this, job] { retry_export(job, ExportRetry::Elsewhere); }, "Forget record", forget);
        });
}

void TerminalWidget::start_export(std::shared_ptr<ExportJob> job) {
    job->done = false;
    job->cancelled = false;
    int rc = pthread_create(&job->thread, nullptr, [](void *data) -> void * {
        auto &job = *static_cast<ExportJob *>(data);
        try {
            job.error = job.action == ExportJob::Action::Recent ? job.update_history() :
                        job.action == ExportJob::Action::Save ? job.save() : job.recover();
        }
        catch (const std::bad_alloc &) { job.error = ENOMEM; }
        job.done.store(true);
        return nullptr;
    }, job.get());
    if (rc) {
        if (job->action == ExportJob::Action::Save && !job->target.path.empty() && !export_needs_review()) {
            job->error = rc;
            failed_export_ = std::move(job);
            return review_export();
        }
        return show_notice("Cannot start export worker");
    }
    if (unresolved_export_ == job) unresolved_export_.reset();
    job->running = true;
    exporting_ = std::move(job);
    if (exporting_->searches && exporting_->action == ExportJob::Action::Save)
        show_notice("Saving search bookmarks… Esc to cancel");
    else if (exporting_->positions && exporting_->action == ExportJob::Action::Save)
        show_notice("Saving document positions… Esc to cancel");
    if (exporting_->transcript && exporting_->action == ExportJob::Action::Save)
        show_notice("Saving transcript… Esc to cancel");
    if (exporting_->action != ExportJob::Action::Save && exporting_->action != ExportJob::Action::Discover &&
        exporting_->action != ExportJob::Action::Recent)
        show_notice("Checking export…");
    export_timer_ = Application::instance()->set_interval(80, [weak = weak_from_this()] {
        auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
        if (!self || !self->exporting_ || !self->exporting_->done.load()) return;
        Application::instance()->cancel_timer(self->export_timer_);
        self->export_timer_ = 0;
        auto job = std::move(self->exporting_);
        pthread_join(job->thread, nullptr);
        job->running = false;
        if (job->transcript || job->positions || job->searches) self->show_notice({});
        using Action = ExportJob::Action;
        if (job->action == Action::Recent) return self->present_recent(std::move(job));
        if (job->action == Action::Discover) {
            if (!job->error) self->show_notice(job->outcome == ExportJob::Outcome::HistoryPending ?
                "History update pending: right-click → Recent exports…" : "Unfinished export: right-click → Review unfinished exports…");
            return;
        }
        if (job->action == Action::Forget) {
            if (job->error) {
                if (job->encoded) self->unresolved_export_ = job;
                return self->show_notice(Message("Cannot forget export; review again") + ": " + export_error(job->error));
            }
            return self->show_notice(job->outcome == ExportJob::Outcome::SyncPending ? "Record forgotten; document kept" :
                                     Message("Record forgotten; files untouched. Staging path: ") + job->temp);
        }
        if (job->action != Action::Save && !job->manifest.filesystem) {
            if (job->encoded) {
                self->unresolved_export_ = std::move(job);
                return self->review_export();
            }
            if (!job->target.path.empty()) return self->show_notice("Export record changed or already resolved; review again");
            if (job->error == ENOENT) return self->show_notice("No unfinished exports");
            return self->show_notice(Message("Cannot read export journal; retry") + ": " + export_error(job->error));
        }
        if (job->synced) {
            self->failed_export_.reset();
            self->unresolved_export_.reset();
            self->menu_open_ = false;
            if (job->transcript) {
                self->exporting_ = std::move(job);
                return self->confirm_export();
            }
            if (job->error || job->history_error) {
                Message saved(job->error ? "Export saved; check export journal: " : "Export saved; retry via Recent exports: ");
                return self->show_notice(saved + export_error(job->error ? job->error : job->history_error) + " · " + job->target.path);
            }
            return self->show_notice(Message(job->append ? "Appended " : "Exported ") + job->label() + ": " + job->target.path);
        }
        if (job->manifest.filesystem || (job->encoded && !job->id.empty())) {
            self->failed_export_.reset();
            self->export_cursor_ = job->id;
            self->unresolved_export_ = std::move(job);
            self->show_notice({});
            return self->review_export();
        }
        if (self->closing() || !job->belongs_to(*self)) return;
        if (job->cancelled && !job->error && job->outcome == ExportJob::Outcome::Unpublished) {
            if (job->transcript) return self->notify_transcript_cancelled();
            return self->show_notice("Export cancelled");
        }
        bool append_io = job->append && job->error != EILSEQ && job->error != EINVAL && job->error != EFBIG;
        if ((job->encoded || append_io) && job->error && job->error != ECANCELED &&
            job->outcome == ExportJob::Outcome::Unpublished && job->id.empty()) {
            // A different append target may fail before its prefix is read.
            // Keep the previous full image available for Save full copy.
            if (!job->encoded && self->failed_export_ && self->failed_export_->encoded)
                return self->show_notice(export_error(job->error) + "; original export retained");
            self->unresolved_export_.reset();
            self->failed_export_ = std::move(job);
            self->show_notice({});
            return self->review_export();
        }
        if ((job->append && !job->encoded && job->error != ECANCELED) ||
            (!job->error && job->outcome == ExportJob::Outcome::Unpublished) ||
            (!job->encoded && (job->error == EILSEQ || job->error == EFBIG))) {
            self->exporting_ = std::move(job);
            return self->confirm_export();
        }
        if (!job->id.empty()) return self->show_notice(export_error(job->error) + " · " +
            "Cannot journal export; prepared file kept: " + job->temp);
        if (job->error == ECANCELED) self->show_notice("Export cancelled");
        else self->show_notice(Message("Export failed: ") + export_error(job->error));
    });
}

void TerminalWidget::recent_exports() try {
    if (closing() || starting_ || export_pending()) return show_notice("Finish export first");
    auto job = std::make_shared<ExportJob>();
    job->session = state_.session;
    job->action = ExportJob::Action::Recent;
    start_export(std::move(job));
} catch (const std::bad_alloc &) {
    show_notice("Not enough memory for recent exports");
}

static Hyperlink export_link(const ExportHistory::Entry &entry) {
    Hyperlink link;
    link.path = entry.path;
    link.version = entry.document;
    link.parent = entry.parent;
    return link;
}

void TerminalWidget::present_recent(std::shared_ptr<ExportJob> job) try {
    using Op = ExportJob::Operation;
    if (closing() || !window() || !is_visible() || job->session.lock() != state_.session) return;
    if (job->error) {
        if (job->operation == Op::Locate) return show_notice("Original revision not verified; reopen Recent exports");
        return show_notice(job->error == EAGAIN ? "Recent exports changed or busy; retry" :
                           Message("Recent exports: ") + export_error(job->error));
    }
    auto &history = job->history;
    if (job->operation == Op::Verify) return review_exports(*job);
    if (job->operation == Op::Remove || job->operation == Op::Clear || job->operation == Op::Toggle)
        return recent_exports();
    auto history_label = [](const ExportHistory::Entry &entry) {
        auto label = entry.label();
        auto sep = label.find(" · ");
        if (sep == std::string::npos) return Message(label.c_str());
        auto date = label.substr(sep + std::strlen(" · "));
        return Message(label.substr(0, sep).c_str()) + " · " +
               (date == "Unknown time" ? Message("Unknown time") : Message::literal(std::move(date)));
    };
    auto &rows = job->rows;
    rows.clear();
    if (job->operation == Op::Check || job->operation == Op::Locate) {
        const auto &entry = history[job->index];
        if (job->operation == Op::Check && job->history_error) {
            bool refresh = job->target.version.has_value();
            present_dialog(refresh ? "Export folder changed" :
                job->history_error == ENOENT ? "Export missing or moved" : "Export changed or unavailable",
                history_label(entry) + "\n" + std::string(entry.path), refresh ? "Verify & open" : "Locate original", [this, job, refresh] {
                    if (!refresh) return locate_export(job);
                    job->operation = Op::Locate;
                    start_export(job);
                }, "Remove entry", [this, job] {
                    job->operation = Op::Remove;
                    start_export(job);
                });
            return;
        }
        if (job->operation == Op::Locate) {
            if (job->index >= history.size()) return recent_exports();
            return open_link(export_link(entry), false, true);
        }
        rows = {Message("Open · ") + std::string(entry.path), "Show in folder", "Copy export path", "Remove entry"};
    } else {
        Message result;
        if (job->operation == Op::Repair) {
            result = Message("Registered ") + std::to_string(job->repaired) + " · ";
            if (job->history_error) result += export_error(job->history_error) + " · ";
        }
        if (job->profile_error) result += "Profile unavailable · ";
        if (job->scan_error) result += "Incomplete journal scan · ";
        job->operation = Op::List;
        rows.push_back(result + (history.waiting() ? Message("Retry pending registrations: ") + std::to_string(history.waiting()) : "Refresh recent exports"));
        rows.push_back(Message("Select, open or copy exports…  ") + std::to_string(std::count(job->checks.begin(), job->checks.end(), 0)) + "/" + std::to_string(history.total()));
        for (size_t i = job->page; i < std::min(history.total(), job->page + ExportJob::page_size); ++i) {
            Message status = i >= history.size() ? "Pending · " : "";
            if (job->checks[i]) status += job->checks[i] == ENOENT ? "Missing · " : "Check file · ";
            rows.push_back(status + history_label(history[i]) + " · " + std::string(history[i].path));
        }
        if (history.total() > ExportJob::page_size)
            rows.push_back(job->page + ExportJob::page_size < history.total() ? "Next page…" : "First page…");
        rows.push_back(history.total() ? "Clear recent and pending exports…" : "No recent exports");
        rows.push_back(history.enabled() ? "Stop remembering exports…" : "Remember exports");
    }
    recent_menu_ = std::move(job);
    show_menu({menu_rect_.x, menu_rect_.y}, 640);
} catch (const std::bad_alloc &) {
    show_notice("Not enough memory for recent exports");
}

void TerminalWidget::select_recent(size_t row) {
    using Op = ExportJob::Operation;
    auto job = std::move(recent_menu_);
    if (export_pending() || closing() || job->session.lock() != state_.session) return;
    auto &history = job->history;
    if (job->operation == Op::Check) {
        const auto &entry = history[job->index];
        if (row == 2) {
            bool copied = X11Backend::instance().copy_text(window()->backend_handle(), entry.path,
                                                          X11Backend::Channel::Clipboard);
            return show_notice(copied ? "Export path copied" : "Copy failed");
        }
        if (row == 3) job->operation = Op::Remove;
        else return open_link(export_link(entry), row == 1, true);
    } else if (row == 0) {
        if (!history.waiting()) return recent_exports();
        job->operation = Op::Repair;
    } else if (row == 1) {
        job->operation = Op::Verify;
    } else if (row - 2 < std::min(ExportJob::page_size, history.total() - job->page)) {
        job->index = job->page + row - 2;
        job->operation = Op::Check;
    } else if (row + 3 == job->rows.size()) {
        job->page += ExportJob::page_size;
        if (job->page >= history.total()) job->page = 0;
        return present_recent(job);
    } else {
        bool clear = row + 2 == job->rows.size();
        if (clear && !history.total()) return;
        job->operation = clear ? Op::Clear : Op::Toggle;
        if (history.enabled() || history.waiting()) {
            present_dialog(clear ? "Clear recent exports?" : "Stop remembering exports?",
                "Recent entries and pending registrations will be cleared.\nExported files will be kept.",
                clear ? "Clear" : "Stop & clear", [this, job] { start_export(job); });
            return;
        }
    }
    start_export(std::move(job));
}

void TerminalWidget::locate_export(std::shared_ptr<ExportJob> job) {
    export_picker_ = std::make_shared<FilePicker>("Locate original export", false, "", window());
    export_picker_->set_multiple(true);
    export_picker_->on_paths.connect([weak = weak_from_this(), job](const std::vector<FilePicker::OpenFile> &files) {
        auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
        if (!self || self->closing() || self->exporting_ || self->state_.session != job->session.lock()) return;
        if (files.size() != 1 || !ExportJob::matches(files.front().version, job->history[job->index].document))
            return self->show_notice("Select the unchanged original export");
        job->target.path = files.front().path;
        job->target.version = files.front().version;
        job->target.parent = files.front().parent;
        job->operation = ExportJob::Operation::Locate;
        self->start_export(job);
    });
    export_picker_->on_close.connect([weak = weak_from_this()] {
        Application::instance()->set_timeout(0, [weak] {
            auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
            if (self && self->export_picker_ && !self->export_picker_->is_visible()) self->export_picker_.reset();
        });
    });
    export_picker_->show();
}

void TerminalWidget::paste_clipboard() {
    request_paste(X11Backend::Channel::Clipboard);
}

void TerminalWidget::paste_clipboard_paths() try {
    if (mode_ != Mode::Interactive || !window() || !window()->is_focused() || !is_visible() || !is_focused() ||
        closing() || finished() || starting_ || state_.review || bookmarks_ || links_ || search_review_ ||
        state_.browse || document_picker_) return;
    cancel_paste();
    menu_open_ = false;
    auto job = std::make_shared<DocumentJob>();
    job->kind = DocumentPaste::Paths;
    job->target = state_.session;
    job->epoch = state_.session->paste_epoch_;
    job->foreground = state_.session->foreground_group();
    if (job->foreground <= 1) return show_toast("Paste cancelled: no foreground process");
    document_ = job;
    request_clipboard_paths(job, false);
} catch (const std::bad_alloc &) {
    cancel_paste();
    show_toast("Not enough memory to insert paths");
}

void TerminalWidget::request_clipboard_paths(std::shared_ptr<DocumentJob> job, bool confirming) try {
    state_.requesting_paste = true;
    X11Backend::instance().paste_data(window()->backend_handle(),
        {"application/x-szponter-file-v1", "x-special/gnome-copied-files", "text/uri-list"},
        [weak = weak_from_this(), job, confirming](std::optional<X11Backend::SelectionData> data) {
            auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
            if (!self || !self->state_.requesting_paste || self->state_.session != job->target.lock()) return;
            const auto &review = self->state_.review;
            if (confirming ? (!review || review->document != job) : self->document_ != job) return;
            self->state_.requesting_paste = false;
            if (!self->window() || !self->window()->is_focused() || !self->is_visible() || !self->is_focused() ||
                self->closing() || self->finished()) return self->cancel_paste();
            // A publisher can reuse its X window for a different selection.
            if (!data || !X11Backend::instance().selection_current(data->owner) ||
                (confirming && (job->clipboard->owner != data->owner || job->clipboard->format != data->format ||
                                job->clipboard->bytes != data->bytes))) {
                self->cancel_paste();
                return self->show_toast(confirming ? "Paste cancelled: clipboard changed" : "No clipboard files available");
            }
            if (confirming) return self->commit_paste();
            job->clipboard = std::move(data);
            try { self->read_document(job); }
            catch (const std::bad_alloc &) {
                self->cancel_paste();
                self->show_toast("Not enough memory to insert paths");
            }
        }, state_.session.get());
} catch (const std::bad_alloc &) {
    cancel_paste();
    show_toast("Not enough memory to read clipboard");
}

void TerminalWidget::pick_document(DocumentPaste kind) try {
    if (!window() || !is_visible() || mode_ != Mode::Interactive || closing() || finished() || starting_ ||
        state_.review || bookmarks_ || search_review_ || state_.browse || document_picker_) return;
    cancel_paste();
    menu_open_ = false;
    if (search_open_) toggle_search();
    auto job = std::make_shared<DocumentJob>();
    job->kind = kind;
    job->epoch = state_.session->paste_epoch_;
    job->foreground = state_.session->foreground_group();
    if (job->foreground <= 1) return show_toast("Paste cancelled: no foreground process");
    std::vector<FilePicker::Filter> filters;
    if (kind == DocumentPaste::Contents) filters.push_back({"Text", {".txt", ".md", ".log", ".csv"}});
    auto picker = std::make_shared<FilePicker>(kind == DocumentPaste::Paths ? "Insert document paths" :
        "Paste one text document", false, "", window(), std::move(filters));
    // Only the collection signal supplies both approved revision tokens.
    picker->set_multiple(true);
    picker->on_paths.connect([weak = weak_from_this(), job](const std::vector<FilePicker::OpenFile> &files) {
        auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
        if (!self || self->document_ != job) return;
        if (files.empty() || files.size() > FilePicker::collection_limit) return self->show_toast("Invalid selection");
        if (job->kind == DocumentPaste::Contents && files.size() != 1)
            return self->show_toast("Select exactly one document to paste");
        try {
            job->selected.reserve(files.size());
            for (const auto &file : files) job->selected.push_back({file, {}});
            self->read_document(job);
        } catch (const std::bad_alloc &) {
            self->cancel_paste();
            self->show_toast("Not enough memory to read document");
        }
    });
    picker->on_close.connect([weak = weak_from_this(), job] {
        // on_paths follows close in the same dispatch.
        Application::instance()->set_timeout(0, [weak, job] {
            auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
            if (!self) return;
            if (self->document_picker_ && !self->document_picker_->is_visible()) self->document_picker_.reset();
            if (self->document_ == job && !job->timer) self->document_.reset();
        });
    });
    document_ = job;
    document_picker_ = picker;
    picker->show();
} catch (const std::bad_alloc &) {
    cancel_paste();
    show_toast("Not enough memory to open document picker");
}

void TerminalWidget::read_document(std::shared_ptr<DocumentJob> job) {
    // The timer owns the worker until completion even if its tab goes away.
    job->timer = Application::instance()->set_interval(40, [weak = weak_from_this(), job] {
        if (!job->done.load()) return;
        Application::instance()->cancel_timer(job->timer);
        pthread_join(job->thread, nullptr);
        job->running = false;
        auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
        if (!self || self->document_ != job) return;
        self->document_.reset();
        if (!self->is_visible() || self->closing() || self->finished()) return;
        if (job->error) return self->show_toast(job->error);
        if (job->clipboard) {
            if (self->state_.session != job->target.lock() || !self->is_focused() || !self->window() ||
                !self->window()->is_focused()) return;
            if (!X11Backend::instance().selection_current(job->clipboard->owner))
                return self->show_toast("Paste cancelled: clipboard changed");
        } else self->focus_input();
        if (job->kind == DocumentPaste::Paths)
            self->finish_path_paste(std::move(job->text), job->epoch, job->foreground, job);
        else self->prepare_paste(std::move(job->text), job->epoch, job->foreground, job);
    });
    if (pthread_create(&job->thread, nullptr, [](void *data) -> void * {
        auto &job = *static_cast<DocumentJob *>(data);
        try { job.error = job.load(); }
        catch (...) { job.error = "Cannot load document into memory"; }
        job.done.store(true);
        return nullptr;
    }, job.get())) {
        Application::instance()->cancel_timer(job->timer);
        document_.reset();
        return show_toast("Cannot start document reader");
    }
    job->running = true;
}

bool TerminalWidget::paste_paths(const std::vector<std::string> &paths) {
    // XDND can leave X focus with the source. Require the terminal itself
    // to own focus inside the target window, not a search field or dialog.
    if (paths.empty() || mode_ == Mode::Preview || !window() || !is_visible() || !is_focused() ||
        closing() || finished() || state_.review || bookmarks_ || search_review_ || state_.browse) return false;
    auto session = state_.session;
    cancel_paste();
    auto group = session->foreground_group();
    if (group <= 1) {
        show_toast("Paste cancelled: no foreground process");
        return false;
    }
    auto epoch = session->paste_epoch_;

    std::string text;
    for (const auto &path : paths) {
        if (path.empty() || path.front() != '/' || path.find('\0') != std::string::npos) {
            show_toast("Paste rejected: invalid local path");
            return false;
        }
        if (!append_path_argument(text, path)) {
            if (session->on_input_error) session->on_input_error(EMSGSIZE);
            return false;
        }
    }
    return finish_path_paste(std::move(text), epoch, group);
}

bool TerminalWidget::finish_path_paste(std::string text, uint64_t epoch, pid_t group,
                                       std::shared_ptr<DocumentJob> document) {
    auto session = state_.session;
    // A mode change or hangup may already be waiting behind the X event.
    session->read_pty();
    if (session->check_exited() || state_.session != session || !is_visible() || !is_focused()) return false;
    return prepare_paste(std::move(text), epoch, group, std::move(document));
}

void TerminalWidget::cancel_paste() {
    if (document_) {
        document_->cancelled = true;
        document_.reset();
        if (document_picker_ && document_picker_->is_visible()) document_picker_->close();
    }
    if (state_.review) {
        state_.review.reset();
        update();
    }
    if (state_.requesting_paste) {
        state_.requesting_paste = false;
        X11Backend::instance().cancel_pastes(state_.session.get());
    }
}

void TerminalWidget::request_paste(X11Backend::Channel channel) {
    if (state_.browse) return;
    if (mode_ == Mode::Preview || !window() || closing() || finished() || state_.review || bookmarks_ || search_review_) return;
    auto session = state_.session;
    cancel_paste();
    auto group = session->foreground_group();
    if (group <= 1) return show_toast("Paste cancelled: no foreground process");
    state_.requesting_paste = true;
    std::weak_ptr<TerminalSession> weak = session;
    X11Backend::instance().paste_text(window()->backend_handle(),
        [weak, widget = weak_from_this(), epoch = session->paste_epoch_, group, channel](X11Backend::PasteResult text) {
            auto self = std::dynamic_pointer_cast<TerminalWidget>(widget.lock());
            auto s = weak.lock();
            if (!self || !s || self->state_.session != s || !self->state_.requesting_paste) return;
            self->state_.requesting_paste = false;
            if (!self->is_visible() || !self->is_focused() ||
                self->state_.review || !self->window() || !self->window()->is_focused()) return;
            if (!text) {
                if (channel == X11Backend::Channel::Clipboard) self->show_toast("Paste failed (clipboard limit: 8 MiB)");
                return;
            }
            self->prepare_paste(std::move(*text), epoch, group);
        }, session.get(), channel);
}

bool TerminalWidget::prepare_paste(std::string text, uint64_t epoch, pid_t group,
                                   std::shared_ptr<DocumentJob> document) {
    auto session = state_.session;
    if (text.empty() || closing() || finished() || links_ || bookmarks_ || state_.review || search_review_ || !session->validate_paste(text)) return false;

    // Inspect Unicode scalars, never UTF-8 continuation bytes.
    size_t breaks = document ? document->breaks : 0;
    bool controls = document && document->controls;
    for (size_t i = 0; !document && i < text.size();) {
        auto cp = StringUtils::decode_utf8(text, i);
        if (cp == '\r' || cp == '\n') {
            ++breaks;
            if (cp == '\r' && i < text.size() && text[i] == '\n') ++i;
        } else if (paste_control(cp)) controls = true;
    }
    if (epoch != session->paste_epoch_ || group != session->foreground_group()) {
        show_toast("Paste cancelled: terminal changed");
        return false;
    }
    if (!document && !breaks && !controls) {
        session->paste(text);
        return !session->write_failed_;
    }
    if (search_open_) toggle_search();
    stop_drag();
    menu_open_ = dragging_scrollbar_ = false;
    auto &review = state_.review.emplace();
    review.epoch = epoch;
    review.foreground = group;
    review.document = std::move(document);
    bool trailing = text.back() == '\r' || text.back() == '\n';
    if (review.document && review.document->kind == DocumentPaste::Paths)
        review.summary = Message("Documents: ") + std::to_string(review.document->selected.size()) +
            "  ·  " + std::to_string(text.size()) + " B  ·  No final newline";
    else review.summary = Message("Lines: ") + std::to_string(breaks + !trailing) +
        "  ·  Final newline: " + (trailing ? "yes" : "no") + (controls ? "  ·  Control characters" : "");
    review.text = std::move(text);
    update();
    return true;
}

void TerminalWidget::switch_paste_encoding() {
    auto &review = *state_.review;
    auto job = review.document;
    if (!job || !job->alternate_encoding) return;
    if (!job->current()) {
        cancel_paste();
        return show_toast(DocumentJob::changed);
    }
    std::swap(job->encoding, job->alternate_encoding);
    review.text.swap(job->alternate_text);
    // Byte offsets and the painted-page confirmation gate belong to the old preview.
    review.pages.resize(1);
    review.next = 0;
    update();
}

void TerminalWidget::confirm_paste() {
    // Do not accept queued input before the preview has actually been painted.
    if (state_.requesting_paste || state_.review->next <= state_.review->pages.back()) return;
    auto job = state_.review->document;
    if (job && job->clipboard) {
        if (!window() || state_.session != job->target.lock() ||
            !X11Backend::instance().selection_current(job->clipboard->owner)) {
            cancel_paste();
            return show_toast("Paste cancelled: clipboard or terminal changed");
        }
        return request_clipboard_paths(job, true);
    }
    commit_paste();
}

void TerminalWidget::commit_paste() {
    auto session = state_.session;
    // X11 may dispatch the click before an already readable DECSET or hangup.
    auto keep_alive = shared_from_this();
    session->read_pty();
    if (session->check_exited() || state_.session != session || !state_.review) return;
    auto review = std::move(*state_.review);
    state_.review.reset();
    update();
    if (review.document && !review.document->current()) return show_toast(DocumentJob::changed);
    if (review.document && review.document->clipboard &&
        !X11Backend::instance().selection_current(review.document->clipboard->owner))
        return show_toast("Paste cancelled: clipboard changed");
    if (!is_visible() || !is_focused() || !window() || !window()->is_focused() ||
        review.epoch != session->paste_epoch_ || review.foreground != session->foreground_group())
        return show_toast("Paste cancelled: terminal changed");
    session->paste(review.text);
}

void TerminalWidget::page_paste(bool forward) {
    auto &r = *state_.review;
    if (forward && r.next > r.pages.back() && r.next < r.text.size()) r.pages.push_back(r.next);
    if (!forward && r.pages.size() > 1) r.pages.pop_back();
    r.next = 0;
    update();
}

void TerminalWidget::paint_paste(Painter &p) {
    auto &r = *state_.review;
    auto &theme = current_theme();
    const int pad = ui_px(8), h = ui_px(20), w = std::max(1, width() - 2 * pad);
    const Font font("DejaVu Sans Mono", ui_px(13), FontWeight::Regular);
    const int cols = std::max(6, w / std::max(1, p.measure_text("M", font).width));
    p.fill_rect({0, 0, width(), height()}, theme.surface());
    const bool selectable = r.document && r.document->alternate_encoding;
    const bool paths = r.document && r.document->kind == DocumentPaste::Paths;
    const int header = selectable ? 4 : r.document && !paths ? 3 : 2;
    if (height() < (header + 3) * h + pad || w < ui_px(r.document ? 310 : 172)) {
        r.next = 0;
        r.cancel = {0, 0, width(), height()};
        p.draw_text(r.cancel, tr("Enlarge or Esc to cancel"), theme.caption_font(), theme.text_primary(),
                    TextAlignment::Center, VerticalAlignment::Center);
        return;
    }
    p.draw_text({pad, 0, w, h}, paths ? tr("Insert paths as shell arguments") : tr("Review paste — commands may run"),
                theme.caption_font(), theme.text_primary(),
                TextAlignment::Left, VerticalAlignment::Center);
    p.draw_text({pad, h, w, h}, r.summary.text(), theme.caption_font(), theme.text_primary(),
                TextAlignment::Left, VerticalAlignment::Center);
    if (r.document && !paths) {
        auto details = std::string(r.document->encoding) + "  ·  " + std::to_string(r.document->bytes) +
            " B  →  UTF-8: " + std::to_string(r.text.size()) + " B";
        p.draw_text({pad, 2 * h, w, h}, details, theme.caption_font(), theme.text_primary(),
                    TextAlignment::Left, VerticalAlignment::Center);
        if (selectable) {
            r.encoding = {pad, 3 * h, w, h};
            p.fill_rounded_rect(r.encoding, ui_px(4), theme.accent());
            p.draw_text(r.encoding, std::string(tr("Switch to ")) + r.document->alternate_encoding + " (Tab)",
                        theme.caption_font(), theme.accent_text(), TextAlignment::Center, VerticalAlignment::Center);
        }
    }

    // Render only the current page. Keep byte offsets into the original snapshot
    // rather than expanding a clipboard full of control characters in memory.
    size_t i = r.pages.back();
    int bottom = height() - 2 * h - pad;
    for (int y = header * h; y + h <= bottom && i < r.text.size(); y += h) {
        std::string row;
        int used = 0;
        while (i < r.text.size()) {
            size_t start = i;
            auto cp = StringUtils::decode_utf8(r.text, i);
            bool newline = cp == '\r' || cp == '\n';
            std::string token;
            if (cp == '\r' && i < r.text.size() && r.text[i] == '\n') { ++i; token = "\\r\\n"; }
            else if (cp == '\r') token = "\\r";
            else if (cp == '\n') token = "\\n";
            else if (cp == '\\' && !paths) token = "\\\\";
            else if (paste_control(cp)) {
                char escape[12];
                std::snprintf(escape, sizeof escape, "\\u%04X", cp);
                token = escape;
            }
            int cells = token.empty() ? (cp >= 0x1100 ? 2 : 1) : static_cast<int>(token.size());
            if (used + cells > cols) { i = start; break; }
            used += cells;
            if (token.empty()) row.append(r.text, start, i - start);
            else row += token;
            if (newline) break;
        }
        p.draw_text({pad, y, w, h}, row, font, theme.text_primary(), TextAlignment::Left, VerticalAlignment::Center);
    }
    r.next = i;
    bool more = i < r.text.size();
    if (more || r.pages.size() > 1)
        p.draw_text({pad, bottom, w, h}, tr("Page ") + std::to_string(r.pages.size()) + (more ? tr("  ·  More below") : tr("  ·  End")) +
                    "  ·  PgUp/PgDn", theme.caption_font(), theme.text_secondary(), TextAlignment::Left, VerticalAlignment::Center);
    r.cancel = {pad, bottom + h, w / 2, h};
    r.confirm = {pad + w / 2, bottom + h, w / 2, h};
    p.fill_rounded_rect(r.confirm, ui_px(4), theme.accent());
    p.draw_text(r.cancel, tr("Cancel (Esc)"), theme.caption_font(), theme.text_primary(), TextAlignment::Center, VerticalAlignment::Center);
    p.draw_text(r.confirm, tr("Paste (Ctrl+Enter)"), theme.caption_font(), theme.accent_text(), TextAlignment::Center, VerticalAlignment::Center);
}

void TerminalWidget::clear_active() {
    state_.session->clear_scrollback_and_screen();
    show_toast("Cleared");
}

void TerminalWidget::tick_cursor_blink() {
    if (!blink_timer_ || state_.session->frame_) return;
    for (auto *p = parent(); p; p = p->parent()) {
        if (auto *widget = dynamic_cast<Widget *>(p); widget && !widget->is_visible()) return;
    }
    cursor_blink_on_ = !cursor_blink_on_;
    update();
}

void TerminalWidget::reset_blink() {
    cursor_blink_on_ = true;
}

void TerminalWidget::show_toast(Message text) {
    toast_text_ = std::move(text);
    toast_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
    update();
}

bool TerminalWidget::draw_special_glyph(Painter &painter, uint32_t cp, Rect cell, Color color) {
    // Crisp vector rendering for Unicode Box Drawing (U+2500..U+257F) & Block Elements (U+2580..U+259F)
    if (cp >= 0x2580 && cp <= 0x259F) {
        if (cp == 0x2588) { painter.fill_rect(cell, color); return true; }
        if (cp == 0x2580) { painter.fill_rect({cell.x, cell.y, cell.width, cell.height / 2}, color); return true; }
        if (cp == 0x2584) { painter.fill_rect({cell.x, cell.y + cell.height / 2, cell.width, cell.height - cell.height / 2}, color); return true; }
        if (cp == 0x258C) { painter.fill_rect({cell.x, cell.y, cell.width / 2, cell.height}, color); return true; }
        if (cp == 0x2590) { painter.fill_rect({cell.x + cell.width / 2, cell.y, cell.width - cell.width / 2, cell.height}, color); return true; }
        if (cp == 0x2591) { painter.fill_rect(cell, color.with_opacity(0.25f)); return true; }
        if (cp == 0x2592) { painter.fill_rect(cell, color.with_opacity(0.50f)); return true; }
        if (cp == 0x2593) { painter.fill_rect(cell, color.with_opacity(0.75f)); return true; }
        return false;
    }
    if (cp < 0x2500 || cp > 0x257F) return false;

    const int cx = cell.x + cell.width / 2;
    const int cy = cell.y + cell.height / 2;
    const int t = std::max(1, ui_px(1));
    auto left = [&]() { painter.fill_rect({cell.x, cy, cx - cell.x + t, t}, color); };
    auto right = [&]() { painter.fill_rect({cx, cy, cell.right() - cx, t}, color); };
    auto up = [&]() { painter.fill_rect({cx, cell.y, t, cy - cell.y + t}, color); };
    auto down = [&]() { painter.fill_rect({cx, cy, t, cell.bottom() - cy}, color); };

    switch (cp) {
        case 0x2500: case 0x2501: case 0x2550: left(); right(); return true;
        case 0x2502: case 0x2503: case 0x2551: up(); down(); return true;
        case 0x250C: case 0x250F: case 0x2554: case 0x256D: right(); down(); return true;
        case 0x2510: case 0x2513: case 0x2557: case 0x256E: left(); down(); return true;
        case 0x2514: case 0x2517: case 0x255A: case 0x2570: right(); up(); return true;
        case 0x2518: case 0x251B: case 0x255D: case 0x256F: left(); up(); return true;
        case 0x251C: case 0x2523: case 0x2560: up(); down(); right(); return true;
        case 0x2524: case 0x252B: case 0x2563: up(); down(); left(); return true;
        case 0x252C: case 0x2533: case 0x2566: left(); right(); down(); return true;
        case 0x2534: case 0x253B: case 0x2569: left(); right(); up(); return true;
        case 0x253C: case 0x254B: case 0x256C: left(); right(); up(); down(); return true;
        default: return false;
    }
}

TerminalWidget::Palette TerminalWidget::current_palette() const {
    auto pal = profile_palette();
    pal.fg = Color::from_argb(state_.session->displayed_color(0));
    pal.bg = Color::from_argb(state_.session->displayed_color(1));
    pal.cursor = Color::from_argb(state_.session->displayed_color(2));
    return pal;
}

void TerminalWidget::on_paint(Painter &painter) {
    if (bookmarks_) return paint_bookmarks(painter);
    if (links_) return paint_documents(painter);
    if (search_review_) return paint_search_review(painter);
    if (state_.review) return paint_paste(painter);
    auto pal = current_palette();
    painter.fill_rect({0, 0, width(), height()}, pal.bg);

    if (start_notice_.empty()) paint_terminal(painter, pal);
    else painter.draw_text({ui_px(12), 0, width() - ui_px(24), height()}, start_notice_,
                           current_theme().caption_font(), current_theme().warning(),
                           TextAlignment::Left, VerticalAlignment::Center);
    paint_scrollbar(painter, pal);
    if (state_.browse) {
        const auto &sess = *state_.session;
        const auto &sel = sess.frame_ ? sess.frame_->selection : state_.session->selection();
        auto &theme = current_theme();
        Rect bar = status_rect_;
        if (!profile_.status_bar) {
            int row = sel.end.line - state_.session->visible_first_line();
            bar = {0, row >= state_.session->rows() / 2 ? 0 : height() - ui_px(24), width(), ui_px(24)};
        }
        std::string hint = tr("History · Space: mark · Shift: extend · Ctrl+←/→: word · Enter: copy · Esc: exit");
        if (state_.browse->marked)
            hint = tr("Anchor ") + std::to_string(sel.anchor.line + 1) + ":" +
                   std::to_string(sel.anchor.col + 1) + (state_.browse->sticky ? tr(" · Space: clear") : tr(" · Shift: extend")) +
                   tr(" · Enter: copy · Esc: exit");
        if (!toast_text_.empty() && std::chrono::steady_clock::now() < toast_until_) hint = toast_text_.text();
        if (!sel.active) hint = tr("History anchor lost · Move to restart · Esc: exit");
        painter.fill_rect(bar, pal.chrome_bg);
        painter.draw_text(bar, hint, theme.caption_font(), sel.active ? pal.accent : theme.warning(),
                          TextAlignment::Left, VerticalAlignment::Center);
    } else if (auto link = menu_open_ ? menu_link_ : link_at(pointer_)) {
        Rect bar = status_rect_;
        if (!profile_.status_bar) {
            int h = ui_px(24);
            bar = {0, pointer_.y >= height() / 2 ? 0 : height() - h, width(), h};
        }
        const bool tracking = state_.session->mouse_tracking();
        std::string hint = !link->path.empty() ? (tracking ? tr("Ctrl+Shift+click") : tr("Ctrl+click"))
                                                : (tracking ? tr("Shift+right-click to copy") : tr("Right-click to copy"));
        if (!toast_text_.empty() && std::chrono::steady_clock::now() < toast_until_) hint = toast_text_.text();
        painter.fill_rect(bar, pal.chrome_bg);
        painter.draw_text(bar, (link->path.empty() || link->line ? link->address : link->path) + "  ·  " + hint, current_theme().caption_font(), pal.accent,
                          TextAlignment::Left, VerticalAlignment::Center);
    } else if (profile_.status_bar) paint_status_bar(painter, pal);
    if (!state_.notice_message.empty() || export_needs_review()) {
        const auto &theme = current_theme();
        Rect bar{0, height() - ui_px(28), width(), ui_px(28)};
        painter.fill_rect(bar, theme.surface());
        auto message = !state_.notice_message.empty() ? state_.notice_message.text() :
            failed_export_ ? tr("Unsaved export — Ctrl+Shift+H to retry") : tr("Unresolved export — Ctrl+Shift+H to review");
        painter.draw_text(bar, message, theme.caption_font(), theme.text_primary(),
                          TextAlignment::Center, VerticalAlignment::Center);
        // Start the notice lifetime only when its own tab is painted.
        if (!state_.notice_timer && !state_.notice_message.empty() && !(export_needs_review() && exporting_)) {
            state_.notice_timer = Application::instance()->set_timeout(5000, [weak = weak_from_this(), session = std::weak_ptr(state_.session)] {
                auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
                if (!self || self->state_.session != session.lock()) return;
                self->state_.notice_timer = 0;
                if (!self->is_visible()) return;
                self->state_.notice_message.clear();
                self->update();
            });
        }
    }
    if (menu_open_) paint_context_menu(painter, pal);
}

void TerminalWidget::paint_terminal(Painter &painter, const Palette &pal) {
    const auto &sess = *state_.session;

    painter.push_clip(canvas_rect_);
    if (bell_flash_) {
        painter.fill_rect(canvas_rect_, pal.accent.with_opacity(0.14f));
    }

    const auto &sel = sess.frame_ ? sess.frame_->selection : state_.session->selection();
    const bool highlight = sel.active && (!state_.browse || state_.browse->marked);
    const int first_abs = sess.visible_first_line();
    const auto *command = sess.selected_command();
    const auto *index = search_open_ && state_.search && !state_.search_pending && !sess.frame_ &&
                        state_.search_revision == sess.text_revision_
        ? &*state_.search : nullptr;
    size_t mi = 0;
    if (index) {
        const auto &hits = index->matches;
        mi = std::lower_bound(hits.begin(), hits.end(), first_abs + index->origin,
            [](const SearchMatch &hit, int line) { return hit.last.line < line; }) - hits.begin();
    }

    auto hovered = menu_open_ ? menu_link_ : link_at(pointer_);
    auto draw_cell = [&](const Cell &cell, Rect cr, Color fg, bool inferred = false) {
        if (cell.suffix || cell.width == 2) {
            // Shape only this graphic: shaping across cells would let font
            // advances and ligatures move text away from the PTY columns.
            auto run = TextShaper::shape_text(cell.utf8(), mono_font_);
            Point origin{cr.x + (cr.width - run.total_width) / 2,
                         cr.y + baseline_ - run.metrics.ascent};
            painter.push_clip(cr);
            painter.draw_shaped_run(origin, run, mono_font_, fg);
            if (cell.attrs & AttrBold) {
                ++origin.x;
                painter.draw_shaped_run(origin, run, mono_font_, fg.with_opacity(0.75f));
            }
            painter.pop_clip();
        } else if (cell.codepoint > ' ' && !draw_special_glyph(painter, cell.codepoint, cr, fg)) {
            if (auto bmp = resolve_glyph(cell.codepoint)) {
                painter.draw_glyph({cr.x, cr.y + baseline_}, *bmp, fg);
                if (cell.attrs & AttrBold)
                    painter.draw_glyph({cr.x + 1, cr.y + baseline_}, *bmp, fg.with_opacity(0.75f));
            }
        }
        if (inferred || (cell.link && cell.link == hovered)) {
            draw_underline(painter, cr, grid_rect_.x, baseline_, UnderlineStyle::Double, pal.accent);
        } else if (cell.underline.style != UnderlineStyle::Off) {
            Color ink = cell.underline.color == DEFAULT_FG_COLOR ? fg
                      : Color::from_argb(sess.resolve_color(cell.underline.color));
            draw_underline(painter, cr, grid_rect_.x, baseline_, cell.underline.style, ink);
        } else if (cell.link && !cell.link->address.empty()) {
            draw_underline(painter, cr, grid_rect_.x, baseline_, UnderlineStyle::Dotted, fg);
        }
        if (cell.attrs & AttrStrike)
            painter.fill_rect({cr.x, cr.y + cell_h_ / 2, cr.width, std::max(1, ui_px(1))}, fg);
    };

    for (int r = 0; r < sess.rows(); ++r) {
        const auto &row = sess.visible_row(r);
        const int abs_line = first_abs + r;
        const auto selected = highlight ? sel.columns(abs_line, row) : std::pair<int, int>{};
        const int py = grid_rect_.y + r * cell_h_;
        const int search_line = index ? abs_line + index->origin : 0;
        const int extent = index ? sess.line_at(abs_line).extent() : 0;
        auto next_span = [&]() -> std::pair<int, int> {
            if (index) {
                const auto &hits = index->matches;
                while (mi < hits.size() && hits[mi].last.line < search_line) ++mi;
                if (mi < hits.size() && hits[mi].first.line <= search_line)
                    return hits[mi].columns(search_line, extent);
            }
            return {sess.cols(), sess.cols()};
        };
        auto span = next_span();

        for (int c = 0; c < sess.cols() && c < static_cast<int>(row.size()); ++c) {
            const Cell &cell = row[c];
            if (!cell.width) continue;
            const int px = grid_rect_.x + c * cell_w_;
            Rect cr{px, py, cell_w_ * cell.width, cell_h_};

            Color fg = Color::from_argb(sess.resolve_color(cell.fg));
            Color bg = Color::from_argb(sess.resolve_color(cell.bg));
            if (cell.attrs & AttrReverse) std::swap(fg, bg);
            if (cell.bg != DEFAULT_BG_COLOR || (cell.attrs & AttrReverse)) painter.fill_rect(cr, bg);

            if (command) {
                TermCoord here{abs_line + sess.screen_.command_origin, c};
                if (!(here < command->points[0]) && here < command->points[2])
                    painter.fill_rect(cr, pal.accent.with_opacity(0.18f));
            }

            if (c >= selected.first && c < selected.second)
                painter.fill_rect(cr, pal.accent.with_opacity(0.32f));

            if (c >= span.second && c < extent) {
                ++mi;
                span = next_span();
            }
            if (c >= span.first && c < span.second) {
                bool is_cur = static_cast<int>(mi) == state_.active_match;
                painter.fill_rect(cr, is_cur ? pal.accent.with_opacity(0.55f)
                                             : current_theme().warning().with_opacity(0.28f));
            }

            if (cell.attrs & AttrBold) fg = brighten_bold(fg);
            if (cell.attrs & AttrDim) fg = fg.with_opacity(0.55f);

            TermCoord here{abs_line, c};
            draw_cell(cell, cr, fg, hovered && hovered->first.line >= 0 &&
                      !(here < hovered->first) && !(hovered->last < here));
            if (state_.browse && sel.active) {
                auto covers = [&](TermCoord p) {
                    return p.line == abs_line && c <= p.col && p.col < c + cell.width;
                };
                if (covers(sel.end)) painter.draw_rect(cr, pal.cursor, std::max(1, ui_px(2)));
                if (state_.browse->marked && covers(sel.anchor))
                    painter.fill_rect({px, py + cell_h_ - ui_px(3), cr.width, ui_px(3)}, current_theme().warning());
            }
        }
    }

    // Cursor
    if (!state_.browse && sess.scroll_offset() == 0 && sess.cursor_visible() &&
        (!sess.cursor_blink() || cursor_blink_on_ || !cursor_focused())) {
        int cx = grid_rect_.x + sess.cursor_x() * cell_w_;
        int cy = grid_rect_.y + sess.cursor_y() * cell_h_;
        Rect cr{cx, cy, cell_w_, cell_h_};

        CursorShape shape = sess.cursor_shape();
        if (!cursor_focused()) {
            painter.draw_rect(cr, pal.cursor, 1);
        } else if (shape == CursorShape::Underline) {
            int h = std::max(2, ui_px(2));
            painter.fill_rect({cx, cy + cell_h_ - h, cell_w_, h}, pal.cursor);
        } else if (shape == CursorShape::Beam) {
            int w = std::max(2, ui_px(2));
            painter.fill_rect({cx, cy + ui_px(1), w, std::max(2, cell_h_ - ui_px(2))}, pal.cursor);
        } else {
            painter.fill_rect(cr, pal.cursor);
            const auto &row = sess.visible_row(sess.cursor_y());
            if (sess.cursor_x() >= 0 && sess.cursor_x() < static_cast<int>(row.size())) {
                int lead = sess.cursor_x() - !row[sess.cursor_x()].width;
                const auto &cell = row[lead];
                painter.push_clip(cr);
                draw_cell(cell, {grid_rect_.x + lead * cell_w_, cy, cell.width * cell_w_, cell_h_},
                          pal.cursor_text);
                painter.pop_clip();
            }
        }
    }

    if (search_open_) {
        auto &theme = current_theme();
        painter.fill_rounded_rect(search_bar_rect_, theme.corner_radius_button(), theme.surface());
        painter.draw_rounded_rect(search_bar_rect_, theme.corner_radius_button(), pal.accent, 1);
        std::string status = tr("Enter / F3: next   Shift+F3: previous");
        if (state_.search && !state_.search->error.empty()) status = tr(state_.search->error.c_str());
        else if (state_.search && !index) status = tr("Searching…");
        else if (index && index->matches.empty()) status = tr("No matches");
        else if (index) status = tr("Match ") + std::to_string(state_.active_match + 1) + "/" +
                                 std::to_string(index->matches.size()) + "   ·   F3 / Shift+F3";
        status = tr("F4 Bookmarks   ·   ") + status;
        painter.draw_text({search_bar_rect_.x + ui_px(8), search_bar_rect_.bottom() - ui_px(27),
                           search_bar_rect_.width - ui_px(16), ui_px(24)}, status, theme.caption_font(),
                          theme.text_secondary(), TextAlignment::Left, VerticalAlignment::Center);
    }

    painter.pop_clip();
}

void TerminalWidget::paint_scrollbar(Painter &painter, const Palette &pal) {
    const auto &sess = *state_.session;
    int sb_count = sess.displayed_history();
    if (sb_count <= 0) return;

    int total = sb_count + sess.rows();
    int track_h = std::max(1, scrollbar_rect_.height - ui_px(8));
    int thumb_h = std::clamp(track_h * sess.rows() / total, ui_px(20), track_h);
    int thumb_y = scrollbar_rect_.y + ui_px(4) +
                  (track_h - thumb_h) * (sb_count - sess.scroll_offset()) / std::max(1, sb_count);
    int bar_w = ui_px(5);
    int bx = scrollbar_rect_.x + (scrollbar_rect_.width - bar_w) / 2;

    painter.fill_rounded_rect({bx, scrollbar_rect_.y + ui_px(4), bar_w, track_h},
                              bar_w / 2, pal.chrome_border.with_opacity(0.25f));
    painter.fill_rounded_rect({bx, thumb_y, bar_w, thumb_h}, bar_w / 2,
                              dragging_scrollbar_ ? pal.accent : current_theme().control_border());
}

void TerminalWidget::paint_status_bar(Painter &painter, const Palette &pal) {
    auto &theme = current_theme();
    const auto &sess = *state_.session;

    painter.fill_rect(status_rect_, pal.chrome_bg);
    painter.fill_rect({0, status_rect_.y, width(), 1}, pal.chrome_border);

    int dot_r = ui_px(7);
    int dot_y = status_rect_.y + (status_rect_.height - dot_r) / 2;
    painter.fill_rounded_rect({ui_px(10), dot_y, dot_r, dot_r}, dot_r / 2,
                              finished() ? theme.text_muted() : sess.scroll_offset() > 0 ? theme.warning() : theme.success());

    std::string left_msg = finished() ? exit_label() : sess.title();
    if (sess.scroll_offset() > 0) {
        left_msg += tr("  ·  SCROLL -") + std::to_string(sess.scroll_offset());
    }
    if (!toast_text_.empty() && std::chrono::steady_clock::now() < toast_until_) {
        left_msg += "  ·  " + toast_text_.text();
    }
    painter.draw_text({ui_px(24), status_rect_.y, std::max(40, width() / 2), status_rect_.height},
                      left_msg, theme.caption_font(), theme.text_secondary(),
                      TextAlignment::Left, VerticalAlignment::Center);

    int pt = font_size_override_ > 0 ? font_size_override_ : profile_.font_size;
    std::string right_msg = std::to_string(sess.cols()) + "x" + std::to_string(sess.rows()) +
                            "  ·  " + std::to_string(pt) + "pt  ·  UTF-8";
    if (finished()) right_msg = tr("Ctrl+Shift+R: Restart");
    painter.draw_text({width() / 2, status_rect_.y, width() / 2 - ui_px(10), status_rect_.height},
                      right_msg, theme.caption_font(), theme.text_muted(),
                      TextAlignment::Right, VerticalAlignment::Center);
}

size_t TerminalWidget::menu_rows() const {
    return recent_menu_ ? recent_menu_->rows.size() : menu_items_.size() + link_rows();
}

void TerminalWidget::show_menu(Point anchor, int preferred_width) {
    int mw = std::min(width(), ui_px(preferred_width));
    menu_row_height_ = std::clamp((height() - ui_px(8)) / static_cast<int>(menu_rows()), 1, ui_px(28));
    int mh = static_cast<int>(menu_rows()) * menu_row_height_ + ui_px(8);
    int mx = std::min(anchor.x, std::max(0, width() - mw - ui_px(4)));
    int my = std::min(anchor.y, std::max(0, height() - mh - ui_px(4)));
    menu_rect_ = {mx, my, mw, mh};
    menu_hovered_ = -1;
    menu_open_ = true;
    update();
}

void TerminalWidget::paint_context_menu(Painter &painter, const Palette &pal) {
    auto &theme = current_theme();
    painter.fill_rounded_rect(menu_rect_, theme.corner_radius_button(), theme.surface());
    painter.draw_rounded_rect(menu_rect_, theme.corner_radius_button(), pal.accent, 1);

    int row_h = menu_row_height_;
    int y = menu_rect_.y + ui_px(4);
    for (size_t i = 0; i < menu_rows(); ++i) {
        Rect r{menu_rect_.x + ui_px(4), y, menu_rect_.width - ui_px(8), row_h};
        if (static_cast<int>(i) == menu_hovered_) {
            painter.fill_rounded_rect(r, ui_px(5), theme.surface_active());
        }
        int item = static_cast<int>(i) - link_rows();
        painter.draw_text({r.x + ui_px(10), r.y, r.width - ui_px(16), r.height},
                          recent_menu_ ? recent_menu_->rows[i].text() :
                          item == -3 ? (menu_link_->line ? tr("Open at position") : tr("Open document")) :
                          item == -2 ? tr("Show in folder") : item == -1 ? tr("Copy link address") :
                          item == 1 && finished() ? tr("Restart") :
                          static_cast<size_t>(item) < builtin_menu_count_ ? tr(menu_items_[item].c_str()) : menu_items_[item],
                          theme.caption_font(), theme.text_primary(),
                          TextAlignment::Left, VerticalAlignment::Center);
        y += row_h;
    }
}

TermCoord TerminalWidget::hit_cell(Point pos) const {
    const auto &sess = *state_.session;
    int c = std::clamp((pos.x - grid_rect_.x) / std::max(1, cell_w_), 0, sess.cols() - 1);
    int r = std::clamp((pos.y - grid_rect_.y) / std::max(1, cell_h_), 0, sess.rows() - 1);
    return {sess.visible_first_line() + r, c};
}

Link TerminalWidget::link_at(Point pos) const {
    if (!grid_rect_.contains(pos) || links_ || state_.review || state_.browse) return {};
    auto &sess = *state_.session;
    int x = (pos.x - grid_rect_.x) / std::max(1, cell_w_);
    int y = (pos.y - grid_rect_.y) / std::max(1, cell_h_);
    if (x >= sess.cols() || y >= sess.rows()) return {};
    const auto &row = sess.visible_row(y);
    if (x >= int(row.size())) return {};
    if (row[x].link) return row[x].link->address.empty() ? Link{} : row[x].link;
    if (!row[x].printed || sess.mouse_tracking() || sess.selection().origin || dragging_scrollbar_) return {};
    return sess.path_at({sess.visible_first_line() + y, x});
}

namespace Launch = SzpontDesktop::DocumentLaunch;

struct TerminalWidget::LinkJob {
    std::shared_ptr<ExportCollection> exports;
    std::shared_ptr<DocumentOpen::Diagnostics> diagnostics;
    std::weak_ptr<DocumentReview> review;
    bool checking{};
    std::atomic<bool> cancelled{};
    int input{-1};
    Launch::File target;
    std::string selection, cwd;
    std::string approved_parent;
    bool containing_folder{};
    std::vector<std::string> args;
    std::vector<char *> argv;
    pthread_t thread{};
    bool running{};
    std::atomic<bool> ready{};
    const char *error{};
    pid_t pid{};
    TimerId timer{};

    ~LinkJob() {
        if (running) pthread_join(thread, nullptr);
        if (input >= 0) close(input);
    }

    const char *prepare_link() {
        const auto &path = target.path;
        const char *unavailable = target.version.filesystem ? "Document or folder changed" : "Document unavailable";
        char absolute[PATH_MAX];
        if (!realpath(path.c_str(), absolute)) return unavailable;
        Launch::File file{absolute};
        auto parent = file.path.substr(0, file.path.rfind('/'));
        // The approved form of xdg-open requires a nonempty parent and a
        // path shorter than 256 bytes. Never downgrade to a path-only launch.
        if (parent.empty() || file.path.size() >= 256) return "Unsupported document path";
        if (szpont_lversion(parent.c_str(), &file.parent) || szpont_lversion(absolute, &file.version))
            return unavailable;
        if (target.version.filesystem && (!Launch::same_object(target.version, file.version) ||
            target.version.changes != file.version.changes || !Launch::same_object(target.parent, file.parent) ||
            (!approved_parent.empty() && target.parent.changes != file.parent.changes)))
            return "Document or folder changed";

        struct stat st{};
        bool readable = !lstat(absolute, &st) && S_ISREG(st.st_mode) && !access(absolute, R_OK);
        file_version_t current{}, directory{};
        if (!realpath(path.c_str(), absolute) || file.path != absolute ||
            szpont_lversion(absolute, &current) || !Launch::same_object(file.version, current) ||
            file.version.changes != current.changes || szpont_lversion(parent.c_str(), &directory) ||
            !Launch::same_object(file.parent, directory) ||
            (!approved_parent.empty() && file.parent.changes != directory.changes)) return "Document or folder changed";
        if (!readable) return "Not a readable regular file";
        file.line = target.line;
        file.column = target.column;
        if (!Launch::opener_arguments({file}, containing_folder, args)) return "Cannot prepare document request";
        return nullptr;
    }

    const char *prepare() {
        if (exports) return exports->prepare(cancelled);
        if (diagnostics) {
            if (checking) return diagnostics->review(cancelled);
            if (!diagnostics->revalidate(cancelled)) return cancelled ? "Cancelled" : "Document or folder changed";
            if (auto failure = diagnostics->stage(input)) return failure;
            args = {Launch::opener, "--app", "szpontedit", "--positions0-from=-"};
        } else {
            auto failure = selection.empty() ? prepare_link() :
                DocumentOpen::prepare(selection, cwd, containing_folder, target, args);
            if (failure) return failure;
        }
        for (auto &arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);
        return nullptr;
    }

    void launch() {
        // The UI timer may run well after prepare(). Recheck the approved
        // name without following a replacement symlink before handing off.
        if (!approved_parent.empty()) {
            file_version_t parent{}, current{};
            if (szpont_lversion(approved_parent.c_str(), &parent) || !Launch::same_object(target.parent, parent) ||
                target.parent.changes != parent.changes ||
                szpont_lversion(target.path.c_str(), &current) || !Launch::same_object(target.version, current) ||
                target.version.changes != current.changes) {
                error = "Document or folder changed";
                return;
            }
        }
        pid = fork();
        if (pid < 0) error = "Cannot start xdg-open";
        if (pid != 0) return;
        if (diagnostics) {
            if (setsid() < 0 || dup2(input, STDIN_FILENO) < 0) _exit(126);
            close(input);
            if (!diagnostics->current()) _exit(Launch::stale_result);
        } else setsid();
        execv(Launch::opener, argv.data());
        _exit(127);
    }

    bool reap() {
        int status{};
        pid_t result = waitpid(pid, &status, WNOHANG);
        if (!result || (result < 0 && errno == EINTR)) return false;
        if (result < 0 || !WIFEXITED(status)) error = "Document launcher failed";
        else switch (WEXITSTATUS(status)) {
        case 0: break;
        case Launch::stale_result: error = "Document or folder changed"; break;
        case 2: error = "Unsupported or unreadable document"; break;
        case 3: error = "No associated application"; break;
        case 5: error = "Opening cancelled"; break;
        case 6: error = "Application association changed"; break;
        case 8: case Launch::partial_stale_result: error = "Partial launch; check open tabs before retrying"; break;
        case 126: error = "Cannot attach diagnostic input"; break;
        case 127: error = "Cannot start xdg-open"; break;
        default: error = "Cannot launch application"; break;
        }
        return true;
    }
};

void TerminalWidget::open_selection(bool containing_folder) try {
    menu_open_ = false;
    update();
    auto &session = *state_.session;
    if (session.frame_) return show_notice("Screen updating; retry opening");
    if (!session.selection().active) return show_notice("Select a document path first");
    auto text = session.extract_range(session.selection(), 3 * PATH_MAX);
    if (!text) return show_notice("Selected path too long");
    if (text->empty() || !DocumentOpen::printable(*text)) return show_notice("Select a single document path");
    if (state_.browse && state_.browse->text != text) return show_notice("History selection changed");

    // Snapshot both values on the dispatch thread, before the user can switch
    // tabs or the shell can report a different directory to the widget.
    auto job = std::make_shared<LinkJob>();
    job->selection = std::move(*text);
    job->cwd = session.working_directory();
    job->containing_folder = containing_folder;
    start_open(std::move(job), {});
} catch (const std::bad_alloc &) {
    show_notice("Not enough memory to open document");
}

void TerminalWidget::open_link(const Hyperlink &link, bool containing_folder, bool exact_name,
                               OpenResult complete) try {
    auto job = std::make_shared<LinkJob>();
    job->target = {link.path, link.version, link.parent, link.line, link.column};
    // Inferred links may intentionally follow symlinks. An export approves
    // the actual directory entry that was published, not just its referent.
    if (exact_name) job->approved_parent = link.path.substr(0, std::max<size_t>(1, link.path.rfind('/')));
    job->containing_folder = containing_folder;
    start_open(std::move(job), std::move(complete));
} catch (const std::bad_alloc &) {
    if (complete) complete("Not enough memory to open document");
    else show_notice("Not enough memory to open document");
}

void TerminalWidget::start_open(std::shared_ptr<LinkJob> job, OpenResult complete) try {
    auto fail = [&](const char *message) {
        if (complete) complete(message);
        else show_notice(message);
    };
    auto *app = Application::instance();
    if (!app || closing()) return fail("Terminal unavailable");
    const auto &path = job->target.path;
    if (!job->diagnostics && !job->exports && job->selection.empty() && (path.empty() || path.front() != '/' || path.find('\0') != std::string::npos))
        return fail("Only local documents can be opened");
    if (state_.opening_link) return fail("Already opening a document");
    if (pthread_create(&job->thread, nullptr, [](void *data) -> void * {
        auto &job = *static_cast<LinkJob *>(data);
        try { job.error = job.prepare(); }
        catch (const std::bad_alloc &) { job.error = "Not enough memory to open document"; }
        job.ready.store(true);
        return nullptr;
    }, job.get())) return fail("Cannot start document check");
    job->running = true;
    // The application owns cleanup even after the originating tab disappears.
    job->timer = app->set_interval(50, [app, job, complete, weak = weak_from_this(), session = std::weak_ptr(state_.session)] {
        auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
        bool active = self && !self->closing() && self->state_.session == session.lock();
        if ((job->diagnostics || job->exports) &&
            (!active || !self->links_ || self->links_ != job->review.lock() ||
             (!job->diagnostics && (!self->window() || !self->is_visible()))))
            job->cancelled.store(true);
        if (!job->ready.load()) return;
        if (job->running) {
            pthread_join(job->thread, nullptr);
            job->running = false;
            if (active && !job->error && !job->checking && !job->cancelled.load()) job->launch();
        }
        if (job->cancelled.load() && job->pid > 0) kill(job->pid, SIGKILL);
        if (job->pid > 0 && !job->reap()) return;
        if (job->cancelled.load() && (job->pid <= 0 || job->error))
            job->error = job->pid > 0 ? "Cancelled; check open tabs before retrying" : "Cancelled";
        app->cancel_timer(job->timer);
        if (active) {
            self->state_.opening_link = false;
            if (complete) complete(job->error);
            else if (job->error && !job->selection.empty()) self->show_notice(job->error);
            else if (job->error) self->show_notice(Message(job->error) + ": " + job->target.path);
        }
    });
    state_.opening_link = true;
} catch (const std::bad_alloc &) {
    if (complete) complete("Not enough memory to open document");
    else show_notice("Not enough memory to open document");
}

struct TerminalWidget::DocumentReview {
    struct Entry {
        Hyperlink link;
        size_t hits{};
        bool selected{}, opened{}, revealed{}, unresolved{};
        const char *error{};
        const char *skip{};
        const char *unavailable{};
    };
    TerminalSession::DocumentScan scan;
    using Key = std::tuple<std::string, size_t, size_t>;
    std::map<Key, Entry> index;
    std::vector<Entry *> rows;
    std::vector<size_t> order;
    // Map nodes are stable. Keep scan order independently of the grouped UI.
    std::vector<Entry *> occurrences, grouped;
    size_t saved_current{}, saved_top{}, skipped{};
    bool uses_base{};
    std::shared_ptr<DocumentOpen::Diagnostics> diagnostics;
    std::shared_ptr<LinkJob> pending;
    std::vector<std::pair<Rect, uint32_t>> buttons;
    std::shared_ptr<FilePicker> picker;
    std::string base;
    Message message;
    file_version_t base_version{};
    size_t current{}, top{}, page{1}, next{}, path_offset{};
    bool scanning{true}, opening{}, source{}, limited{}, exports{};

    static const std::string &name(const Hyperlink &link) {
        return link.path.empty() ? link.address : link.path;
    }

    std::string path(const Hyperlink &link) const {
        if (!link.path.empty()) return link.path;
        return (base.empty() || base == "/" ? base : base + "/") + link.address;
    }

    std::string display_path(const Hyperlink &link) const {
        return link.path.empty() && base.empty() ? tr("[choose base] ") + link.address : path(link);
    }

    bool base_current() const {
        file_version_t current{};
        return !base.empty() && !szpont_lversion(base.c_str(), &current) && Launch::same_object(current, base_version);
    }

    bool preview() const { return !grouped.empty(); }

    const DocumentOpen::Diagnostic *diagnostic(size_t row) const {
        if (!diagnostics) return nullptr;
        const auto &items = diagnostics->items;
        auto it = std::lower_bound(items.begin(), items.end(), row,
            [](const auto &item, size_t index) { return item.row < index; });
        return it != items.end() && it->row == row ? &*it : nullptr;
    }

    bool navigate(uint32_t key) {
        switch (key) {
        case XK_Right: path_offset += 8; break;
        case XK_Left: path_offset -= std::min<size_t>(8, path_offset); break;
        case XK_Up: if (current) --current; break;
        case XK_Down: if (current + 1 < rows.size()) ++current; break;
        case XK_Page_Up: current -= std::min(current, page); break;
        case XK_Page_Down: current = std::min(rows.size() - 1, current + page); break;
        case XK_Home: current = 0; break;
        case XK_End: current = rows.size() - 1; break;
        default: return false;
        }
        return true;
    }

    void prepare_collection() {
        std::vector<Entry *> ordered;
        skipped = 0;
        uses_base = false;
        const bool valid_base = base_current();
        for (auto *item : occurrences) {
            if (!item->selected) continue;
            if (ordered.size() == DocumentOpen::Diagnostics::max_records) {
                message = "Select fewer positions (max 4096 records / 512 KiB)";
                return;
            }
            const auto &link = item->link;
            const auto file = path(link);
            item->skip = nullptr;
            item->unavailable = nullptr;
            if (!link.line || !link.column || link.line > LONG_MAX || link.column > LONG_MAX)
                item->skip = "No valid line and column";
            else if (link.path.empty() && !valid_base) item->skip = "Choose base folder with B";
            else if (file.empty() || file.front() != '/' || file.size() >= PATH_MAX || !DocumentOpen::printable(file))
                item->skip = "Invalid document path";
            if (item->skip) ++skipped;
            else uses_base |= link.path.empty();
            ordered.push_back(item);
        }
        if (ordered.empty()) { message = "Select diagnostics with Space or A first"; return; }
        saved_current = current;
        saved_top = top;
        current = top = 0;
        grouped.swap(rows);
        rows.swap(ordered);
        buttons.clear();
    }

    void back() {
        diagnostics.reset();
        rows.swap(grouped);
        grouped.clear();
        current = saved_current;
        top = saved_top;
        buttons.clear();
    }
};

void TerminalWidget::review_exports(const ExportJob &job) {
    if (links_ || state_.review || state_.mouse_buttons) return show_notice("Finish document review first");
    if (job.reviewed.empty()) return show_notice("No recent exports");
    auto review = std::make_shared<DocumentReview>();
    review->exports = true;
    review->scanning = false;
    for (size_t i = 0; i < job.reviewed.size(); ++i) {
        const auto &file = job.reviewed[i];
        auto &item = review->index[{file.path, i, 0}];
        item.link = export_link(file);
        if (job.checks[i]) item.unavailable = job.checks[i] == ENOENT || job.checks[i] == ENOTDIR ?
            "Missing or moved" : "Changed or unavailable";
        review->rows.push_back(&item);
    }
    review->message = "Space adds in order · A selects all · L locates the original";
    if (search_open_) toggle_search();
    cancel_paste();
    stop_drag();
    state_.browse.reset();
    menu_open_ = dragging_scrollbar_ = false;
    set_focus();
    links_ = std::move(review);
    update();
}

void TerminalWidget::export_selection(uint32_t key, const FilePicker::OpenFile *located) try {
    using Action = ExportSelection::Action;
    auto &r = *links_;
    auto &entry = *r.rows[r.current];
    auto select = [&](size_t i, bool value) {
        if (r.rows[i]->selected == value) return;
        if (value) r.order.push_back(i);
        else r.order.erase(std::find(r.order.begin(), r.order.end(), i));
        r.rows[i]->selected = value;
    };
    if (key == XK_space || key == XK_f) {
        select(r.current, !entry.selected);
        return update();
    }
    if (key == XK_a || key == XK_n) {
        for (size_t i = 0; i < r.rows.size(); ++i) select(i, key == XK_a && !r.rows[i]->opened);
        return update();
    }
    if (key == XK_l && !located) {
        r.picker = std::make_shared<FilePicker>("Locate original export", false, "", window());
        r.picker->set_multiple(true);
        r.picker->on_paths.connect([weak = weak_from_this(), review = std::weak_ptr(links_), row = r.current,
                                    session = std::weak_ptr(state_.session)](const std::vector<FilePicker::OpenFile> &files) {
            auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
            auto panel = review.lock();
            if (!self || !panel || self->links_ != panel || panel->current != row || self->closing() ||
                self->state_.session != session.lock() || panel->opening) return;
            if (files.size() != 1 || !ExportJob::matches(files.front().version, panel->rows[row]->link.version)) {
                panel->message = "Choose the original, unchanged revision";
                return self->update();
            }
            self->export_selection(XK_l, &files.front());
        });
        r.picker->show();
        return;
    }
    if (!located && key != XK_v && key != XK_c && key != XK_Return && key != XK_KP_Enter &&
        key != XK_o && key != XK_g && key != XK_r) return;
    if (state_.opening_link) { r.message = "Already checking a document"; return update(); }
    if (!located && r.order.empty()) {
        if (key == XK_r) { r.message = "No failed launches"; return update(); }
        if (entry.opened) { r.message = "Already opened · Space to select again"; return update(); }
        select(r.current, true);
    }
    auto job = std::make_shared<LinkJob>();
    job->review = links_;
    job->checking = true;
    job->exports = std::make_shared<ExportCollection>();
    auto &batch = *job->exports;
    batch.action = located ? Action::Locate : key == XK_v ? Action::Check : key == XK_c ? Action::Copy : Action::Open;
    if (located) batch.items.push_back({r.current, located->path, entry.link.version, located->parent});
    else for (auto i : r.order) {
        if (key == XK_r && !r.rows[i]->unresolved) continue;
        if (batch.action == Action::Open) batch.requests.push_back({key == XK_r ? r.rows[i]->revealed : key == XK_g});
        const auto &link = r.rows[i]->link;
        batch.items.push_back({i, link.path, link.version, link.parent});
    }
    if (batch.items.empty()) { r.message = "No failed launches"; return update(); }
    static unsigned serial;
    if (batch.action == Action::Copy) batch.offer.transaction = (static_cast<unsigned long>(getpid()) << 32) | ++serial;
    r.pending = job;
    r.opening = true;
    r.buttons.clear();
    update();
    start_open(job, [this, job](const char *error) {
        if (!links_ || links_->pending != job) return;
        auto &r = *links_;
        r.pending.reset();
        r.opening = false;
        auto &batch = *job->exports;
        if (error && batch.action != Action::Open) { r.message = error; return update(); }
        bool blocked = false;
        for (size_t i = 0; i < batch.items.size(); ++i) {
            auto &item = batch.items[i];
            auto &row = *r.rows[item.row];
            row.unavailable = item.problem;
            if (batch.action == Action::Open) {
                row.opened = batch.requests[i].sent;
                row.revealed = batch.requests[i].reveal;
                row.unresolved = row.selected = !row.opened;
                row.error = item.problem || row.opened ? nullptr : error ? error : "Cannot launch application";
            } else if (item.problem || batch.action == Action::Locate) {
                row.error = nullptr;
                row.opened = false;
            }
            if (item.problem || (batch.action == Action::Open && row.error)) {
                if (!blocked) r.current = item.row;
                blocked = true;
            } else {
                row.link.parent = item.parent;
                if (batch.action == Action::Locate) row.link.path.swap(item.path);
            }
        }
        if (batch.action == Action::Open) {
            r.order.erase(std::remove_if(r.order.begin(), r.order.end(), [&](size_t i) {
                return !r.rows[i]->selected;
            }), r.order.end());
            if (blocked) {
                auto &first = *r.rows[r.current];
                r.message = Message(first.unavailable ? first.unavailable : first.error) + " · " + "R Retry";
            }
        } else if (blocked) r.message = Message(r.rows[r.current]->unavailable) + " · L Locate or Space skip";
        else if (batch.action == Action::Copy) {
            // Timer dispatch may lag the worker. Never publish a partial offer.
            auto epoch = szpont_tree_epoch();
            for (const auto &item : batch.items) {
                if (!item.current()) {
                    r.current = item.row;
                    r.rows[item.row]->unavailable = "Document or folder changed";
                    r.message = "Copy cancelled: export changed";
                    return update();
                }
            }
            if (epoch != szpont_tree_epoch()) {
                r.message = "Files changed during copy · V to recheck";
                return update();
            }
            r.message = X11Backend::instance().copy_data(window()->backend_handle(), batch.formats) ?
                Message("Copied files: ") + std::to_string(batch.items.size()) + " · Paste in Szponter" : "Copy failed";
        } else r.message = batch.action == Action::Locate ? "Original located for this group" : "Selection verified";
        update();
    });
} catch (const std::bad_alloc &) {
    links_->message = "Not enough memory for export selection";
    update();
}

void TerminalWidget::review_documents() try {
    auto &sess = *state_.session;
    if (links_ || closing() || starting_ || export_pending() || state_.review || state_.mouse_buttons) return;
    if (sess.frame_ || sess.alt_screen()) return show_notice("Return to normal terminal history first");
    if (state_.browse && !history_selection_valid()) return;
    if (search_open_) toggle_search();
    cancel_paste();
    stop_drag();
    state_.browse.reset();
    menu_open_ = dragging_scrollbar_ = false;
    set_focus();
    links_ = std::make_shared<DocumentReview>();
    auto &scan = links_->scan;
    scan.range = sess.selection();
    if (!scan.range.active) scan.range = {{0, 0}, {sess.last_history_line(), sess.cols() - 1}};
    scan.next = std::min(scan.range.anchor.line, scan.range.end.line);
    scan.stop = std::max(scan.range.anchor.line, scan.range.end.line) + 1;
    scan.epoch = sess.history_epoch_;
    scan.dropped = sess.dropped_rows_;
    scan_documents();
} catch (const std::bad_alloc &) {
    links_.reset();
    show_notice("Not enough memory to review documents");
}

void TerminalWidget::scan_documents() try {
    auto &r = *links_;
    auto &sess = *state_.session;
    if (sess.history_epoch_ != r.scan.epoch || sess.dropped_rows_ - r.scan.dropped > uint64_t(r.scan.next)) {
        links_.reset();
        return show_notice("History changed during scan; retry document review");
    }
    for (auto &link : sess.scan_documents(r.scan, 8192)) {
        DocumentReview::Key key{DocumentReview::name(link), link.line, link.column};
        if (r.index.size() == DocumentOpen::Diagnostics::max_records && !r.index.count(key)) {
            r.limited = true;
            break;
        }
        auto &entry = r.index[std::move(key)];
        r.occurrences.push_back(&entry);
        ++entry.hits;
        entry.link = std::move(link); // Prefer the most recent surviving occurrence.
    }
    if (!r.limited && r.scan.next < r.scan.stop) {
        Application::instance()->set_timeout(1, [weak = weak_from_this(), review = std::weak_ptr(links_)] {
            auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
            if (self && self->links_ && self->links_ == review.lock()) self->scan_documents();
        });
    } else {
        r.scanning = false;
        for (auto &[key, entry] : r.index) r.rows.push_back(&entry);
        if (r.rows.empty()) r.message = "No document links found";
    }
    update();
} catch (const std::bad_alloc &) {
    links_.reset();
    show_notice("Not enough memory to scan history");
}

void TerminalWidget::open_next_document() {
    auto &r = *links_;
    while (r.next < r.rows.size()) {
        auto *entry = r.rows[r.next++];
        if (!entry->selected) continue;
        Hyperlink target = entry->link;
        if (target.path.empty()) {
            if (r.base.empty()) { entry->error = "Choose a base folder first"; continue; }
            if (!r.base_current()) {
                entry->error = "Base folder changed; choose it again";
                continue;
            }
            target.path = r.path(target);
        }
        entry->error = nullptr;
        entry->opened = false;
        r.current = r.next - 1;
        update();
        return open_link(target, false, false, [this, review = std::weak_ptr(links_), entry](const char *error) {
            if (!links_ || links_ != review.lock()) return;
            entry->error = error;
            entry->opened = !error;
            entry->selected = bool(error);
            // Also yield after synchronous setup errors; do not recurse through a batch.
            Application::instance()->set_timeout(0, [weak = weak_from_this(), review] {
                auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
                if (self && self->links_ && self->links_ == review.lock() && self->links_->opening)
                    self->open_next_document();
            });
        });
    }
    r.opening = false;
    for (size_t i = 0; i < r.rows.size(); ++i)
        if (r.rows[i]->error) { r.current = i; break; }
    update();
}

void TerminalWidget::invalidate_diagnostics() {
    links_->diagnostics.reset();
    links_->message = "Source changed; press R to review again";
    update();
}

void TerminalWidget::diagnostic_job(bool checking) {
    auto &r = *links_;
    auto job = std::make_shared<LinkJob>();
    job->review = links_;
    job->checking = checking;
    if (checking) {
        auto batch = std::make_shared<DocumentOpen::Diagnostics>();
        if (r.uses_base) {
            batch->base = r.base;
            batch->version = r.base_version;
        }
        for (size_t i = 0; i < r.rows.size(); ++i) {
            auto &entry = *r.rows[i];
            if (entry.skip) continue;
            const auto &link = entry.link;
            auto &item = batch->items.emplace_back();
            item.row = i;
            item.source = {r.path(link), link.version, link.parent, link.line, link.column};
        }
        r.diagnostics.reset();
        job->diagnostics = std::move(batch);
    } else job->diagnostics = r.diagnostics;
    r.pending = job;
    r.opening = true;
    r.buttons.clear();
    update();
    start_open(job, [this, job](const char *error) {
        if (!links_ || links_->pending != job) return;
        auto &r = *links_;
        r.pending.reset();
        r.opening = false;
        if (error && !job->checking && !std::strcmp(error, "Document or folder changed"))
            return invalidate_diagnostics();
        if (error) r.message = error;
        else {
            auto &batch = *job->diagnostics;
            if (job->checking) r.diagnostics = job->diagnostics;
            for (const auto &item : batch.items) {
                auto &entry = *r.rows[item.row];
                entry.unavailable = entry.error = item.skip;
                if (!job->checking && !item.skip) {
                    entry.opened = true;
                    entry.selected = false;
                }
            }
            if (!job->checking) {
                r.message = Message("Sent ") + std::to_string(batch.eligible) + " positions to SzpontEdit";
                r.diagnostics.reset();
            }
        }
        update();
    });
}

void TerminalWidget::document_key(uint32_t key) try {
    auto &r = *links_;
    if ((r.picker && r.picker->is_visible()) || export_pending()) return;
    if (r.source) { r.source = false; return update(); }
    if (key == XK_Escape) {
        if (r.exports) {
            if (r.pending) r.pending->cancelled.store(true);
            links_.reset();
            return update();
        }
        if (r.pending) {
            r.pending->cancelled.store(true);
            return update();
        }
        if (r.preview()) {
            r.back();
            r.path_offset = 0;
            r.message.clear();
            return update();
        }
        links_.reset(); // Discard pending launches, leaving any active child to be reaped.
        return update();
    }
    if (r.scanning || r.rows.empty() || r.opening) return;
    auto &entry = *r.rows[r.current];
    auto &link = entry.link;
    r.message.clear();
    if (key != XK_Right && key != XK_Left) r.path_offset = 0;
    if (r.navigate(key)) return update();
    if (r.exports) return export_selection(key);
    if (r.preview()) {
        if (key == XK_o || key == XK_O) {
            if (r.diagnostics && r.diagnostics->approved) return diagnostic_job(false);
            if (r.diagnostics && r.diagnostics->eligible) {
                r.message = "Select fewer positions (max 4096 records / 512 KiB)";
                return update();
            }
            r.message = "No approved positions; R to check again";
            return update();
        }
        if (key == XK_r || key == XK_R) {
            r.back();
            r.prepare_collection();
            if (r.preview() && r.rows.size() > r.skipped) return diagnostic_job(true);
            return update();
        }
        using Format = DocumentOpen::Diagnostics::Format;
        Format format = Format::Verified;
        if (key == XK_a || key == XK_A) format = Format::Automatic;
        else if (key == XK_p || key == XK_P) format = Format::Portable;
        else if (key != XK_Return && key != XK_KP_Enter) return update();
        if (!r.diagnostics || !r.diagnostics->eligible) {
            r.message = "No approved positions; R to check again";
            return update();
        }
        auto image = r.diagnostics->report(format);
        if (!image) {
            r.message = "Select fewer positions (max 4096 records / 512 KiB)";
            return update();
        }
        auto job = std::make_shared<ExportJob>();
        job->session = state_.session;
        job->diagnostics = r.diagnostics;
        job->position_review = links_;
        job->frozen = std::move(image);
        job->kind = ExportJob::Kind::Positions;
        job->positions = job->encoded = true; // Binary stream: no BOM or line ending conversion.
        const size_t omitted = r.rows.size() - r.diagnostics->eligible;
        if (!omitted && !r.limited && format == Format::Verified) return pick_destination(job);
        auto detail = Message("Approved ") + std::to_string(r.diagnostics->eligible) + " · Skipped " +
            std::to_string(omitted) + " · " + std::to_string(job->image().size()) + " bytes";
        if (r.limited) detail = detail + " (scan limit)";
        present_dialog(format == Format::Portable ? "Portable: no versions or encodings" :
                       format == Format::Automatic ? "SZPOS1: automatic decoding" : "SZPOS1",
            detail, omitted || r.limited ? "Save valid…" : "Save…", [this, job] {
                if (links_ == job->position_review && links_->diagnostics == job->diagnostics) pick_destination(job);
            });
        return;
    }
    switch (key) {
    case XK_o: case XK_O: case XK_e: case XK_E:
        r.prepare_collection();
        if (r.preview() && r.rows.size() > r.skipped) return diagnostic_job(true);
        break;
    case XK_space: entry.selected = !entry.selected; break;
    case XK_a: case XK_n: case XK_f:
        for (auto *item : r.rows) {
            if (key == XK_f && DocumentReview::name(item->link) != DocumentReview::name(link)) continue;
            item->selected = key != XK_n && !item->opened;
        }
        break;
    case XK_b: {
        r.picker = std::make_shared<FilePicker>("Base for unresolved relative paths", false, r.base, window());
        r.picker->choose_directory().connect([weak = weak_from_this(), review = std::weak_ptr(links_)]
            (const std::string &path, file_version_t version) {
            auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
            auto r = review.lock();
            if (!self || !r || self->links_ != r) return;
            r->base = path;
            r->base_version = version;
            for (auto *item : r->rows) if (item->link.path.empty() && !item->opened) item->error = nullptr;
            self->update();
        });
        r.picker->show();
        break;
    }
    case XK_g: {
        auto &sess = *state_.session;
        auto removed = sess.dropped_rows_ - r.scan.dropped;
        r.message = "Source changed or expired";
        if (sess.frame_ || sess.history_epoch_ != r.scan.epoch || removed > uint64_t(link.first.line) ||
            link.last.line - int(removed) >= sess.total_lines()) break;
        TerminalSession::DocumentScan check;
        check.range = {link.first, link.last, true};
        check.dropped = r.scan.dropped;
        check.next = link.first.line;
        check.stop = link.last.line + 1;
        for (const auto &candidate : sess.scan_documents(check, INT_MAX)) {
            if (candidate.path != link.path || candidate.address != link.address ||
                candidate.line != link.line || candidate.column != link.column) continue;
            auto first = link.first, last = link.last;
            first.line -= int(removed);
            last.line -= int(removed);
            sess.selection() = {first, last, true};
            sess.scroll_to(sess.scrollback_count() - first.line + sess.rows() / 3);
            r.message.clear();
            r.source = true;
            break;
        }
        break;
    }
    case XK_r: case XK_Return: case XK_KP_Enter:
        if (state_.opening_link) { r.message = "Already opening a document"; break; }
        if (key == XK_r) for (auto *item : r.rows) item->selected = bool(item->error);
        if (std::none_of(r.rows.begin(), r.rows.end(), [](auto *item) { return item->selected; })) {
            if (key == XK_r) break;
            entry.selected = true;
        }
        r.opening = true;
        r.next = 0;
        return open_next_document();
    }
    update();
} catch (const std::bad_alloc &) {
    if (links_) links_->message = "Out of memory";
    update();
}

void TerminalWidget::paint_documents(Painter &p) {
    auto &r = *links_;
    auto &theme = current_theme();
    const int h = ui_px(25), pad = ui_px(6), w = width() - 2 * pad;
    r.buttons.clear();
    p.fill_rect({0, 0, width(), height()}, theme.surface());
    auto label = [&](int y, const std::string &text, bool active = false) {
        Rect box{pad, y, w, h};
        if (active) p.fill_rect(box, theme.accent());
        p.draw_text(box, text, theme.caption_font(), active ? theme.accent_text() : theme.text_primary(),
                    TextAlignment::Left, VerticalAlignment::Center);
    };
    if (r.source) {
        auto pal = current_palette();
        p.fill_rect({0, 0, width(), height()}, pal.bg);
        paint_terminal(p, pal);
        const auto &sess = *state_.session;
        int row = state_.session->selection().anchor.line - sess.visible_first_line();
        label(row >= sess.rows()/2 ? 0 : height() - h, tr("Source · press any key or click to return"), true);
        return;
    }
    if (w < ui_px(360) || height() < 7*h) return label(0, tr("Enlarge or Esc to close"));
    auto button = [&](int row, int slot, uint32_t key, const char *text) {
        const int slots = row == 2 || r.exports ? 6 : 5;
        Rect box{pad + slot*w/slots, height() - row*h + 1, w/slots - 2, h - 2};
        r.buttons.emplace_back(box, key);
        p.fill_rounded_rect(box, ui_px(4), theme.background());
        p.draw_text(box, text, theme.caption_font(), theme.text_primary(),
                    TextAlignment::Center, VerticalAlignment::Center);
    };
    button(1, r.exports ? 5 : 4, XK_Escape, r.opening ? tr("Esc Stop") : r.preview() ? tr("Esc Back") : tr("Esc Close"));
    if (r.scanning) return label(0, tr("Scanning document links… ") + std::to_string(r.index.size()));
    if (r.rows.empty()) return label(0, r.message.text());
    size_t selected = 0, failed = 0, opened = 0, skipped = 0, missing = 0;
    for (auto *item : r.rows) {
        selected += item->selected;
        failed += item->error != nullptr;
        opened += item->opened;
        skipped += item->skip || item->unavailable;
        if (r.exports && item->unavailable && !std::strcmp(item->unavailable, "Missing or moved")) ++missing;
    }
    if (r.exports) {
        label(0, std::string(tr("Exports ")) + std::to_string(r.current + 1) + "/" + std::to_string(r.rows.size()) +
              tr(" · Selected ") + std::to_string(selected) + " · OK " + std::to_string(opened) +
              tr(" · Changed ") + std::to_string(skipped - missing) +
              tr(" · Missing ") + std::to_string(missing) +
              tr(" · Failed ") + std::to_string(failed));
    } else if (r.preview()) {
        size_t ready = r.diagnostics ? r.diagnostics->eligible : 0;
        if (r.diagnostics) skipped = r.rows.size() - ready;
        size_t bytes = ready && r.diagnostics->approved ? r.diagnostics->approved->size() : 0;
        label(0, (r.diagnostics ? tr("Approved ") + std::to_string(ready) : tr("Preview · Opened ") + std::to_string(opened)) +
              tr(" · Skipped ") + std::to_string(skipped) + " · SZPOS1 " +
              (ready && !bytes ? ">512 KiB" : std::to_string(bytes) + tr(" bytes")) +
              (r.limited ? tr(" (scan limit)") : ""));
    } else label(0, std::string(r.scan.range.active ? tr("Selection ") : tr("History ")) + std::to_string(r.current + 1) +
          "/" + std::to_string(r.rows.size()) + (r.limited ? tr(" (limit)") : "") + tr(" · Selected ") +
          std::to_string(selected) + tr(" · Opened ") + std::to_string(opened) + tr(" · Failed ") + std::to_string(failed));
    r.page = height()/h - 5;
    r.top = std::min(r.current, std::max(r.top, r.current + 1 > r.page ? r.current + 1 - r.page : 0));
    for (size_t i = r.top; i < std::min(r.rows.size(), r.top + r.page); ++i) {
        auto &item = *r.rows[i];
        const auto &link = item.link;
        std::string row = item.selected ? "[x] " : "[ ] ";
        if (r.exports && item.selected) {
            auto pos = std::find(r.order.begin(), r.order.end(), i);
            row = "[" + std::to_string(1 + (pos - r.order.begin())) + "] ";
        }
        if (r.exports && item.unavailable) row += std::string(tr(item.unavailable)) + " · ";
        if (r.preview()) {
            auto result = r.diagnostic(i);
            row = item.skip || (result ? result->skip : item.unavailable) ? tr("Skip  ") :
                  item.opened && !item.selected ? tr("Sent  ") : result ? "OK  " : "…  ";
        }
        else if (r.exports && item.error) row += std::string(tr(item.error)) + " · ";
        else if (r.exports && item.opened) row += item.revealed ? "OK Szponter · " : "OK SzpontEdit · ";
        else if (item.error) row += "! ";
        else if (item.opened) row += "OK ";
        if (link.line) row += std::to_string(link.line) + ":" + std::to_string(link.column) + "  ";
        if (!r.preview() && item.hits > 1) row += "×" + std::to_string(item.hits) + "  ";
        if (r.preview()) row += r.display_path(link);
        else if (i > r.top && DocumentReview::name(r.rows[i-1]->link) == DocumentReview::name(link)) row += "↳";
        else row += (link.path.empty() ? "? " : "") + DocumentReview::name(link);
        int y = int(i - r.top + 1)*h;
        label(y, row, i == r.current);
        r.buttons.emplace_back(Rect{pad, y, w, h}, 0x10000u + uint32_t(i));
    }
    auto &entry = *r.rows[r.current];
    const auto &link = entry.link;
    // Keep the scroll position in path bytes, independent of the translated prefix.
    auto path = r.path(link);
    r.path_offset = path.empty() ? 0 : std::min(r.path_offset, path.size() - 1);
    while (r.path_offset && (path[r.path_offset] & 0xc0) == 0x80) --r.path_offset;
    label(height() - 4*h, r.path_offset ? "…" + path.substr(r.path_offset) : r.display_path(link));
    if (r.preview()) {
        if (r.pending) return label(height() - 3*h, r.pending->cancelled.load() ? tr("Cancelling…") :
                                  r.pending->checking ? tr("Checking documents…") : tr("Opening in SzpontEdit…"));
        auto result = r.diagnostic(r.current);
        auto reason = result ? result->skip : entry.skip ? entry.skip : entry.unavailable;
        if (reason == DocumentOpen::DiagnosticEncoding::ambiguous && WidgetLocale::polish())
            reason = "Niejednoznaczne kodowanie: Windows-1250 lub ISO-8859-2";
        label(height() - 3*h, !r.message.empty() ? r.message.text() : reason ? std::string(tr("Skip: ")) + tr(reason) :
              !result ? std::string(tr("No approved positions; R to check again")) :
              result->source.encoding + " · " + tr("Enter SZPOS1 · A Auto · P Portable"));
        button(2, 0, XK_r, tr("R Recheck"));
        button(1, 0, XK_Page_Up, "PgUp");
        button(1, 1, XK_Page_Down, "PgDn");
        if (r.diagnostics && r.diagnostics->automatic) button(2, 2, XK_a, "A Auto");
        if (r.diagnostics && r.diagnostics->portable) button(2, 3, XK_p, tr("P Portable"));
        if (r.diagnostics && r.diagnostics->approved) {
            button(1, 2, XK_o, tr("O Edit"));
            button(1, 3, XK_Return, skipped ? tr("Save valid…") : "SZPOS1…");
        }
        return;
    }
    label(height() - 3*h, r.pending && r.pending->exports && r.pending->exports->action == ExportSelection::Action::Open ?
          tr("Opening…") : r.pending ? tr("Checking exports…") : r.opening ? tr("Opening…") : !r.message.empty() ? r.message.text() :
          entry.unavailable ? tr(entry.unavailable) : entry.error ? tr(entry.error) :
          tr("↑ ↓ Move · ← → Path · Space Select · Enter Open selected or current"));
    if (r.opening) return;
    button(2, 0, XK_Page_Up, "PgUp");
    button(2, 1, XK_Page_Down, "PgDn");
    button(2, 2, XK_f, r.exports ? tr("Toggle") : tr("F File"));
    button(2, 3, XK_a, tr("A All"));
    button(2, 4, XK_n, tr("N None"));
    if (r.exports) {
        button(2, 5, XK_v, tr("V Check"));
        button(1, 0, XK_l, tr("L Locate…"));
        button(1, 1, XK_c, tr("C Copy files"));
        button(1, 2, XK_o, "O SzpontEdit");
        button(1, 3, XK_g, "G Szponter");
        button(1, 4, XK_r, tr("R Retry"));
    } else {
        button(2, 5, XK_e, tr("E Edit/save…"));
        button(1, 0, XK_b, tr("B Base…"));
        button(1, 1, XK_g, tr("G Source"));
        button(1, 2, XK_Return, tr("Open"));
        button(1, 3, XK_r, tr("R Retry"));
    }
}

void TerminalWidget::report_mouse(MouseEvent &event, int code, bool release, size_t repeat) {
    auto &sess = *state_.session;
    int col = std::clamp((event.x() - grid_rect_.x) / cell_w_, 0, sess.cols() - 1);
    int row = std::clamp((event.y() - grid_rect_.y) / cell_h_, 0, sess.rows() - 1);
    if ((code & 32) && state_.last_mouse == TermCoord{row, col}) return;
    state_.last_mouse = {row, col};
    if (event.modifiers().alt) code |= 8;
    if (event.modifiers().ctrl) code |= 16;
    sess.send_mouse(code, col, row, !release, repeat);
    event.accept();
}

void TerminalWidget::stop_drag() {
    state_.session->selection().origin.reset();
    if (drag_timer_ && Application::instance()) Application::instance()->cancel_timer(drag_timer_);
    drag_timer_ = 0;
}

void TerminalWidget::extend_drag() {
    auto &sess = *state_.session;
    auto &sel = sess.selection();
    if (!sel.origin || sess.frame_ || !window() || !is_visible()) return stop_drag();
    auto hit = hit_cell(drag_pos_);
    if (sel.rectangular) {
        // Keep the raw column even over a continuation or a soft-wrap gap.
        sel.end = hit;
    } else {
        auto target = sess.unit_at(hit, click_streak_);
        sel.extend(*sel.origin, target);
        sel.active = click_streak_ != 1 || target != *sel.origin;
    }
    update();

    bool outside = drag_pos_.y < grid_rect_.y || drag_pos_.y >= grid_rect_.bottom();
    auto *app = Application::instance();
    if (!outside || sess.alt_screen()) {
        if (drag_timer_ && app) app->cancel_timer(drag_timer_);
        drag_timer_ = 0;
    } else if (!drag_timer_ && app) {
        drag_timer_ = app->set_interval(50, [weak = weak_from_this()] {
            auto self = std::static_pointer_cast<TerminalWidget>(weak.lock());
            if (!self || !self->drag_timer_) return;
            auto session = self->state_.session;
            if (!session->selection().origin || session->frame_ || !self->window() || !self->is_visible())
                return self->stop_drag();
            session->scroll_by(self->drag_pos_.y < self->grid_rect_.y ? 1 : -1);
            self->extend_drag();
        });
    }
}

void TerminalWidget::on_mouse_down(MouseEvent &event) {
    if (mode_ == Mode::Preview || !window()) return;
    if (bookmarks_) { event.accept(); set_focus(); return; }
    if (links_) {
        event.accept();
        set_focus();
        if (links_->source) return document_key(XK_Escape);
        if (event.button() == MouseButton::Left) {
            for (auto [box, key] : links_->buttons) {
                if (!box.contains(event.pos())) continue;
                if (key >= 0x10000u) {
                    if (links_->opening) return;
                    links_->current = key - 0x10000u;
                    key = XK_space;
                }
                return document_key(key);
            }
        }
        return;
    }
    if (search_review_) {
        event.accept();
        set_focus();
        if (event.button() == MouseButton::Left) {
            for (auto [box, key] : search_review_->buttons)
                if (box.contains(event.pos())) return search_review_key(key);
        }
        return;
    }
    if (state_.browse) { set_focus(); event.accept(); return; }
    if (state_.review) {
        event.accept();
        if (event.button() != MouseButton::Left) return;
        if (state_.review->cancel.contains(event.pos())) cancel_paste();
        else if (state_.review->encoding.contains(event.pos())) switch_paste_encoding();
        else if (state_.review->confirm.contains(event.pos())) confirm_paste();
        return;
    }
    set_focus();
    reset_blink();
    stop_drag();
    pressed_link_.reset();
    pointer_ = event.pos();

    // Context menu click handling
    if (menu_open_) {
        if (menu_rect_.contains(event.pos()) && event.button() == MouseButton::Left) {
            int offset = event.y() - menu_rect_.y - ui_px(4);
            menu_open_ = false;
            if (offset < 0 || offset / menu_row_height_ >= static_cast<int>(menu_rows())) {
                update();
                return;
            }
            int row = offset / menu_row_height_;
            int idx = row - link_rows();
            if (recent_menu_) select_recent(row);
            else if (idx == -3 && menu_link_) open_link(*menu_link_);
            else if (idx == -2 && menu_link_) open_link(*menu_link_, true);
            else if (idx == -1 && menu_link_) {
                bool copied = X11Backend::instance().copy_text(window()->backend_handle(), menu_link_->address,
                                                                X11Backend::Channel::Clipboard);
                show_toast(copied ? "Link address copied" : "Copy failed");
            } else if (idx == 0) copy_selection();
            else if (idx == 1 && finished()) restart();
            else if (idx == 1) paste_clipboard();
            else if (idx == 2) toggle_search();
            else if (idx == 3) clear_active();
            else if (idx == 4) zoom(1);
            else if (idx == 5) zoom(-1);
            else if (idx >= 6 && static_cast<size_t>(idx - 6) < menu_actions_.size()) menu_actions_[idx - 6]();
            update();
            return;
        }
        menu_open_ = false;
        update();
    }

    auto &sess = *state_.session;

    if (sess.mouse_tracking() && !event.modifiers().shift && grid_rect_.contains(event.pos())) {
        int button = mouse_button(event.button());
        state_.mouse_buttons |= 1 << button;
        report_mouse(event, button);
        return;
    }

    // Shift bypasses application tracking; otherwise keep Ctrl+Shift available
    // for selection, just like Shift on its own.
    if (event.button() == MouseButton::Left && event.modifiers().ctrl &&
        (!event.modifiers().shift || sess.mouse_tracking()) && (pressed_link_ = link_at(event.pos()))) {
        event.accept();
        update();
        return;
    }

    if (event.button() == MouseButton::Right) {
        recent_menu_.reset();
        menu_link_ = link_at(event.pos());
        show_menu(event.pos(), 320);
        return;
    }

    if (event.button() == MouseButton::Middle) {
        if (grid_rect_.contains(event.pos())) request_paste(X11Backend::Channel::Primary);
        event.accept();
        return;
    }

    if (event.button() != MouseButton::Left || sess.frame_) return;

    // Scrollbar drag
    if (scrollbar_rect_.contains(event.pos()) && sess.scrollback_count() > 0) {
        dragging_scrollbar_ = true;
        sb_drag_y_ = event.y();
        sb_drag_offset_ = sess.scroll_offset();
        int track_h = std::max(1, scrollbar_rect_.height - ui_px(8));
        float ratio = std::clamp(static_cast<float>(event.y() - scrollbar_rect_.y - ui_px(4)) / track_h, 0.0f, 1.0f);
        sess.scroll_to(static_cast<int>((1.0f - ratio) * sess.scrollback_count()));
        sb_drag_offset_ = sess.scroll_offset();
        update();
        return;
    }

    // Selection (single / double / triple click)
    if (!grid_rect_.contains(event.pos()) || closing()) return;
    drag_pos_ = event.pos();
    // Shift+Alt avoids the desktop's Alt+button window move grab and
    // overrides application mouse tracking through the normal Shift path.
    if (event.modifiers().alt && event.modifiers().shift) {
        click_streak_ = 0;
        auto hit = hit_cell(drag_pos_);
        sess.selection() = {hit, hit, true, std::make_pair(hit, hit), true};
        event.accept();
        update();
        return;
    }
    auto now = std::chrono::steady_clock::now();
    auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_click_time_).count();
    if (dt < 380 && std::abs(event.x() - last_click_pos_.x) < 6 &&
        std::abs(event.y() - last_click_pos_.y) < 6) {
        click_streak_ = (click_streak_ % 3) + 1;
    } else {
        click_streak_ = 1;
    }
    last_click_time_ = now;
    last_click_pos_ = event.pos();

    auto bounds = sess.unit_at(hit_cell(drag_pos_), click_streak_);
    sess.selection() = {bounds.first, bounds.second, click_streak_ != 1, bounds};
    event.accept();
    update();
}

void TerminalWidget::on_mouse_leave(MouseEvent &) {
    pointer_ = {-1, -1};
    pressed_link_.reset();
    update();
}

void TerminalWidget::on_mouse_move(MouseEvent &event) {
    if (bookmarks_ || links_ || state_.review || search_review_ || state_.browse) { event.accept(); return; }
    if (mode_ == Mode::Preview || !window()) return;
    if (menu_open_) {
        int next = -1;
        if (menu_rect_.contains(event.pos())) {
            next = (event.y() - menu_rect_.y - ui_px(4)) / menu_row_height_;
            if (next < 0 || next >= static_cast<int>(menu_rows())) next = -1;
        }
        if (next != menu_hovered_) { menu_hovered_ = next; update(); }
        return;
    }
    auto &sess = *state_.session;

    auto previous_link = link_at(pointer_);
    auto next_link = link_at(event.pos());
    if (!same_link(previous_link, next_link) || (next_link && !profile_.status_bar &&
        (pointer_.y >= height() / 2) != (event.y() >= height() / 2))) update();
    pointer_ = event.pos();
    if (pressed_link_) { event.accept(); return; }
    if (sess.frame_ && (dragging_scrollbar_ || sess.selection().origin)) return;
    if (dragging_scrollbar_) {
        int track_h = std::max(1, scrollbar_rect_.height - ui_px(8));
        int dy = event.y() - sb_drag_y_;
        int delta_lines = -(dy * sess.scrollback_count()) / track_h;
        sess.scroll_to(sb_drag_offset_ + delta_lines);
        update();
        return;
    }

    if (sess.selection().origin) {
        drag_pos_ = event.pos();
        extend_drag();
        event.accept();
        return;
    }
    if (event.modifiers().shift || (!state_.mouse_buttons && !grid_rect_.contains(event.pos()))) return;
    if (sess.mouse_tracking() == 1003 || (sess.mouse_tracking() == 1002 && state_.mouse_buttons)) {
        int button = 0;
        while (button < 3 && !(state_.mouse_buttons & (1 << button))) ++button;
        report_mouse(event, 32 | button);
    }
}

void TerminalWidget::on_mouse_up(MouseEvent &event) {
    if (bookmarks_ || links_ || state_.review || search_review_) { event.accept(); return; }
    if (mode_ == Mode::Preview || !window()) return;
    int button = mouse_button(event.button());
    if (state_.mouse_buttons & (1 << button)) {
        state_.mouse_buttons &= ~(1 << button);
        report_mouse(event, button, true);
        return;
    }
    if (event.button() != MouseButton::Left) return;
    if (auto link = std::move(pressed_link_)) {
        event.accept();
        if (event.modifiers().ctrl && (!state_.session->mouse_tracking() || event.modifiers().shift) &&
            same_link(link, link_at(event.pos()))) open_link(*link);
        return;
    }
    dragging_scrollbar_ = false;
    if (state_.session->selection().origin) {
        // Output may have scrolled under a stationary pointer since the last hit.
        if (drag_pos_.x != event.x() || drag_pos_.y != event.y()) {
            drag_pos_ = event.pos();
            extend_drag();
        }
        stop_drag();
        publish_selection(X11Backend::Channel::Primary);
        event.accept();
    }
}

void TerminalWidget::on_mouse_wheel(MouseEvent &event) {
    if (bookmarks_) { event.accept(); return; }
    if (links_) {
        event.accept();
        return document_key(event.wheel() > 0 ? XK_Down : XK_Up);
    }
    if (!event.wheel()) return;
    if (search_review_) {
        event.accept();
        return search_review_key(event.wheel() > 0 ? XK_Page_Down : XK_Page_Up);
    }
    if (state_.browse) { event.accept(); return; }
    if (state_.review) { page_paste(event.wheel() > 0); event.accept(); return; }
    if (mode_ == Mode::Preview || !window()) return;
    auto &sess = *state_.session;
    const auto mods = event.modifiers();
    const int64_t delta = event.wheel();
    const bool up = delta < 0;
    const size_t pulses = static_cast<size_t>(up ? -delta : delta);
    const auto &sel = sess.selection();
    const bool to_pty = !mods.shift && !sel.origin && !sel.active && !sess.scroll_offset() &&
                        !dragging_scrollbar_ && grid_rect_.contains(event.pos()) && sess.accepts_input();
    if (to_pty && sess.mouse_tracking()) {
        report_mouse(event, up ? 64 : 65, false, pulses);
    } else if (to_pty && sess.alt_screen() && sess.alt_scroll()) {
        reset_blink();
        send_special_key(up ? XK_Up : XK_Down, mods, {}, pulses);
    } else {
        const int64_t offset = sess.screen_.offset - 3 * delta;
        sess.scroll_to(static_cast<int>(std::clamp<int64_t>(offset, 0, sess.scrollback_count())));
        if (sel.origin) extend_drag();
    }
    event.accept();
}

void TerminalWidget::toggle_history() {
    auto &sess = *state_.session;
    if (state_.browse) {
        state_.browse.reset();
        if (!sess.alt_screen()) {
            sess.selection() = {};
            if (sess.frame_) sess.frame_->selection = {};
            sess.scroll_to(0);
        }
    } else {
        if (sess.alt_screen() || sess.frame_ || state_.mouse_buttons || state_.review) return;
        cancel_paste();
        if (search_open_) toggle_search();
        menu_open_ = dragging_scrollbar_ = false;
        stop_drag();
        toast_text_.clear();
        auto &browse = state_.browse.emplace();
        auto &sel = sess.selection();
        // Keep even an unmarked cursor as a one-graphic selection. The session
        // remaps both inclusive edges on reflow and invalidates overwritten rows.
        if (!sel.active) {
            int line = sess.visible_first_line() + sess.cursor_y();
            int last = std::max(0, sess.line_at(line).extent() - 1);
            auto unit = sess.unit_at({line, std::min(last, sess.cursor_x())}, 1);
            sel.extend(unit, unit);
        } else browse.marked = true;
        browse.revision = sess.text_revision_;
        browse.text = sess.export_snapshot(TerminalSession::ExportRange::Selection);
        reveal_history_cursor();
    }
    sync_blink();
    update();
}

void TerminalWidget::reveal_history_cursor() {
    auto &sess = *state_.session;
    const auto &sel = sess.selection();
    if (!sel.active) {
        // Stay modal until explicit movement or Escape: never send the next
        // Enter (intended to copy) to the foreground process after eviction.
        *state_.browse = {};
        return;
    }
    int first = sess.visible_first_line();
    int row = sel.end.line - first;
    if (state_.browse->cols != sess.cols()) {
        state_.browse->cols = sess.cols();
        state_.browse->column = sess.graphic_at(sel.end).col;
    }
    if (row < 0) sess.scroll_by(-row);
    else if (row >= sess.rows()) sess.scroll_by(sess.rows() - 1 - row);
}

bool TerminalWidget::history_selection_valid() {
    auto &sess = *state_.session;
    if (sess.frame_ || sess.alt_screen() || !sess.selection().active) return false;
    // A combining suffix can arrive without replacing the base cell. Never
    // silently copy or extend a different string at the remapped coordinates.
    if (state_.browse->revision != sess.text_revision_ &&
        state_.browse->text != sess.export_snapshot(TerminalSession::ExportRange::Selection)) {
        sess.selection() = {};
        *state_.browse = {};
        update();
        return false;
    }
    return true;
}

void TerminalWidget::history_key(uint32_t sym, bool ctrl, bool shift) {
    auto &sess = *state_.session;
    if (sym == XK_Escape) return toggle_history();
    if (sess.frame_ || sess.alt_screen()) return;
    if (sym == XK_Return || sym == XK_KP_Enter ||
        (ctrl && (sym == XK_c || sym == XK_C || sym == XK_Insert))) return copy_selection();

    auto &browse = *state_.browse;
    auto &sel = sess.selection();
    bool extend = browse.sticky || shift;
    if (!sel.active && (extend || sym == XK_space)) return;
    auto p = sess.graphic_at(sel.active ? sel.end : TermCoord{sess.visible_first_line(), 0});
    auto base = sess.unit_at(sel.active ? sel.anchor : p, 1);
    bool vertical = false;
    switch (sym) {
    case XK_space:
        browse.sticky = !browse.marked;
        extend = browse.sticky;
        break;
    case XK_Left: case XK_Right: {
        int dir = sym == XK_Left ? -1 : 1;
        if (!ctrl) {
            p = sess.step_graphic(p, dir, true);
            break;
        }
        if (dir > 0) {
            auto last = sess.word_bounds_at(p.line, p.col).second;
            p = sess.step_graphic(sess.graphic_at(last), 1, true);
        } else p = sess.step_graphic(p, -1, true);
        while (sess.line_at(p.line).cells[p.col].codepoint == ' ') {
            auto next = sess.step_graphic(p, dir, true);
            if (next == p) break;
            p = next;
        }
        if (dir < 0) p = sess.word_bounds_at(p.line, p.col).first;
        break;
    }
    case XK_Up: case XK_Down: case XK_Page_Up: case XK_Page_Down: {
        int step = sym == XK_Up || sym == XK_Down ? 1 : sess.rows();
        p.line += sym == XK_Up || sym == XK_Page_Up ? -step : step;
        p.col = browse.column;
        vertical = true;
        break;
    }
    case XK_Home:
        p = ctrl ? TermCoord{0, 0} : sess.unit_at(p, 3).first;
        break;
    case XK_End:
        p.line = ctrl ? sess.total_lines() - 1 : sess.unit_at(p, 3).second.line;
        p.col = std::max(0, sess.line_at(p.line).extent() - 1);
        break;
    default: return;
    }
    if (extend && !history_selection_valid()) return;
    toast_text_.clear();
    p = sess.graphic_at(p);
    if (!vertical) browse.column = p.col;
    auto target = sess.unit_at(p, 1);
    sel.extend(extend ? base : target, target);
    browse.marked = extend;
    browse.revision = sess.text_revision_;
    browse.text = sess.export_snapshot(TerminalSession::ExportRange::Selection);
    reveal_history_cursor();
    update();
}

bool TerminalWidget::extend_keyboard(uint32_t sym) {
    auto &sess = *state_.session;
    auto &sel = sess.selection();
    if (sess.frame_ || sess.alt_screen() || sel.origin || (!sel.active && !sess.scroll_offset())) return false;
    int first = sess.visible_first_line();
    auto p = sess.graphic_at(sel.active ? sel.end : TermCoord{first + sess.cursor_y(), sess.cursor_x()});
    auto base = sess.unit_at(sel.active ? sel.anchor : p, 1);
    switch (sym) {
    case XK_Left:  p = sess.step_graphic(p, -1, true); break;
    case XK_Right: p = sess.step_graphic(p, 1, true); break;
    case XK_Up:    --p.line; break;
    case XK_Down:  ++p.line; break;
    case XK_Page_Up: case XK_Page_Down: case XK_Home: case XK_End:
        if (!sel.active) return false; // Preserve Shift+Page/Home/End history navigation.
        if (sym == XK_Home) p = sess.unit_at(p, 3).first;
        else if (sym == XK_End) p = sess.unit_at(p, 3).second;
        else p.line += sym == XK_Page_Up ? -sess.rows() : sess.rows();
        break;
    default: return false;
    }
    p = sess.graphic_at(p);
    sel.extend(base, sess.unit_at(p, 1));
    if (p.line < first) sess.scroll_by(first - p.line);
    else if (p.line >= first + sess.rows()) sess.scroll_by(first + sess.rows() - 1 - p.line);
    publish_selection(X11Backend::Channel::Primary);
    update();
    return true;
}

bool TerminalWidget::send_special_key(uint32_t sym, KeyModifiers mods, std::string_view text, size_t repeat) {
    auto &sess = *state_.session;
    const int modifier = 1 + mods.shift + 2 * mods.alt + 4 * mods.ctrl;
    auto seq = special_key(sym, modifier, sess, text);
    if (seq.empty()) return false;
    stop_drag();
    sess.selection() = {};
    sess.enqueue_input(seq, false, false, repeat);
    return true;
}

void TerminalWidget::on_key_down(KeyEvent &event) {
    if (mode_ == Mode::Preview || !window()) return;
    if (bookmarks_) {
        event.accept();
        return bookmark_key(event);
    }
    if (links_) {
        event.accept();
        return document_key(event.keysym());
    }
    if (search_review_) {
        event.accept();
        return search_review_key(event.keysym());
    }
    if (replace_dialog_->is_visible()) { event.accept(); return; }
    if (event.keysym() == XK_Escape && exporting_ && (exporting_->transcript || exporting_->positions || exporting_->searches) && exporting_->running &&
        exporting_->action == ExportJob::Action::Save) {
        event.accept();
        exporting_->cancelled = true;
        return show_notice("Checking export publication…");
    }
    reset_blink();
    const uint32_t sym = event.keysym();
    const bool ctrl = event.modifiers().ctrl;
    const bool shift = event.modifiers().shift;
    const bool alt = event.modifiers().alt;

    if (search_open_ && ctrl && !shift && !alt &&
        (sym == XK_i || sym == XK_I || sym == XK_w || sym == XK_W || sym == XK_r || sym == XK_R)) {
        auto &option = sym == XK_i || sym == XK_I ? search_case_ :
                       sym == XK_r || sym == XK_R ? search_regex_ : search_words_;
        option->set_checked(!option->is_checked());
        event.accept();
        return;
    }
    if (search_open_ && sym == XK_F4 && !ctrl && !shift && !alt) {
        event.accept();
        return open_bookmarks();
    }
    if (search_open_ && sym == XK_F3) {
        run_search(shift ? -1 : 1);
        event.accept();
        return;
    }
    if (search_open_ && sym == XK_Escape) {
        toggle_search();
        event.accept();
        return;
    }

    auto &sess = *state_.session;
    if (ctrl && shift && !alt && !state_.review &&
        (sym == XK_e || sym == XK_E || sym == XK_g || sym == XK_G)) {
        event.accept();
        return open_selection(sym == XK_g || sym == XK_G);
    }
    if (ctrl && shift && !alt && (sym == XK_l || sym == XK_L)) {
        event.accept();
        return review_documents();
    }
    bool history = ctrl && shift && !alt && (sym == XK_m || sym == XK_M);
    if (state_.browse || (history && !sess.alt_screen() && !state_.review)) {
        event.accept();
        if (history) toggle_history();
        else history_key(sym, ctrl, shift);
        return;
    }
    bool application = sess.alive() && (sess.alt_screen() || sess.app_cursor() || sess.app_keypad());
    auto keep_alive = shared_from_this();
    shortcut(event, application);
    if (event.is_accepted()) return;
    if ((state_.requesting_paste || document_) && sym == XK_Escape) {
        cancel_paste();
        event.accept();
        return;
    }
    if (state_.review) {
        event.accept();
        if (sym == XK_Escape) cancel_paste();
        else if (sym == XK_Tab && !ctrl && !alt) switch_paste_encoding();
        else if (sym == XK_Page_Up || sym == XK_Page_Down) page_paste(sym == XK_Page_Down);
        else if (ctrl && !alt && (sym == XK_Return || sym == XK_KP_Enter)) confirm_paste();
        return;
    }
    // Terminal UI shortcuts
    if (ctrl && alt && !shift && (sym == XK_B || sym == XK_b)) {
        event.accept();
        return paste_clipboard_paths();
    }
    if (ctrl && shift) {
        if (!alt && (sym == XK_I || sym == XK_i)) { event.accept(); pick_document(DocumentPaste::Contents); return; }
        if (!alt && (sym == XK_B || sym == XK_b)) { event.accept(); pick_document(DocumentPaste::Paths); return; }
        if (!alt && !sess.alt_screen() && (sym == XK_Up || sym == XK_Down)) {
            event.accept();
            auto status = sess.navigate_command(sym == XK_Up);
            if (status) show_toast(Message("Exit ") + std::to_string(*status) + " · Ctrl+Shift+O: copy output");
            else show_toast(sym == XK_Up ? "No previous command" : "End of command history");
            return;
        }
        if (!alt && !sess.alt_screen() && (sym == XK_O || sym == XK_o)) {
            event.accept();
            auto text = sess.command_output();
            if (!text) return show_toast("Command output unavailable or too large");
            if (text->empty()) return show_toast("Command produced no output");
            bool copied = X11Backend::instance().copy_text(window()->backend_handle(), *text,
                                                           X11Backend::Channel::Clipboard);
            return show_toast(copied ? "Command output copied" : "Copy failed");
        }
        if (!alt && (sym == XK_S || sym == XK_s || sym == XK_H || sym == XK_h)) {
            event.accept();
            export_text(sym == XK_S || sym == XK_s ? TerminalSession::ExportRange::Selection
                                                    : TerminalSession::ExportRange::History);
            return;
        }
        if (finished() && (sym == XK_R || sym == XK_r)) { restart(); event.accept(); return; }
        if (sym == XK_C || sym == XK_c) { copy_selection(); event.accept(); return; }
        if (sym == XK_V || sym == XK_v) { paste_clipboard(); event.accept(); return; }
        if (sym == XK_F || sym == XK_f) { toggle_search(); event.accept(); return; }
        if (sym == XK_K || sym == XK_k) { clear_active(); event.accept(); return; }
    }
    if (ctrl && (sym == XK_plus || sym == XK_equal || (!application && sym == XK_KP_Add))) {
        zoom(1); event.accept(); return;
    }
    if (ctrl && (sym == XK_minus || (!application && sym == XK_KP_Subtract))) {
        zoom(-1); event.accept(); return;
    }
    if (ctrl && sym == XK_0) {
        reset_zoom(); event.accept(); return;
    }

    if (!application && !alt) {
        if (shift && !ctrl && extend_keyboard(sym)) { event.accept(); return; }
        if (sym == XK_Insert && ctrl && !shift) { copy_selection(); event.accept(); return; }
        if (sym == XK_Insert && shift && !ctrl) { paste_clipboard(); event.accept(); return; }
        if (shift && !ctrl && sess.scrollback_count()) {
            if (sym == XK_Page_Up) { sess.scroll_by(sess.rows() / 2); event.accept(); return; }
            if (sym == XK_Page_Down) { sess.scroll_by(-sess.rows() / 2); event.accept(); return; }
            if (sym == XK_Home) { sess.scroll_to(sess.scrollback_count()); event.accept(); return; }
            if (sym == XK_End) { sess.scroll_to(0); event.accept(); return; }
        }
    }

    if (!sess.accepts_input()) return;
    // The backend removes XKB-consumed modifiers; AltGr text is not Alt input.
    if (send_special_key(sym, event.modifiers(), event.text())) {
        event.accept();
        return;
    }
    std::string seq;
    if (sym == XK_Return || sym == XK_KP_Enter) seq = "\r";
    else if (sym == XK_BackSpace) seq = ctrl ? "\b" : "\177";
    else if (sym == XK_Tab) seq = "\t";
    else if (sym == XK_Escape) seq = "\033";
    else if (ctrl) {
        if (int byte = control_byte(sym); byte >= 0) seq.push_back(static_cast<char>(byte));
    } else {
        seq = event.text();
    }

    if (!seq.empty()) {
        stop_drag();
        sess.selection() = {};
        if (seq == "\003" || seq == "\r" || seq == "\004")
            cancel_paste();
        if (alt) seq.insert(seq.begin(), '\033');
        sess.write_input(seq);
        event.accept();
    }
}

void TerminalWidget::restore_input_focus() {
    if (export_needs_review()) review_export();
    confirm_export();
    if (replace_dialog_ && replace_dialog_->is_visible()) return;
    focus_input();
}

void TerminalWidget::focus_input() {
    if (search_open_ && !bookmarks_ && !search_review_ && !is_focused()) search_box_->set_focus();
    else set_focus();
}

void TerminalWidget::sync_input_focus() {
    auto *win = window();
    bool focused = !bookmarks_ && is_visible() && is_focused() && win && win->is_focused();
    if (!focused) {
        stop_drag();
        // The picker temporarily owns X focus while the user chooses a file.
        if (!document_picker_ || !document_picker_->is_visible()) cancel_paste();
    }
    state_.session->set_input_focus(focused);
    sync_blink();
    update();
}

void TerminalWidget::on_focus_in(Event &) {
    sync_input_focus();
}

void TerminalWidget::on_focus_out(Event &) {
    sync_input_focus();
    stop_drag();
}

} // namespace SzpontTerminal
