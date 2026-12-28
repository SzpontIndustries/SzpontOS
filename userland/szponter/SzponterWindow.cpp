#include "SzponterWindow.hpp"
#include "ArchiveExtraction.hpp"
#include "UserDirectories.hpp"
#include "Toolbar.hpp"
#include "FileProperties.hpp"
#include "DocumentSearch.hpp"
#include "SavedSearches.hpp"
#include "DocumentManifest.hpp"
#include "DuplicateSearch.hpp"
#include "Config.hpp"
#include "XdgApp.hpp"
#include "../szpontdesktop/src/OpenPositionBatch.hpp"
#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <X11/keysym.h>
#include <algorithm>
#include <tuple>
#include <utility>
#include <set>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <grp.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>

namespace Szponter {
using namespace SzpontUI;
using FileOperations::Operation;
using FileOperations::Phase;
using FileOperations::Decision;

namespace {

// FilePicker translates its own controls. Its caller-supplied caption can
// contain a directory, so keep it separate from the picker's literal catalog.
class LocalPicker final : public FilePicker {
    Message caption_;
    ConnectionId connection_;
public:
    LocalPicker(Message caption, bool save, const std::string &initial, SzpontUI::Window *parent)
        : FilePicker(caption.en, save, initial, parent), caption_(std::move(caption)) {
        set_title(caption_);
        connection_ = ThemeManager::instance().region_changed.connect([this](const auto &) {
            set_title(caption_);
        });
    }
    ~LocalPicker() override { ThemeManager::instance().region_changed.disconnect(connection_); }
};

constexpr char private_files[] = "application/x-szponter-file-v1";
constexpr char search_cut[] = "application/x-szponter-search-cut-v1";
constexpr char gnome_files[] = "x-special/gnome-copied-files";
constexpr char uri_list[] = "text/uri-list";
constexpr char project_manifest_name[] = "manifest.svproject";

using DirectoryBookmarks::valid_bookmark;
using BookmarkOperation = DirectoryBookmarks::Job::Operation;

bool same_object(const file_version_t &a, const file_version_t &b) {
    return a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

bool same_version(const file_version_t &a, const file_version_t &b) {
    return same_object(a, b) && a.changes == b.changes;
}

// Extend the native FileOffer only for search cuts. The NUL-free native
// payload is followed by a journal id and ordered directory identities
// (little-endian u64s). Siblings may legitimately share a parent.
X11Backend::FileFormats encode_selection(const X11Backend::FileOffer &offer,
                                        const std::vector<file_version_t> &parents, unsigned long journal = 0) {
    auto formats = X11Backend::encode_files(offer);
    if (parents.empty() || formats.empty()) return formats;
    if (!offer.cut || !offer.transaction || parents.size() != offer.files.size()) return {};
    auto wire = std::move(formats.at(private_files));
    formats.erase(private_files);
    wire += '\0';
    auto put = [&](unsigned long n) {
        for (int i = 0; i < 8; ++i, n >>= 8) wire.push_back(static_cast<char>(n & 255));
    };
    put(journal);
    for (const auto &v : parents) { put(v.filesystem); put(v.inode); put(v.generation); }
    formats.emplace(search_cut, std::move(wire));
    return formats;
}

bool decode_search_cut(std::string_view wire, X11Backend::FileOffer &offer,
                       std::vector<file_version_t> &parents, unsigned long &journal) {
    auto end = wire.find('\0');
    if (end == wire.npos || !X11Backend::decode_files(private_files, wire.substr(0, end), offer) || !offer.cut)
        return false;
    wire.remove_prefix(end + 1);
    if (wire.size() != 8 + 24 * offer.files.size()) return false;
    auto get = [&] {
        unsigned long n = 0;
        for (int i = 0; i < 8; ++i) n |= static_cast<unsigned long>(static_cast<unsigned char>(wire[i])) << (8 * i);
        wire.remove_prefix(8);
        return n;
    };
    journal = get();
    parents.resize(offer.files.size());
    for (auto &v : parents) {
        v = {get(), get(), get(), 0};
        if (!v.filesystem) return false;
    }
    return true;
}

bool still_present(const FileItem &item) {
    file_version_t now{};
    if (item.version.filesystem)
        return !szpont_lversion(item.full_path.c_str(), &now) &&
               (item.match_line ? same_version(item.version, now) : same_object(item.version, now));
    struct stat st{};
    return !lstat(item.full_path.c_str(), &st) && st.st_ino == item.version.inode && st.st_dev == item.version.generation;
}

int watch_directory(const std::string &target) {
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) return -1;
    if (inotify_add_watch(fd, target.c_str(), IN_ONLYDIR | IN_CREATE | IN_DELETE | IN_MOVE |
                          IN_ATTRIB | IN_MODIFY | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF) >= 0) return fd;
    close(fd);
    return -1;
}

bool directory_version(const std::string &path, file_version_t &version) {
    int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) return false;
    int rc = fversion(fd, &version);
    int error = errno;
    if (close(fd) && !rc) return false;
    if (rc) errno = error;
    return !rc;
}

bool directory_matches(const std::string &path, const file_version_t &version) {
    file_version_t now{};
    if (version.filesystem) return directory_version(path, now) && same_object(version, now);
    struct stat st{};
    return !stat(path.c_str(), &st) && S_ISDIR(st.st_mode) &&
           st.st_ino == version.inode && st.st_dev == version.generation;
}

std::string lower(std::string text) {
    for (auto &character : text) character = static_cast<char>(tolower(static_cast<unsigned char>(character)));
    return text;
}

std::string trim(const std::string &text) {
    size_t start = text.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(start, end - start + 1);
}

std::string normalize_path(std::string path) {
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    return path.empty() ? std::string{"/"} : path;
}

bool text_mime(std::string_view mime) {
    return mime == "text/plain" || SzpontDesktop::XdgRegistry::document_parent(mime) == "text/plain";
}

std::string position_mime(const FileItem &item) {
    auto mime = SzpontDesktop::XdgRegistry::document_type(item.name);
    return text_mime(mime) ? mime : "text/plain";
}

FileType file_type(const std::string &name, mode_t mode) {
    if (S_ISDIR(mode)) return FileType::Directory;
    if (!S_ISREG(mode)) return FileType::Other;
    if (name.size() >= 8 && lower(name.substr(name.size() - 8)) == ".desktop") return FileType::DesktopApp;
    if (SzpontDesktop::DocumentLaunch::manifest(name) != SzpontDesktop::DocumentLaunch::Manifest::Unknown)
        return FileType::Other;
    auto mime = SzpontDesktop::XdgRegistry::document_type(name);
    if (text_mime(mime)) return FileType::Text;
    if (!mime.empty()) return FileType::Image;
    if (mode & (S_IXUSR | S_IXGRP | S_IXOTH)) return FileType::Executable;
    return FileType::Other;
}

std::string document_mime(const FileItem &item) {
    if (item.broken_symlink || !S_ISREG(item.mode) || item.type == FileType::Executable ||
        item.type == FileType::DesktopApp) return {};
    return SzpontDesktop::XdgRegistry::document_type(item.name, item.full_path);
}

std::string file_size(size_t bytes) {
    char text[32]{};
    if (bytes < 1024) snprintf(text, sizeof(text), "%zu B", bytes);
    else if (bytes < 1024 * 1024) snprintf(text, sizeof(text), "%.1f KiB", bytes / 1024.0);
    else snprintf(text, sizeof(text), "%.1f MiB", bytes / (1024.0 * 1024.0));
    return text;
}

Message space_text(FileOperations::SpaceState state, bool known, size_t required, size_t available) {
    using FileOperations::SpaceState;
    if (state == SpaceState::None) return {};
    if (!known) return tr("Space statistics unavailable", "Brak statystyk miejsca");
    return Message(state == SpaceState::Shortage ? tr("Insufficient space · ", "Za mało miejsca · ") : "") +
           message_text(tr("~%1 needed · %2 available", "Potrzeba ~%1 · dostępne %2"),
                        file_size(required), file_size(available));
}

} // namespace

class DocumentConflict final : public Widget {
    const AccountCalendar &calendar;
public:
    explicit DocumentConflict(const AccountCalendar &active) : Widget("DocumentConflict"), calendar(active) {
        for (auto &button : buttons) add_child(button);
        set_visible(false);
    }

    void present(const FileOperations::Conflict &conflict) {
        using FileOperations::Content;
        folders = conflict.folders;
        title = folders ? tr("Merge folders? Keep existing items and ask on conflicts.", "Scalić katalogi? Zachowaj zawartość i pytaj przy konfliktach.") :
            conflict.keep_only ? tr("A file appeared during transfer. Keep both or skip.", "Podczas transferu pojawił się plik. Zachowaj oba lub pomiń.") :
            conflict.reversible_move ? tr("Replace and keep the previous document for Undo?", "Zastąpić i zachować poprzedni dokument do cofnięcia?") :
            conflict.changed ? tr("Changed! Replace is permanent and clears undo history.", "Zmiana! Zastąpienie jest trwałe i czyści historię cofania.") :
                               tr("Replace is permanent and clears undo history.", "Zastąpienie jest trwałe i czyści historię cofania.");
        buttons[3]->set_text(folders ? tr("Merge", "Scal") : tr("Replace", "Zastąp"));
        buttons[3]->set_visible(!conflict.keep_only);
        buttons[4]->set_visible(conflict.content == Content::Identical);
        preview = conflict.preview;
        switch (conflict.content) {
            case Content::Identical: summary = tr("Identical bytes · Skipping keeps the source.", "Identyczne bajty · Pominięcie zachowuje źródło."); break;
            case Content::Representation: summary = tr("Same text, different encoding or line endings", "Ten sam tekst, różne kodowanie lub końce wierszy"); break;
            case Content::Different: summary = tr("Different contents", "Różna zawartość"); break;
            case Content::Unknown: summary = tr("Comparison inconclusive", "Wynik niejednoznaczny"); break;
        }
        if (!conflict.encoding.empty()) summary += " · " + conflict.encoding;
        documents[0] = conflict.incoming;
        documents[1] = conflict.existing;
        set_visible(true);
        arrange(bounds());
        window()->set_focus_scope(this);
        buttons[0]->set_focus();
        update();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int extra = folders ? 0 : 32 + 24 * int(preview.size()) + (buttons[4]->is_visible() ? 48 : 0);
        int w = std::min(width() - ui_px(24), ui_px(680)), h = std::min(height(), ui_px(246 + extra));
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        int pad = ui_px(16), row = ThemeManager::instance().control_height();
        int count = buttons[3]->is_visible() ? 4 : 3;
        int step = (w - 2 * pad + ui_px(8)) / count;
        for (int i = 0; i < count; ++i)
            buttons[i]->set_bounds({card.x + pad + i * step, card.bottom() - pad - row, step - ui_px(8), row});
        buttons[4]->set_bounds({card.x + pad, card.bottom() - pad - 2 * row - ui_px(8), w - 2 * pad, row});
    }

    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
        painter.fill_rounded_rect(card, theme.corner_radius_card(), theme.surface());
        int x = card.x + ui_px(16), w = card.width - ui_px(32);
        painter.draw_text({x, card.y + ui_px(8), w, ui_px(36)}, title, theme.title_font(), theme.text_primary());
        for (int i = 0; i < 2; ++i) {
            const auto &doc = documents[i];
            int y = card.y + ui_px(48 + 66 * i);
            auto path = doc.file.path;
            for (auto &c : path) if (static_cast<unsigned char>(c) < 32) c = '?';
            std::string label = i ? tr("Existing: ", "Istniejący: ") : tr("Incoming: ", "Przychodzący: ");
            auto slash = path.find_last_of('/');
            label += path.substr(slash + 1) + "  ·  " + path.substr(0, slash + 1);
            painter.draw_text({x, y, w, ui_px(26)}, label, theme.default_font(), theme.text_primary());
            auto modified = calendar.display(doc.modified);
            auto type = folders ? tr("Folder", "Katalog") : std::to_string(doc.size) + tr(" bytes", " bajtów");
            painter.draw_text({x, y + ui_px(26), w, ui_px(26)}, type + tr(" · Modified ", " · Zmieniono ") + modified,
                              theme.default_font(), theme.text_secondary());
        }
        if (folders) return;
        int y = card.y + ui_px(176);
        painter.draw_text({x, y, w, ui_px(28)}, summary, theme.default_font(), theme.text_primary());
        y += ui_px(30);
        for (const auto &line : preview) {
            if (y + ui_px(24) > buttons[0]->bounds().y) break;
            painter.draw_text({x, y, w, ui_px(24)}, line, theme.default_font(), theme.text_secondary());
            y += ui_px(24);
        }
    }

    bool folders{};
    std::shared_ptr<LocalButton> buttons[5]{std::make_shared<LocalButton>(tr("Cancel", "Anuluj")), std::make_shared<LocalButton>(tr("Skip", "Pomiń")),
                                      std::make_shared<LocalButton>(tr("Keep both", "Zachowaj oba")), std::make_shared<LocalButton>(tr("Replace", "Zastąp")),
                                      std::make_shared<LocalButton>(tr("Skip all byte-identical files in this transfer", "Pomiń wszystkie identyczne bajtowo pliki w tym transferze"))};
private:
    Rect card;
    Message title, summary;
    std::vector<Message> preview;
    FileOperations::Document documents[2];
};

class AppChooser final : public Widget {
public:
    AppChooser() : Widget("AppChooser") {
        add_child(programs);
        add_child(remember);
        add_child(cancel);
        add_child(open);
        open->set_style(ButtonStyle::Primary);
        set_visible(false);
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int w = std::min(width() - ui_px(24), ui_px(460));
        int h = std::min(height(), ui_px(320));
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        int pad = ui_px(16), x = card.x + pad, row = ThemeManager::instance().control_height();
        int y = card.bottom() - pad - row, half = (w - 3 * pad) / 2;
        cancel->set_bounds({x, y, half, row});
        open->set_bounds({x + half + pad, y, half, row});
        y -= row + ui_px(8);
        remember->set_bounds({x, y, w - 2 * pad, row});
        programs->set_bounds({x, card.y + ui_px(52), w - 2 * pad, std::max(row, y - card.y - ui_px(60))});
    }

    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
        painter.fill_rounded_rect(card, theme.corner_radius_card(), theme.surface());
        painter.draw_text({card.x + ui_px(16), card.y + ui_px(8), card.width - ui_px(32), ui_px(36)},
                          tr("Open with: ", "Otwórz za pomocą: ") + filename, theme.title_font(), theme.text_primary());
    }

    Rect card;
    std::string filename;
    std::shared_ptr<LocalList> programs{std::make_shared<LocalList>()};
    std::shared_ptr<LocalSwitch> remember{std::make_shared<LocalSwitch>()};
    std::shared_ptr<LocalButton> cancel{std::make_shared<LocalButton>(tr("Cancel", "Anuluj"))};
    std::shared_ptr<LocalButton> open{std::make_shared<LocalButton>(tr("Open", "Otwórz"))};
};

static std::vector<ListEntry> wrapped_rows(const std::vector<Message> &lines, int width,
                                           std::vector<size_t> *line_numbers = nullptr) {
    std::vector<ListEntry> entries;
    if (line_numbers) line_numbers->clear();
    int columns = std::max(8, width / ui_px(12));
    for (size_t index = 0; index < lines.size(); ++index) {
        const auto &line = lines[index].text();
        size_t at = 0;
        auto chunk = [&] {
            size_t start = at;
            for (int i = 0; i < columns && at < line.size(); ++i) at = Utf8::next(line, at);
            return line.substr(start, at - start);
        };
        while (at < line.size()) {
            if (line_numbers) line_numbers->push_back(index);
            entries.push_back({chunk(), chunk(), {}});
        }
    }
    return entries;
}

class TrashReport final : public Widget {
    const AccountCalendar &calendar;
public:
    std::function<void(size_t)> toggle_open;
    std::function<void()> recheck_positions;
    explicit TrashReport(const AccountCalendar &active) : Widget("TrashReport"), calendar(active) {
        add_child(rows);
        add_child(done);
        add_child(retry);
        add_child(discard);
        add_child(folder);
        add_child(redirect);
        add_child(direction);
        add_child(rescan);
        add_child(recalculate);
        add_child(undo_confirmed);
        for (auto button : {sync_selected, clean_selected, keep_selected, session_retry}) {
            add_child(button);
            button->set_visible(false);
        }
        undo_confirmed->set_visible(false);
        recalculate->set_visible(false);
        recalculate->on_click.connect([this] {
            if (auto action = recheck_positions) return action();
            if (!pending.pending_transfers.empty()) {
                recheck = true;
                return retry->on_click();
            }
            if (!reviewing) return request_balance();
            pending.planned.clear();
            retry->on_click();
        });
        add_child(earlier);
        add_child(later);
        earlier->set_visible(false);
        later->set_visible(false);
        earlier->on_click.connect([this] { if (page) comparison_page(page - 1); });
        later->on_click.connect([this] { comparison_page(page + 1); });
        direction->set_visible(false);
        rescan->set_visible(false);
        for (unsigned i = 0; i < 3; ++i) {
            add_child(decision[i]);
            decision[i]->set_visible(false);
            decision[i]->on_click.connect([this, i] {
                if (pending.usage) {
                    if (i == 2) return;
                    if (!i) usage_files = !usage_files;
                    else usage_logical = !usage_logical;
                    rows->set_entries({});
                    preview_usage();
                    arrange(bounds());
                    rows->set_selected(0);
                    rows->set_focus();
                    return update();
                }
                if (!groups.empty()) return choose_keeper(i);
                apply_direction(i);
            });
        }
        rows->on_activated.connect([this](int row) {
            if (!groups.empty()) return choose_keeper();
            if (pending.comparison) return toggle_change();
            if (row < 0 || size_t(row) >= line_numbers.size()) return;
            if (toggle_open) return toggle_open(line_numbers[row]);
            if (pending.usage) {
                auto line = line_numbers[row];
                auto index = line - usage_first;
                if (index >= usage_rows().size()) return retry->on_click();
                auto &branch = usage_rows()[index];
                branch.marked = !branch.marked;
                preview_usage();
                arrange(bounds());
                update();
                return;
            }
            if (reviewing && (!pending.held.empty() || !pending.branch_rows.empty())) return discard->on_click();
            auto index = line_numbers[row] - 1;
            if (index >= pending.pending_transfers.size()) return;
            auto &choice = pending.pending_transfers[index];
            if (choice.blocked) return;
            choice.selected = !choice.selected;
            lines[index + 1].set_mark(choice.selected);
            arrange(bounds());
            update();
        });
        folder->set_placeholder(tr("New destination folder (absolute path)", "Nowy katalog docelowy (ścieżka bezwzględna)"));
        retry->set_style(ButtonStyle::Primary);
        set_visible(false);
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int w = std::min(width() - ui_px(24), ui_px(760));
        int h = std::min(height() - ui_px(24), ui_px(460));
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        int pad = ui_px(16), row = ThemeManager::instance().control_height();
        int y = card.bottom() - pad - row;
        bool analysis = pending.usage && pending.operation == Operation::Usage;
        int extra = redirect->is_visible() || pending.comparison || !groups.empty() || analysis ? row + ui_px(8) : 0;
        int actions = 0;
        for (auto button : {sync_selected, clean_selected, keep_selected, session_retry})
            if (button->is_visible()) ++actions;
        int action_height = actions ? row + ui_px(8) : 0;
        int column = 0;
        for (auto button : {sync_selected, clean_selected, keep_selected, session_retry}) {
            if (!button->is_visible()) continue;
            int width = (w - 2 * pad) / actions;
            button->set_bounds({card.x + pad + column++ * width, y - extra - action_height, width - ui_px(4), row});
        }
        int slot = (w - 2 * pad) / 9;
        for (int i = 0; i < 3; ++i)
            decision[i]->set_bounds({card.x + pad + i * slot, y - extra, slot - ui_px(4), row});
        earlier->set_bounds({card.x + pad + 3 * slot, y - extra, slot - ui_px(4), row});
        later->set_bounds({card.x + pad + 4 * slot, y - extra, slot - ui_px(4), row});
        direction->set_bounds({card.x + pad + 5 * slot, y - extra, 2 * slot - ui_px(4), row});
        rescan->set_bounds({card.x + pad + 7 * slot, y - extra, 2 * slot, row});
        int balance_height = pending.comparison || !groups.empty() ? ui_px(52) : 0;
        recalculate->set_bounds({card.right() - pad - ui_px(124), card.y + ui_px(8), ui_px(124), row});
        rows->set_bounds({card.x + pad, card.y + ui_px(52) + balance_height, w - 2 * pad,
                          h - row - ui_px(84) - extra - balance_height - action_height});
        folder->set_bounds({card.x + pad, y - extra, w - 2 * pad - ui_px(188), row});
        redirect->set_bounds({card.right() - pad - ui_px(180), y - extra, ui_px(180), row});
        done->set_bounds({card.x + pad, y, ui_px(120), row});
        discard->set_bounds({card.x + pad + ui_px(128), y, ui_px(160), row});
        undo_confirmed->set_bounds({card.x + pad + ui_px(296), y, std::max(0, w - 2 * pad - ui_px(484)), row});
        retry->set_bounds({card.right() - pad - ui_px(180), y, ui_px(180), row});
        if (!groups.empty() || analysis) {
            int third = (w - 2 * pad) / 3;
            for (int i = 0; i < 3; ++i)
                decision[i]->set_bounds({card.x + pad + i * third, y - extra, third - ui_px(4), row});
            done->set_bounds({card.x + pad, y, third - ui_px(4), row});
            discard->set_bounds({card.x + pad + third, y, third - ui_px(4), row});
            retry->set_bounds({card.x + pad + 2 * third, y, third - ui_px(4), row});
        }
        if (pending.operation == Operation::History) {
            std::vector<ListEntry> entries;
            for (size_t i = 0; i < lines.size(); ++i) {
                auto stamp = i < history_times.size() ? history_times[i] : -1;
                entries.push_back({lines[i], stamp < 0 ? std::string{} : calendar.display(stamp), {}});
            }
            rows->set_entries(std::move(entries), true);
        } else if (toggle_open || pending.usage || reviewing || !pending.pending_transfers.empty() || !groups.empty() || pending.comparison || pending.operation == Operation::FindLinks) {
            int selected = rows->selected();
            auto line = selected >= 0 && size_t(selected) < line_numbers.size() ? line_numbers[selected] : size_t(-1);
            rows->set_entries(wrapped_rows(lines, w - 4 * pad, &line_numbers), true);
            if (line != size_t(-1)) {
                auto first = std::lower_bound(line_numbers.begin(), line_numbers.end(), line);
                rows->set_selected(int(first - line_numbers.begin()));
            }
        } else rows->set_entries(wrapped_rows(lines, w - 4 * pad), true);
    }

    std::vector<FileOperations::DiskUsage::Branch> &usage_rows() {
        auto &ranking = usage_files ? pending.usage->files : pending.usage->largest;
        return ranking.rows;
    }

    void preview_usage() {
        auto &usage = *pending.usage;
        auto &entries = usage_rows();
        lines.resize(usage_first);
        if (pending.operation != Operation::Usage) return;
        std::sort(entries.begin(), entries.end(), [this](const auto &a, const auto &b) {
            return FileOperations::DiskUsage::Ranking::larger(a, b, usage_logical);
        });
        decision[0]->set_text(usage_files ? tr("Show branches", "Pokaż gałęzie") : tr("Show files", "Pokaż pliki"));
        decision[1]->set_text(usage_logical ? tr("Sort by blocks", "Sortuj wg bloków") : tr("Sort by size", "Sortuj wg rozmiaru"));
        decision[2]->set_text(tr("Move to…", "Przenieś do…"));
        decision[0]->set_visible(true);
        decision[1]->set_visible(true);
        decision[2]->set_visible(usage_files && !entries.empty());
        discard->set_visible(!entries.empty());
        retry->set_visible(!entries.empty() || !usage.trashes.empty());
        size_t marked = 0, bytes = 0;
        for (const auto &entry : entries) {
            if (entry.marked) {
                ++marked;
                if (entry.links == 1 && entry.allocated <= SIZE_MAX - bytes) bytes += entry.allocated;
            }
            const auto &path = entry.source.path;
            lines.push_back(std::string(entry.marked ? "[x] " : "[ ] ") + file_size(entry.allocated) + " / " +
                file_size(entry.logical) + " · " + FileOperations::encode_path(usage_files ? path : path.substr(path.rfind('/') + 1)) +
                (entry.folder ? "/" : "") + (entry.errors ? tr(" · incomplete", " · niepełne") : "") +
                (entry.links > 1 ? tr(" · names: ", " · nazw: ") + std::to_string(entry.links) + tr(" (reclaim 0 B)", " (odzysk 0 B)") : ""));
        }
        lines[usage_first - 1] = Message(usage_files ? tr("Files (one name each): ", "Pliki (po jednej nazwie): ") : tr("Branches: ", "Gałęzie: ")) +
            std::to_string(entries.size()) + " / " + std::to_string(usage_files ? usage.files.count : usage.largest.count) +
            " · top " + std::to_string(FileOperations::DiskUsage::Ranking::limit) + tr(" in both rankings", " obu rankingów") +
            (usage_logical ? tr(" · on disk / logical ↓", " · na dysku / logicznie ↓") : tr(" · on disk ↓ / logical", " · na dysku ↓ / logicznie")) + tr(" · Enter selects", " · Enter zaznacza");
        summary = Message(usage.errors ? tr("Partial scan", "Skan częściowy") : tr("Disk usage", "Zajętość")) + tr(" · selected: ", " · zaznaczono: ") + std::to_string(marked);
        if (usage_files && marked) summary += tr(" · after emptying Trash: ~", " · po opróżnieniu Kosza: ~") + file_size(bytes);
    }

    void comparison_page(size_t number) {
        if (!pending.comparison) return;
        page = number;
        rows->set_entries({});
        preview_comparison();
        arrange(bounds());
        rows->set_selected(0);
        rows->set_focus();
        update();
    }

    void preview_comparison() {
        auto &data = *pending.comparison;
        auto display = [](const std::string &name) {
            return Utf8::valid(name) && name.find_first_of("\r\n\t%") == name.npos ? name : FileOperations::encode_path(name);
        };
        lines = {"A: " + display(data.roots[0].path), "B: " + display(data.roots[1].path),
                 tr("Choose a direction for a row or marked group. Missing folders will be created.", "Wybierz kierunek dla wiersza lub zaznaczonej grupy. Brakujące katalogi zostaną utworzone.")};
        bool recovery = data.checkpoint.filesystem;
        if (recovery) lines[2] = tr("Resume saved directions. After comparison select changed files again.", "Wznów zapisane kierunki. Po porównaniu wybierz ponownie zmienione pliki.");
        changes.assign(lines.size(), nullptr);
        size_t count = 0, index = 0, marked = 0, omitted = 0;
        pending.skip_active = false;
        constexpr size_t page_size = 128;
        for (auto &[name, row] : data.rows) {
            if (row.status.empty()) continue;
            if (row.state == FileOperations::Comparison::State::Active && !row.selected) pending.skip_active = true;
            if (row.selected) ++count;
            if (row.marked) ++marked;
            if (row.skip) ++omitted;
            if (index++ / page_size != page) continue;
            bool enabled = row.selectable || (recovery && row.state == FileOperations::Comparison::State::Pending);
            Message prefix = enabled ? row.marked ? "[x] " : "[ ] " : "· ";
            if (row.skip) prefix += tr("Skip · ", "Pomiń · ");
            else if (row.selected || row.state == FileOperations::Comparison::State::Done)
                prefix += row.from ? "B → A · " : "A → B · ";
            lines.push_back(prefix + row.status + " · " + display(name));
            changes.push_back(enabled ? &row : nullptr);
        }
        earlier->set_visible(index > page_size);
        later->set_visible(index > page_size);
        earlier->set_enabled(page > 0);
        later->set_enabled((page + 1) * page_size < index);
        if (index > page_size) lines[2] = tr("Page ", "Strona ") + std::to_string(page + 1) + "/" +
            std::to_string((index + page_size - 1) / page_size) + " · " + lines[2];
        direction->set_visible(recovery);
        direction->set_text(tr("Discard plan…", "Porzuć plan…"));
        retry->set_text(tr("Group [x]: ", "Grupa [x]: ") + std::to_string(marked));
        rescan->set_text(tr("Compare again", "Porównaj znów"));
        discard->set_text(pending.skip_active ? tr("Skip and continue…", "Pomiń i kontynuuj…") :
                          (recovery ? tr("Resume: ", "Wznów: ") : tr("Copy: ", "Kopiuj: ")) + std::to_string(count));
        has_selection = count != 0 || (recovery && omitted);
        discard->set_enabled(has_selection && balance_ready);
    }

    ~TrashReport() override { stop_balance(); }

    void stop_balance() {
        if (balance_timer) Application::instance()->cancel_timer(balance_timer);
        balance_timer = 0;
        if (probe.active()) probe.cancel();
        balance_ready = false;
    }

    void request_balance() {
        stop_balance();
        discard->set_enabled(false);
        recalculate->set_enabled(has_selection);
        balance = has_selection ? tr("Calculating space…", "Obliczanie miejsca…") : tr("Select documents to check space.", "Zaznacz dokumenty, aby sprawdzić miejsce.");
        resources.clear();
        update();
        if (!has_selection || !pending.comparison) return;
        // Coalesce rapid toggles. Never consume a result from an older snapshot.
        restart_probe = true;
        balance_timer = Application::instance()->set_interval(90, [this] {
            using namespace FileOperations;
            if (probe.active() && probe.progress().phase != Phase::Finished) return;
            RemovePlan unused;
            if (restart_probe) {
                if (probe.active()) probe.join(unused);
                restart_probe = false;
                auto job = pending;
                job.operation = Operation::EstimateSync;
                job.comparison = std::make_shared<Comparison>(*pending.comparison);
                if (!probe.start(std::move(job))) return;
                stop_balance();
                balance = tr("Cannot start calculation. Try again.", "Nie można rozpocząć obliczeń. Spróbuj ponownie.");
            } else {
                auto result = probe.join(unused);
                stop_balance();
                auto &c = result.capacity;
                if (result.second_capacity.state != SpaceState::None) {
                    auto describe = [](const char *label, const Capacity &pool) {
                        Message text = label;
                        if (pool.state == SpaceState::Shortage) text += tr("No space · ", "Brak miejsca · ");
                        text += pool.blocks_known ? Message(file_size(pool.required)) + " / " + file_size(pool.available) : tr("Space unknown", "Miejsce nieznane");
                        return text + tr(" · Inodes: ", " · I-węzły: ") + (pool.nodes_known ? std::to_string(pool.nodes) + "/" + std::to_string(pool.free_nodes) : "?");
                    };
                    balance = describe("A: ", c);
                    resources = describe("B: ", result.second_capacity);
                    balance_ready = result.ok;
                    discard->set_enabled(balance_ready);
                } else if (c.state == SpaceState::None) {
                    balance = tr("Check selection or compare again.", "Sprawdź wybór lub porównaj ponownie.");
                    resources = result.detail;
                } else {
                    balance = c.state == SpaceState::Shortage ? tr("Insufficient space · ", "Za mało miejsca · ") : "";
                    balance += c.blocks_known ? tr("Required ~", "Potrzeba ~") + file_size(c.required) + tr(" · available ", " · dostępne ") + file_size(c.available)
                                              : tr("Available space unknown", "Dostępne miejsce nieznane");
                    if (c.blocks_known) resources = tr("Blocks: ", "Bloki: ") + std::to_string(c.blocks) + "/" + std::to_string(c.free_blocks) + " · ";
                    resources += tr("Inodes: ", "I-węzły: ") + (c.nodes_known ? std::to_string(c.nodes) + "/" + std::to_string(c.free_nodes) : "?");
                    resources += tr(" · Conflicts: assuming both copies are kept", " · Konflikty: założono zachowanie obu kopii");
                    balance_ready = result.ok;
                    discard->set_enabled(balance_ready);
                }
            }
            update();
        });
    }

    FileOperations::Comparison::Row *focused_change() {
        auto index = size_t(rows->selected());
        return index < line_numbers.size() ? changes.at(line_numbers[index]) : nullptr;
    }

    void toggle_change() {
        auto row = focused_change();
        if (!row) return;
        row->marked = !row->marked;
        preview_comparison();
        arrange(bounds());
        rows->set_focus();
        update();
    }

    void apply_direction(unsigned choice) {
        using State = FileOperations::Comparison::State;
        if (!pending.comparison) return;
        auto &items = pending.comparison->rows;
        auto focused = focused_change();
        bool group = std::any_of(items.begin(), items.end(), [](auto &entry) { return entry.second.marked; });
        for (auto &[name, row] : items) {
            if (group ? !row.marked : &row != focused) continue;
            if (choice < 2 && (!row.selectable || !S_ISREG(row.sides[choice].mode) ||
                (row.state == State::Active && choice != row.from))) continue;
            row.marked = false;
            row.skip = choice == 2;
            row.selected = !row.skip;
            if (row.selected) row.from = choice;
        }
        preview_comparison();
        request_balance();
        arrange(bounds());
        rows->set_focus();
        update();
    }

    void preview_duplicates() {
        lines.clear();
        documents.clear();
        size_t count = 0, kept = 0, skipped = 0;
        reclaimable = 0;
        for (size_t g = 0; g < groups.size(); ++g) {
            auto &group = groups[g];
            size_t selected = std::count_if(group.begin(), group.end(), [](const auto &d) { return d.keep; });
            if (!selected) ++skipped;
            kept += selected;
            for (size_t i = 0; i < group.size(); ++i) {
                auto &doc = group[i];
                auto label = doc.keep ? tr("KEEP", "ZACHOWAJ") : selected ? tr("Trash", "Kosz") : tr("Skip", "Pomiń");
                if (selected && !doc.keep) {
                    ++count;
                    reclaimable += doc.reclaimable;
                }
                auto &path = doc.file.path;
                bool escape = !Utf8::valid(path) || path.find_first_of("\r\n\t") != std::string::npos;
                lines.push_back("#" + std::to_string(g + 1) + " · " + label + " · " + file_size(doc.size) + " · " +
                                (escape ? FileOperations::encode_path(path) : path));
                documents.emplace_back(g, i);
            }
        }
        lines.insert(lines.end(), duplicate_log.begin(), duplicate_log.end());
        balance = tr("Keep: ", "Zachowaj: ") + std::to_string(kept) + tr(" · skipped groups: ", " · pominięte grupy: ") + std::to_string(skipped) +
                  tr(" · after emptying Trash: ~", " · po opróżnieniu Kosza: ~") + file_size(reclaimable);
        resources = tr("Enter or double-click: toggle · K: folder in all groups · Delete: confirm", "Enter lub dwuklik: zmień wybór · K: katalog we wszystkich grupach · Delete: potwierdzenie");
        discard->set_text(tr("Move to trash: ", "Do kosza: ") + std::to_string(count));
        discard->set_enabled(count != 0);
    }

    void choose_keeper(unsigned choice = 3) {
        int row = rows->selected();
        if (row < 0 || size_t(row) >= line_numbers.size()) return;
        auto line = line_numbers[row];
        if (line >= documents.size()) return;
        auto [g, i] = documents[line];
        auto &doc = groups[g][i];
        if (choice == 0) {
            auto folder = DocumentManifest::folder(doc.file.path);
            for (auto &group : groups) for (auto &entry : group)
                if (DocumentManifest::folder(entry.file.path) == folder) entry.keep = true;
        } else if (choice == 1) {
            std::set<std::string> folders;
            for (auto &entry : groups[g]) if (entry.keep) folders.insert(DocumentManifest::folder(entry.file.path));
            for (auto &entry : groups[g]) if (folders.insert(DocumentManifest::folder(entry.file.path)).second) entry.keep = true;
        } else if (choice == 2) {
            for (auto &entry : groups[g]) entry.keep = false;
        } else doc.keep = !doc.keep;
        preview_duplicates();
        arrange(bounds());
        rows->set_focus();
        update();
    }

    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
        painter.fill_rounded_rect(card, theme.corner_radius_card(), theme.surface());
        painter.draw_text({card.x + ui_px(16), card.y + ui_px(8), card.width - ui_px(recalculate->is_visible() ? 164 : 32), ui_px(36)},
                          summary, theme.title_font(), theme.text_primary());
        if (pending.comparison || !groups.empty()) {
            painter.draw_text({card.x + ui_px(16), card.y + ui_px(44), card.width - ui_px(32), ui_px(26)},
                              balance, theme.default_font(), theme.text_primary());
            painter.draw_text({card.x + ui_px(16), card.y + ui_px(70), card.width - ui_px(32), ui_px(26)},
                              resources, theme.caption_font(), theme.text_secondary());
        }
    }

    Rect card;
    Message summary;
    std::vector<Message> lines;
    std::vector<time_t> history_times;
    std::vector<FileOperations::DuplicateGroup> groups;
    std::vector<size_t> line_numbers;
    std::vector<FileOperations::DuplicateGroup> deferred_groups;
    std::vector<Message> duplicate_log;
    size_t reclaimable{};
    unsigned long duplicate_recovery{};
    bool confirming_duplicates{};
    size_t usage_first{}, trash_first{};
    bool usage_files{}, usage_logical{};
    bool reviewing{};
    std::vector<FileOperations::Comparison::Row *> changes;
    size_t page{};
    std::shared_ptr<LocalButton> earlier{std::make_shared<LocalButton>("‹")};
    std::shared_ptr<LocalButton> later{std::make_shared<LocalButton>("›")};
    std::shared_ptr<LocalButton> direction{std::make_shared<LocalButton>()};
    std::shared_ptr<LocalButton> decision[3]{std::make_shared<LocalButton>("A → B"), std::make_shared<LocalButton>("B → A"),
                                        std::make_shared<LocalButton>(tr("Skip", "Pomiń"))};
    std::shared_ptr<LocalButton> rescan{std::make_shared<LocalButton>(tr("Compare again", "Porównaj ponownie"))};
    std::shared_ptr<LocalButton> recalculate{std::make_shared<LocalButton>(tr("Recalculate", "Przelicz"))};
    std::shared_ptr<LocalButton> undo_confirmed{std::make_shared<LocalButton>(tr("Undo confirmed", "Cofnij potwierdzone"))};
    std::shared_ptr<LocalButton> sync_selected{std::make_shared<LocalButton>(tr("Confirm sync", "Potwierdź trwałość"))};
    std::shared_ptr<LocalButton> clean_selected{std::make_shared<LocalButton>(tr("Clean staging", "Usuń tymczasowe"))};
    std::shared_ptr<LocalButton> keep_selected{std::make_shared<LocalButton>(tr("Keep both", "Zachowaj obie"))};
    std::shared_ptr<LocalButton> session_retry{std::make_shared<LocalButton>(tr("Retry session", "Ponów zapis sesji"))};
    FileOperations::Executor probe;
    TimerId balance_timer{};
    bool has_selection{}, balance_ready{}, restart_probe{};
    Message balance, resources;
    std::vector<std::pair<size_t, size_t>> documents;
    FileOperations::Request pending{};
    bool recheck{};
    std::shared_ptr<ListBox> rows{std::make_shared<ListBox>()};
    std::shared_ptr<LocalButton> done{std::make_shared<LocalButton>(tr("Close", "Zamknij"))};
    std::shared_ptr<LocalButton> retry{std::make_shared<LocalButton>(tr("Retry failed", "Ponów nieudane"))};
    std::shared_ptr<LocalButton> discard{std::make_shared<LocalButton>(tr("Forget undo", "Usuń z historii"))};
    std::shared_ptr<LocalInput> folder{std::make_shared<LocalInput>()};
    std::shared_ptr<LocalButton> redirect{std::make_shared<LocalButton>(tr("Change destination", "Zmień cel"))};
};

class PropertyPanel final : public Widget {
    const AccountCalendar &calendar;
public:
    explicit PropertyPanel(const AccountCalendar &active) : Widget("PropertyPanel"), calendar(active) {
        add_child(rows);
        add_child(previous);
        add_child(next);
        previous->on_click.connect([this] { if (first) { first -= page_size; refresh(); } });
        next->on_click.connect([this] { if (first + page_size < entries.size()) { first += page_size; refresh(); } });
        for (int i = 0; i < 9; ++i) {
            bits[i] = std::make_shared<LocalButton>("");
            bits[i]->on_click.connect([this, i] {
                edit.cycle(0400 >> i);
                update_apply();
            });
            add_child(bits[i]);
        }
        for (auto &button : {stop, apply, done, links}) add_child(button);
        apply->set_style(ButtonStyle::Primary);
        set_visible(false);
    }

    void update_apply() {
        for (int i = 0; i < 9; ++i) {
            mode_t bit = 0400 >> i;
            bool mixed = edit.mixed & bit & ~edit.mask;
            bits[i]->set_text(std::string(1, "rwx"[i % 3]) + (mixed ? tr(": mixed", ": różne") : edit.values & bit ? tr(": yes", ": tak") : tr(": no", ": nie")));
            bits[i]->set_style(edit.mask & bit ? ButtonStyle::Primary : ButtonStyle::Default);
        }
        apply->set_enabled(edit.eligible && !scanning && edit.mask);
    }

    void describe(const PropertyEntry &entry) {
        const auto &item = entry.item;
        const auto &st = item.metadata;
        auto mode = st.st_mode;
        lines.push_back(tr("Location: ", "Lokalizacja: ") + item.source.path);
        if (!entry.outcome.empty()) lines.push_back(entry.outcome);
        if (!entry.problem.empty()) lines.push_back(entry.problem);
        if (!mode) return;
        Message type = S_ISDIR(mode) ? tr("Folder", "Katalog") : S_ISREG(mode) ? tr("Regular file", "Plik zwykły") : S_ISLNK(mode) ? tr("Symbolic link", "Dowiązanie symboliczne") :
            S_ISCHR(mode) ? tr("Character device", "Urządzenie znakowe") : S_ISBLK(mode) ? tr("Block device", "Urządzenie blokowe") : S_ISFIFO(mode) ? tr("Pipe", "Potok") : tr("Socket", "Gniazdo");
        std::string owner = std::to_string(st.st_uid), group = std::to_string(st.st_gid);
        if (auto *pw = getpwuid(st.st_uid)) owner += " · " + std::string(pw->pw_name);
        if (auto *gr = getgrgid(st.st_gid)) group += " · " + std::string(gr->gr_name);
        char octal[16];
        snprintf(octal, sizeof(octal), "%04o", unsigned(mode & 07777));
        std::string rights = "---------";
        for (int i = 0; i < 9; ++i) {
            bool enabled = mode & (0400 >> i);
            if (enabled) rights[i] = "rwx"[i % 3];
            if (i % 3 == 2 && (mode & (04000 >> (i / 3))))
                rights[i] = i == 8 ? (enabled ? 't' : 'T') : (enabled ? 's' : 'S');
        }
        lines.push_back(tr("Type: ", "Typ: ") + type + tr(" · Links: ", " · Dowiązania: ") + std::to_string(st.st_nlink));
        if (S_ISLNK(mode)) lines.push_back(tr("Target: ", "Cel: ") + item.target);
        if (!S_ISDIR(mode)) lines.push_back(tr("Size: ", "Rozmiar: ") + std::to_string(st.st_size) + " B");
        lines.push_back(tr("Owner: ", "Właściciel: ") + owner + tr("   Group: ", "   Grupa: ") + group);
        lines.push_back(tr("Permissions: ", "Uprawnienia: ") + rights + " (" + octal + ")");
        property_dates(lines, entry, calendar);
    }

    void refresh(bool preserve = false) {
        lines.clear();
        if (!notice.empty()) lines.push_back(notice);
        if (!issue.empty()) lines.push_back(issue);
        if (entries.size() > 1) {
            lines.push_back(tr("Selected: ", "Zaznaczono: ") + std::to_string(entries.size()) + tr(" · editable: ", " · do edycji: ") + std::to_string(edit.eligible));
            if (edit.eligible) lines.push_back(tr("Only highlighted permissions will change, excluding folder contents. “Mixed” preserves existing values.", "Tylko wyróżnione prawa zostaną zmienione, bez zawartości katalogów. „Różne” zachowuje dotychczasowe wartości."));
        }
        // Bound account lookups, date formatting and row wrapping per UI event.
        size_t end = std::min(entries.size(), first + page_size);
        if (entries.size() > page_size)
            lines.push_back(tr("Entries ", "Wpisy ") + std::to_string(first + 1) + "–" + std::to_string(end));
        for (size_t i = first; i < end; ++i) describe(entries[i]);
        if (edit.eligible) lines.push_back(tr("r: read · w: write · x: execute or enter folder", "r: odczyt · w: zapis · x: wykonanie lub wejście do katalogu"));
        arrange(bounds());
        if (!preserve) rows->restore_selection(0);
        update();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        if (!is_visible()) return;
        int pad = ui_px(14), row = ThemeManager::instance().control_height();
        int w = std::min(width() - 2 * pad, ui_px(700));
        int h = std::min(height() - 2 * pad, ui_px(540));
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        int x = card.x + pad, y = card.bottom() - pad - row, inner = w - 2 * pad;
        previous->set_visible(entries.size() > page_size);
        next->set_visible(entries.size() > page_size);
        previous->set_enabled(first != 0);
        next->set_enabled(first + page_size < entries.size());
        previous->set_bounds({x + inner - ui_px(100), card.y + ui_px(4), ui_px(46), row});
        next->set_bounds({x + inner - ui_px(48), card.y + ui_px(4), ui_px(46), row});
        stop->set_visible(scanning);
        links->set_visible(!scanning && entries.size() == 1 && S_ISREG(entries[0].item.metadata.st_mode) &&
                           entries[0].item.metadata.st_nlink > 1 && entries[0].item.source.version.filesystem);
        links->set_bounds({x + ui_px(108), y, std::min(ui_px(196), inner - ui_px(250)), row});
        apply->set_visible(edit.eligible && !scanning);
        for (auto &bit : bits) {
            bit->set_visible(edit.eligible);
            bit->set_enabled(!scanning);
        }
        done->set_bounds({x, y, ui_px(100), row});
        update_apply();
        stop->set_bounds({x + ui_px(108), y, ui_px(134), row});
        apply->set_bounds({x + inner - ui_px(136), y, ui_px(136), row});
        y -= pad;
        if (edit.eligible) {
            int cell = (inner - ui_px(108)) / 3;
            y -= 3 * row;
            for (int i = 0; i < 9; ++i)
                bits[i]->set_bounds({x + ui_px(108) + i % 3 * cell, y + i / 3 * row, cell, row});
        }
        int top = card.y + ui_px(44) + (progress.empty() ? 0 : ui_px(26));
        rows->set_bounds({x, top, inner, std::max(1, y - top)});
        rows->set_entries(wrapped_rows(lines, inner - 2 * pad), true);
    }

    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
        painter.fill_rounded_rect(card, theme.corner_radius_card(), theme.surface());
        int x = card.x + ui_px(14), w = card.width - ui_px(28);
        painter.draw_text({x, card.y + ui_px(6), w, ui_px(36)}, tr("Properties", "Właściwości"), theme.title_font(), theme.text_primary());
        painter.draw_text({x, card.y + ui_px(40), w, ui_px(26)}, progress, theme.default_font(),
                          issue.empty() ? theme.text_primary() : theme.danger());
        const Message labels[] = {tr("Owner", "Właściciel"), tr("Group", "Grupa"), tr("Others", "Pozostali")};
        if (edit.eligible) for (int i = 0; i < 3; ++i) {
            auto rect = bits[i * 3]->bounds();
            painter.draw_text({x, rect.y, ui_px(106), rect.height}, labels[i], theme.default_font(), theme.text_primary());
        }
    }

    Rect card;
    static constexpr size_t page_size = 24;
    size_t first{};
    unsigned long generation{};
    FileOperations::Source directory;
    std::shared_ptr<LocalButton> previous{std::make_shared<LocalButton>("<")}, next{std::make_shared<LocalButton>(">")};
    std::vector<PropertyEntry> entries;
    std::shared_ptr<LocalButton> links{std::make_shared<LocalButton>(tr("Find links…", "Znajdź dowiązania…"))};
    PermissionEdit edit;
    bool scanning{};
    Message progress, issue, notice;
    std::vector<Message> lines;
    std::shared_ptr<ListBox> rows{std::make_shared<ListBox>()};
    std::shared_ptr<LocalButton> bits[9];
    std::shared_ptr<LocalButton> stop{std::make_shared<LocalButton>(tr("Cancel", "Anuluj"))};
    std::shared_ptr<LocalButton> apply{std::make_shared<LocalButton>(tr("Apply permissions", "Zastosuj prawa"))};
    std::shared_ptr<LocalButton> done{std::make_shared<LocalButton>(tr("Close", "Zamknij"))};
};

struct SzponterWindow::Navigation {
    std::optional<SavedSearches::Definition> saved_search;
    std::string target, search, input, select;
    Session::Location saved;
    std::unique_ptr<FileItem> reveal;
    std::map<std::string, file_version_t> launch_selection;
    std::optional<FilePicker::OpenFile> launch_manifest;
    std::unique_ptr<FileOperations::Request> tree;
    file_version_t identity{};
    bool opened{}, rescan{}, startup{};
    Route route{Route::Open};
    int index{-1}, candidate{-1};
    ~Navigation() { if (candidate >= 0) ::close(candidate); }
};

void FileList::on_mouse_down(MouseEvent &event) {
    pending_click = {};
    if (event.button() == MouseButton::Right && popup) {
        // Reuse ListBox hit testing for scrolled lists and grids. Intercept
        // both selection and activation so a right click never opens a file.
        context = true;
        MouseEvent probe(EventType::MouseDown, event.pos(), MouseButton::Left);
        ListBox::on_mouse_down(probe);
        popup(map_to_parent(event.pos()), !context);
        context = false;
        return;
    }
    press_ = event.pos();
    modifiers = event.modifiers();
    pointer = true;
    ListBox::on_mouse_down(event);
    pointer = false;
    modifiers = {};
}

void FileList::on_mouse_move(MouseEvent &event) {
    if (!pending_click || (std::abs(event.x() - press_.x) < ui_px(6) &&
                           std::abs(event.y() - press_.y) < ui_px(6))) return;
    auto click = std::exchange(pending_click, {});
    click(true);
}

void FileList::on_mouse_up(MouseEvent &event) {
    auto click = std::exchange(pending_click, {});
    if (click && event.button() == MouseButton::Left) click(false);
}

void FileList::on_key_down(KeyEvent &event) {
    pending_click = {};
    modifiers = event.modifiers();
    if (!modifiers.alt) ListBox::on_key_down(event);
    modifiers = {};
}

void SzponterWindow::select_row(int row, bool all, bool toggle) {
    if (visible_.empty()) return;
    if (all && row < 0) row = 0;
    if (row < 0 || static_cast<size_t>(row) >= visible_.size()) return;
    auto &item = files_[visible_[row]];
    auto mods = list_->modifiers;
    cursor_ = item.row_key();
    if (all || mods.shift) {
        int first = 0, last = static_cast<int>(visible_.size()) - 1;
        if (!all) {
            auto anchor = std::find_if(visible_.begin(), visible_.end(), [&](size_t i) { return files_[i].row_key() == anchor_; });
            first = anchor == visible_.end() ? row : static_cast<int>(anchor - visible_.begin());
            if (anchor == visible_.end()) anchor_ = cursor_;
            last = row;
            if (first > last) std::swap(first, last);
        } else anchor_ = cursor_;
        if (!mods.ctrl) {
            selected_.clear();
            first_selected_ = all ? files_[visible_.front()].row_key() : anchor_;
        }
        for (int i = first; i <= last; ++i) {
            auto &entry = files_[visible_[i]];
            selected_[entry.row_key()] = entry.version;
        }
    } else if (mods.ctrl) {
        if (list_->pointer || toggle) {
            anchor_ = cursor_;
            if (selected_.size() == 1) first_selected_ = selected_.begin()->first;
            if (!selected_.erase(cursor_)) selected_[cursor_] = item.version;
        }
    } else {
        first_selected_ = anchor_ = cursor_;
        selected_.clear();
        selected_[cursor_] = item.version;
    }
    error_.clear();
    update_filter({}, true);
    if (selection_changed && !recursive_ && !unavailable_) selection_changed();
}

struct SzponterWindow::OpenJob {
    using Registry = SzpontDesktop::XdgRegistry;
    using App = SzpontDesktop::XdgApp;
    using Format = App::PositionFormat;
    enum class Step { Resolve, Launch, Save } step{Step::Resolve};
    enum class Fallback { Ask, Edit, Skip } fallback{Fallback::Ask};
    size_t incompatible{};
    std::string search_text;
    bool exact{}, started{};
    unsigned long id{}, navigation{};
    file_version_t directory{};
    std::string cwd;
    std::vector<FileItem> items;
    using Document = SzpontDesktop::DocumentLaunch::File;
    std::optional<DocumentManifest::File> position_source;
    std::map<size_t, Document> targets;
    struct Handler {
        std::vector<App> apps;
        App app;
        int error{};
        size_t count{};
        bool remember{};
    };
    std::map<std::string, Handler> handlers;
    std::vector<std::string> types, prompts;
    Registry::Versions versions;
    Registry::Choices choices;
    std::vector<Message> failures;
    size_t opened{};
    pthread_t thread{};
    int event{-1};
    std::atomic<bool> cancelled{};
    bool choose{}, compare{};
    Registry::Result result;

    enum class State { Pending, Rejected, Cancelled, Delivered };
    struct Outcome {
        size_t original{}, item{}, line{}, column{}, nano{};
        std::shared_ptr<const FileItem> source;
        std::string application;
        Message reason;
        State state{State::Pending};
        bool marked{}, relocated{};
        std::shared_ptr<const Document> target{};
        std::string encoding{};

        void select(const App &app) {
            application = app.name;
            if (!app.id.empty() && app.id != app.name) application += " (" + app.id + ")";
        }

        void reject(Message why) {
            state = State::Rejected;
            reason = std::move(why);
        }
        Message label() const {
            Message text = marked ? "[x] #" : "[ ] #";
            text += std::to_string(source->record ? source->record : original + 1) + " " +
                    FileOperations::encode_path(source->full_path);
            if (line) text += ":" + std::to_string(line) + ":" + std::to_string(column);
            if (!encoding.empty()) text += " · " + encoding;
            if (!application.empty()) text += " · " + application;
            if (state == State::Cancelled) text += tr(" · Cancelled", " · Anulowano");
            if (!reason.empty()) text += " · " + reason;
            return text;
        }
    };
    // Batch entries are outcome indices, not file indices: several positions
    // from one search result can land on opposite sides of an exec split.
    std::vector<Outcome> outcomes;
    std::vector<size_t> active, report_rows;
    bool retrying{};
    Message stopped;

    void prepare() {
        for (size_t i = 0; i < items.size(); ++i) {
            const auto &item = items[i];
            active.push_back(outcomes.size());
            outcomes.push_back({i, i, item.match_line, item.match_column, item.nano_column,
                                std::make_shared<FileItem>(item), {}, {}});
            outcomes.back().encoding = item.match_encoding;
        }
    }
    bool verify_position(size_t i);

    static bool present(const FileItem &item) {
        if (item.version.filesystem) {
            file_version_t now{};
            if (szpont_lversion(item.full_path.c_str(), &now) || !same_version(item.version, now)) return false;
        } else if (!still_present(item)) return false;
        if (access(item.full_path.c_str(), R_OK)) return false;
        if (!item.is_symlink) return true;
        struct stat now{};
        return !stat(item.full_path.c_str(), &now) && now.st_dev == item.target_device && now.st_ino == item.target_inode;
    }

    void fail(size_t i, const Message &reason) {
        outcomes[active[i]].reject(reason);
        types[i].clear();
    }

    void resolve() {
        types.resize(items.size());
        if (position_source && !DocumentManifest::current(*position_source)) {
            stopped = tr("Document list changed. Import it again.", "Lista dokumentów zmieniła się. Importuj ponownie.");
            return;
        }
        for (size_t i = 0; i < items.size() && !cancelled; ++i) {
            const auto &item = items[i];
            if (item.match_line && !item.version.filesystem) {
                fail(i, tr("Selection changed. Repeat the search.", "Zaznaczenie zmieniło się. Powtórz wyszukiwanie."));
                continue;
            }
            if (!present(item) || !directory_matches(DocumentManifest::folder(item.full_path), item.parent)) {
                fail(i, tr("File or folder changed or unavailable", "Plik lub katalog zmieniony albo niedostępny")); continue;
            }
            if (retrying && item.match_line && outcomes[active[i]].relocated && !verify_position(i)) {
                fail(i, tr("Cannot verify the requested text position", "Nie można sprawdzić pozycji w tekście")); continue;
            }
            // Desktop entries are launchable only by explicit single activation.
            if (!item.match_line && !retrying && !choose && items.size() == 1 && item.type == FileType::DesktopApp) {
                types[i] = "desktop";
                handlers[types[i]].app = Registry::load_entry(item.full_path);
                continue;
            }
            // A link's lversion describes the link, not the bytes probed.
            // Freeze its resolved target before MIME detection and the chooser.
            if (item.is_symlink) {
                char path[PATH_MAX];
                if (realpath(item.full_path.c_str(), path)) {
                    Document target{path};
                    auto slash = target.path.rfind('/');
                    struct stat st{};
                    if (directory_version(target.path.substr(0, slash ? slash : 1), target.parent) &&
                        !szpont_lversion(path, &target.version) && !lstat(path, &st) &&
                        st.st_dev == item.target_device && st.st_ino == item.target_inode &&
                        same_version(item.target_version, target.version))
                        targets.emplace(i, std::move(target));
                }
                if (!targets.count(i)) { fail(i, tr("Cannot verify link target", "Nie można sprawdzić celu dowiązania")); continue; }
                auto &expected = outcomes[active[i]].target;
                const auto &target = targets.at(i);
                if (expected && (expected->path != target.path || !same_object(expected->parent, target.parent) ||
                                 !same_version(expected->version, target.version))) {
                    fail(i, tr("Link target or folder changed", "Cel dowiązania lub katalog zmienił się")); continue;
                }
                if (!expected) expected = std::make_shared<Document>(target);
            }
            auto mime = item.match_line && !item.match_encoding.empty() ? position_mime(item) : document_mime(item);
            if (mime.empty() || (item.match_line && !text_mime(mime))) {
                fail(i, tr("Unsupported document", "Nieobsługiwany dokument"));
                continue;
            }
            auto &handler = handlers[mime];
            if (++handler.count == 1) {
                handler.apps = Registry::scan_applications(mime, versions[mime], handler.error);
                if (!handler.error && !handler.apps.empty()) {
                    handler.app = handler.apps.front();
                    if (choose) prompts.push_back(mime);
                }
            }
            if (handler.error) fail(i, tr("Cannot read application associations: ", "Nie można odczytać skojarzeń aplikacji: ") + error_text(handler.error));
            else if (handler.apps.empty()) fail(i, tr("No available application for ", "Brak dostępnej aplikacji dla ") + mime);
            else {
                types[i] = mime;
                outcomes[active[i]].select(handler.app);
            }
        }
    }

    void launch_comparison() {
        std::vector<Document> pair;
        bool images = false;
        for (const auto &item : items) {
            if (cancelled) return;
            auto reject = [&](const Message &reason) { failures.push_back(item.full_path + ": " + reason); };
            if (access(item.full_path.c_str(), R_OK)) return reject(error_text(errno));
            if (item.broken_symlink || !S_ISREG(item.mode)) return reject(tr("Expected a readable regular file.", "Wymagany czytelny plik zwykły."));
            file_version_t parent{};
            auto folder = DocumentManifest::folder(item.full_path);
            if (!item.version.filesystem || !present(item) || !directory_version(folder, parent) ||
                !(item.match_line ? same_version(item.parent, parent) : same_object(item.parent, parent)))
                return reject(tr("File or folder changed. Refresh and select again.", "Plik lub katalog zmieniony. Odśwież i zaznacz ponownie."));
            Document doc{item.full_path, item.version, item.parent};
            if (item.is_symlink) {
                char path[PATH_MAX];
                if (!realpath(item.full_path.c_str(), path) || !item.target_version.filesystem ||
                    !directory_version(DocumentManifest::folder(path), doc.parent))
                    return reject(tr("Cannot verify link target. Refresh and select again.", "Nie można sprawdzić celu dowiązania. Odśwież i zaznacz ponownie."));
                doc.path = path;
                doc.version = item.target_version;
            }
            if (!pair.empty() && same_object(pair.front().version, doc.version))
                return reject(tr("Both selections refer to the same file. Select two different files.", "Oba wskazania dotyczą tego samego pliku. Wybierz dwa różne pliki."));
            int error = 0;
            auto mime = Registry::document_type(item.name, doc.path, error);
            if (error) return reject(error == EAGAIN ? tr("File changed while checking its type. Select again.", "Plik zmienił się podczas sprawdzania typu. Zaznacz ponownie.") : error_text(error));
            const bool image = mime == "image/png" || mime == "image/jpeg" || mime == "image/bmp";
            if (!image && (item.type == FileType::Executable || !text_mime(mime)))
                return reject(tr("Expected text or a PNG, JPEG or BMP image.", "Wymagany tekst lub obraz PNG, JPEG albo BMP."));
            if (!pair.empty() && images != image) return reject(tr("Cannot compare text with an image.", "Nie można porównać tekstu z obrazem."));
            images = image;
            pair.push_back(std::move(doc));
        }
        for (size_t i = 0; i < pair.size(); ++i) {
            if (!current(i, pair[i], true)) {
                failures.push_back(items[i].full_path + tr(": File or folder changed or unavailable. Select again.", ": Plik lub katalog zmieniony albo niedostępny. Zaznacz ponownie."));
                return;
            }
        }
        std::vector<std::string> args{images ? "/usr/bin/szpontview" : "/usr/bin/szpontedit",
                                      "--compare", "--", pair[0].path, pair[1].path};
        if (cancelled) return;
        if (position_source && !DocumentManifest::current(*position_source)) failures.push_back(tr("Position list changed. Import it again.", "Lista pozycji zmieniła się. Importuj ponownie."));
        else if (!directory_matches(cwd, directory)) failures.push_back(tr("Folder replaced. Select again.", "Katalog podmieniony. Wybierz ponownie."));
        else if (!SzpontDesktop::DocumentLaunch::attach(args, pair) || App::launch_command(std::move(args), cwd) < 0)
            failures.push_back(Message(images ? tr("Cannot start SzpontView: ", "Nie można uruchomić SzpontView: ") : tr("Cannot start SzpontEdit: ", "Nie można uruchomić SzpontEdit: ")) + error_text(errno));
        else opened = 2;
    }

    bool current(size_t i, const Document &doc, bool guarded) const {
        const auto &item = items[i];
        if (!present(item) || !directory_matches(DocumentManifest::folder(item.full_path), item.parent)) return false;
        if (item.is_symlink && !compare) {
            auto target = targets.find(i);
            char path[PATH_MAX];
            if (target == targets.end() || !realpath(item.full_path.c_str(), path) || target->second.path != path ||
                !DocumentManifest::current({path, target->second.version, target->second.parent})) return false;
        }
        if (!guarded && !item.match_line) return true;
        if (item.is_symlink) {
            char path[PATH_MAX];
            if (!realpath(item.full_path.c_str(), path) || doc.path != path) return false;
        }
        file_version_t parent{}, now{};
        return doc.parent.filesystem && directory_version(DocumentManifest::folder(doc.path), parent) &&
               same_object(doc.parent, parent) &&
               !szpont_lversion(doc.path.c_str(), &now) && same_version(doc.version, now);
    }

    bool send(const App &app, bool desktop, bool stream, const std::string &terminal,
              std::vector<Document> documents, std::vector<size_t> batch) {
        if (cancelled) return false;
        if (started) usleep(100000);
        const bool guarded = !desktop && app.document_receiver() != App::Receiver::External;
        size_t kept = 0;
        bool valid = false;
        for (size_t n = 0; n < batch.size(); ++n) {
            if (cancelled) return false;
            // Consecutive hits expanded from one search result share a snapshot.
            auto i = outcomes[batch[n]].item;
            if (!n || outcomes[batch[n - 1]].item != i) valid = current(i, documents[n], guarded);
            if (!valid) {
                outcomes[batch[n]].reject(tr("File or folder changed or unavailable", "Plik lub katalog zmieniony albo niedostępny"));
                continue;
            }
            if (kept != n) documents[kept] = std::move(documents[n]);
            batch[kept++] = batch[n];
        }
        if (!kept) return true;
        documents.resize(kept);
        batch.resize(kept);
        if (position_source && !DocumentManifest::current(*position_source)) {
            stopped = tr("Document list changed. Import it again.", "Lista dokumentów zmieniła się. Importuj ponownie.");
            return false;
        }
        if (!directory_matches(cwd, directory)) {
            stopped = tr("Folder replaced. Select again.", "Katalog podmieniony. Wybierz ponownie.");
            return false;
        }
        if (cancelled) return false;
        started = true;
        // Detached launches let XdgApp replace stdin with a sealed positions0 stream.
        auto mode = stream ? App::LaunchMode::Detached : App::LaunchMode::Inherit;
        pid_t pid = desktop ? app.launch(terminal, {}, cwd) : app.launch_documents(documents, terminal, cwd, mode);
        int error = errno;
        if (pid < 0 && (error == E2BIG || error == ECANCELED) && kept > 1) {
            // A rejected exec delivered nothing. Retry each half so a stale
            // document cannot suppress the still-current hits in that batch.
            size_t mid = kept / 2;
            return send(app, desktop, stream, terminal, {documents.begin(), documents.begin() + mid},
                        {batch.begin(), batch.begin() + mid}) &&
                   send(app, desktop, stream, terminal, {documents.begin() + mid, documents.end()},
                        {batch.begin() + mid, batch.end()});
        }
        for (size_t n = 0; n < kept; ++n) {
            auto &row = outcomes[batch[n]];
            auto i = row.item;
            if (pid < 0) {
                row.reject(error == ECANCELED ? tr("Document or folder changed. Select again.", "Dokument lub katalog zmieniony. Wybierz ponownie.") : error_text(error));
                continue;
            }
            row.state = State::Delivered;
            ++opened;
            const auto &handler = handlers.at(types[i]);
            if (handler.remember && handler.app.id == app.id) choices[types[i]] = app.id;
        }
        return true;
    }

    bool append_matches(size_t i, Document doc, const std::function<bool(const Document &, size_t)> &append);

    void launch() {
        // Re-resolve the chosen ID, but retain the association version displayed
        // by the chooser for the later compare-and-publish operation.
        if (choose) for (auto &[mime, handler] : handlers) {
            if (cancelled) return;
            if (handler.app.exec.empty()) continue;
            int err = 0;
            auto installed = Registry::default_application(mime, {handler.app}, &err);
            if (err || installed.desktop_file != handler.app.desktop_file) installed = {};
            handler.app = std::move(installed);
        }
        // Preserve visible order within a handler, even across different MIME types.
        using Key = std::tuple<std::string, std::string, std::string, std::string, bool, bool>;
        struct Group {
            const App *app{};
            std::vector<size_t> indices;
        };
        std::map<Key, size_t> group_index;
        std::vector<Group> groups;
        std::map<std::string, App> editors;
        for (size_t i = 0; i < types.size(); ++i) {
            if (cancelled) return;
            if (types[i].empty()) continue;
            const auto &handler = handlers.at(types[i]);
            const App *app = &handler.app;
            auto &row = outcomes[active[i]];
            if (app->exec.empty()) { fail(i, tr("Application unavailable", "Aplikacja niedostępna")); continue; }
            row.select(*app);
            if (items[i].match_line && app->position_format() == Format::Unsupported) {
                fail(i, tr("Choose an application supporting document positions.", "Wybierz aplikację obsługującą pozycje w dokumencie."));
                continue;
            }
            if (items[i].match_line && !items[i].nano_column && app->position_format() == Format::Nano) {
                if (fallback == Fallback::Ask) { ++incompatible; continue; }
                if (fallback == Fallback::Skip) {
                    fail(i, tr("Skipped: nano positions require UTF-8", "Pominięto: pozycje nano wymagają UTF-8"));
                    row.state = State::Cancelled;
                    continue;
                }
                auto [it, inserted] = editors.try_emplace(types[i]);
                if (inserted) {
                    auto editor = std::find_if(handler.apps.begin(), handler.apps.end(), [](const App &candidate) {
                        return candidate.position_format() == Format::SzpontEdit;
                    });
                    if (editor != handler.apps.end()) {
                        int error = 0;
                        auto installed = Registry::default_application(types[i], {*editor}, &error);
                        if (!error && installed.desktop_file == editor->desktop_file &&
                            installed.position_format() == Format::SzpontEdit) it->second = std::move(installed);
                    }
                }
                app = &it->second;
                row.application = "SzpontEdit";
                if (app->exec.empty()) { fail(i, tr("SzpontEdit unavailable for this document", "SzpontEdit niedostępny dla tego dokumentu")); continue; }
                row.select(*app);
            }
            Key key{app->desktop_file, app->exec, app->path, app->try_exec, app->terminal, items[i].match_line != 0};
            auto [entry, fresh] = group_index.try_emplace(key, groups.size());
            if (retrying && !fresh && entry->second + 1 != groups.size()) {
                entry->second = groups.size();
                fresh = true;
            }
            if (fresh) groups.emplace_back();
            auto &group = groups[entry->second];
            group.app = app;
            group.indices.push_back(i);
        }
        // Ask before starting any group so resuming cannot launch a document twice.
        if (incompatible) return;
        for (const auto &group : groups) {
            const auto &indices = group.indices;
            const auto &app = *group.app;
            const bool desktop = types[indices.front()] == "desktop";
            const auto receiver = desktop ? App::Receiver::External : app.document_receiver();
            const auto format = desktop ? Format::Unsupported : app.position_format();
            const bool matches = items[indices.front()].match_line != 0;
            const bool stream = matches && format == Format::SzpontEdit;
            size_t limit = desktop ? 1 : app.document_batch_size();
            if (!limit) {
                for (auto i : indices) fail(i, tr("Invalid Exec for ", "Błędne Exec dla ") + app.name);
                continue;
            }
            auto terminal = app.terminal ? SzpontDesktop::DesktopConfig::load().terminal : std::string{};
            if (matches && !stream) limit = 1;
            std::vector<Document> documents;
            std::vector<size_t> batch;
            SzpontDesktop::OpenPositionBatch positions;
            std::map<std::tuple<unsigned long, unsigned long, unsigned long>, std::string> interpretations;
            auto flush = [&] {
                if (batch.empty()) return true;
                if (!send(app, desktop, stream, terminal, std::move(documents), std::move(batch))) return false;
                documents.clear();
                batch.clear();
                positions = {};
                interpretations.clear();
                return true;
            };
            for (auto i : indices) {
                if (cancelled) return;
                const auto &item = items[i];
                Document doc{item.full_path, item.version, item.parent};
                if (item.is_symlink && (receiver != App::Receiver::External || matches)) {
                    auto target = targets.find(i);
                    if (target == targets.end()) { fail(i, tr("Link target changed or unavailable", "Cel dowiązania zmieniony lub niedostępny")); continue; }
                    doc = target->second;
                }
                if (matches && format != Format::Unsupported) {
                    doc.line = item.match_line;
                    doc.column = format == Format::Nano ? item.nano_column : item.match_column;
                }
                if (stream) {
                    doc.encoding = item.match_encoding;
                    if (!append_matches(i, std::move(doc), [&](const Document &point, size_t slot) {
                        // One editor tab cannot interpret the same inode in two code pages.
                        const auto &v = point.version;
                        auto key = std::make_tuple(v.filesystem, v.inode, v.generation);
                        auto prior = interpretations.find(key);
                        if (prior != interpretations.end() && prior->second != point.encoding && !flush()) return false;
                        auto add = [&] { return positions.add(point.path, point.version, point.line, point.column, point.encoding); };
                        if (!add()) {
                            if (errno == E2BIG && !batch.empty() && !flush()) return false;
                            if (!add()) {
                                outcomes[slot].reject(tr("Invalid document position", "Błędna pozycja w dokumencie"));
                                return true;
                            }
                        }
                        interpretations.emplace(key, point.encoding);
                        documents.push_back(point);
                        batch.push_back(slot);
                        return true;
                    })) return;
                } else {
                    documents.push_back(std::move(doc));
                    batch.push_back(active[i]);
                    if (batch.size() == limit && !flush()) return;
                }
            }
            if (!flush()) return;
        }
    }

    void work() {
        // An accepted preference write survives navigation; only its UI result expires.
        if (step == Step::Save) result = Registry::update_defaults(choices, versions);
        else if (step == Step::Resolve) resolve();
        else {
            incompatible = 0;
            if (!compare && position_source && !DocumentManifest::current(*position_source))
                stopped = tr("Document list changed. Import it again.", "Lista dokumentów zmieniła się. Importuj ponownie.");
            else if (compare) launch_comparison();
            else launch();
        }
    }

    static void *run(void *data) {
        auto &job = *static_cast<OpenJob *>(data);
        job.work();
        while (eventfd_write(job.event, 1) < 0 && errno == EINTR) {}
        return nullptr;
    }
};

struct SzponterWindow::Repair {
    enum Stage { Survey, Map, Apply } stage{Survey};
    struct Row {
        Session::Directory old, target;
        size_t window{}, index{};
        bool available{}, bookmark{}, tree{}, enabled{}, checked{};
        Message label, status;
    };
    std::vector<Row> rows;
    std::string preferred, root;
    Session::Directory destination;
    Session::Publication revision;
    Session::Profile profile;
    file_version_t marks_version{};
    bool saved_session{};
    void survey(const DirectoryBookmarks::Bookmarks &marks);
    void map();
    void execute(BookmarkEdit &job);
    void transfer(BookmarkEdit &job);
};

struct SzponterWindow::BookmarkEdit : DirectoryBookmarks::Job {
    std::shared_ptr<Repair> repair;
    Message notice;
    pthread_t thread{};
    std::atomic<bool> done{};

    static void *run(void *arg) {
        auto &edit = *static_cast<BookmarkEdit *>(arg);
        try {
            if (edit.repair) edit.repair->execute(edit);
            else { edit.execute(); edit.notice = std::move(edit.error); }
        }
        catch (const std::bad_alloc &) { edit.loaded = false; edit.notice = tr("Out of memory", "Brak pamięci"); }
        edit.done = true;
        return nullptr;
    }
};

// Separate from file-operation dialogs: monitor refreshes can dismiss those.
class SavedSearchPanel final : public Widget {
    using Job = SavedSearches::Job;
    using Definition = SavedSearches::Definition;
    using Btn = std::shared_ptr<LocalButton>;
    Btn create = std::make_shared<LocalButton>(tr("New from here", "Nowe tutaj")), save = std::make_shared<LocalButton>(tr("Save", "Zapisz")),
        remove = std::make_shared<LocalButton>(tr("Delete…", "Usuń…")), bind = std::make_shared<LocalButton>(tr("Use this folder…", "Użyj tego katalogu…")),
        contents = std::make_shared<LocalButton>(tr("Document text", "Tekst dokumentu")), exact = std::make_shared<LocalButton>(tr("Match case", "Uwzględnij wielkość liter")),
        hidden = std::make_shared<LocalButton>(tr("Include hidden", "Uwzględnij ukryte"));
    std::shared_ptr<LocalInput> name = std::make_shared<LocalInput>(), query = std::make_shared<LocalInput>();
    std::shared_ptr<LocalInput> minimum = std::make_shared<LocalInput>(), maximum = std::make_shared<LocalInput>(),
        date_value = std::make_shared<LocalInput>();
    Btn modified = std::make_shared<LocalButton>();
    enum DateMode { Any, Today, Yesterday, Recent, Range } date_mode{Any};
    SavedSearches::Catalog catalog;
    Definition here, draft;
    std::string original;
    Message message;
    Rect card, note, location;
    Job::Action confirmation{Job::Load};
    std::unique_ptr<Job> job;
    TimerId timer{};
    bool ready{};

    void controls() {
        bool edit = ready && !job;
        bool selected = edit && !original.empty();
        for (auto &b : {save, create, contents, exact, hidden, modified, run}) b->set_enabled(edit);
        for (auto &b : {remove, bind}) b->set_enabled(selected);
        minimum->set_enabled(edit);
        maximum->set_enabled(edit);
        date_value->set_enabled(edit && date_mode >= Recent);
        modified->set_text(date_mode == Any ? tr("Modified: any", "Zmiana: dowolna") :
            date_mode == Today ? tr("Modified: today", "Zmiana: dzisiaj") :
            date_mode == Yesterday ? tr("Modified: yesterday", "Zmiana: wczoraj") :
            date_mode == Recent ? tr("Last N days", "Ostatnie N dni") : tr("Date range", "Zakres dat"));
        modified->set_style(date_mode == Any ? ButtonStyle::Default : ButtonStyle::Primary);
        date_value->set_placeholder(date_mode == Range ? tr("YYYY-MM-DD..YYYY-MM-DD", "RRRR-MM-DD..RRRR-MM-DD") :
            date_mode == Recent ? tr("Days including today", "Liczba dni z dzisiejszym") : tr("Click Modified to change", "Kliknij Zmiana, aby zmienić"));
        rows->set_enabled(edit);
        name->set_enabled(edit);
        query->set_enabled(edit);
        close->set_enabled(!job);
        contents->set_text(draft.contents ? tr("Document text", "Tekst dokumentu") : tr("File names", "Nazwy plików"));
        exact->set_style(draft.exact ? ButtonStyle::Primary : ButtonStyle::Default);
        hidden->set_style(draft.hidden ? ButtonStyle::Primary : ButtonStyle::Default);
        bind->set_text(confirmation == Job::Rebind ? tr("Confirm folder", "Potwierdź katalog") : tr("Use this folder…", "Użyj tego katalogu…"));
        remove->set_text(confirmation == Job::Remove ? tr("Confirm delete", "Potwierdź usunięcie") : tr("Delete…", "Usuń…"));
        update();
    }

    void reset_confirmation() {
        confirmation = Job::Load;
        message.clear();
        controls();
    }

    void select(int index) {
        if (job || !ready) return;
        original.clear();
        draft = here;
        if (size_t(index) < catalog.size()) {
            auto it = std::next(catalog.begin(), index);
            original = it->first;
            draft = it->second;
        }
        rows->set_selected(index, false);
        name->set_text(original);
        query->set_text(draft.query);
        minimum->set_text(draft.filters.minimum);
        maximum->set_text(draft.filters.maximum);
        auto &date = draft.filters.modified;
        date_mode = date.empty() ? Any : date == "today" ? Today : date == "yesterday" ? Yesterday :
                    date.find("..") != date.npos ? Range : Recent;
        date_value->set_text(date_mode >= Recent ? date : "");
        reset_confirmation();
    }

    bool read_fields(Definition &value) {
        value = draft;
        value.query = trim(query->text());
        auto &f = value.filters;
        f.minimum = trim(minimum->text());
        f.maximum = trim(maximum->text());
        f.modified = date_mode == Any ? "" : date_mode == Today ? "today" : date_mode == Yesterday ? "yesterday" : trim(date_value->text());
        uint64_t days;
        if (!f.valid() || (date_mode == Recent && !SearchFilters::number(f.modified, days)) ||
            (date_mode == Range && f.modified.size() != 22)) {
            notify(tr("Check byte limits, positive day count or inclusive date range.",
                      "Sprawdź granice w bajtach, dodatnią liczbę dni lub zakres dat włącznie."));
            return false;
        }
        return true;
    }

    void complete() {
        if (!job->done) return;
        Application::instance()->cancel_timer(timer);
        timer = 0;
        auto finished = std::move(job);
        pthread_join(finished->thread, nullptr);
        if (finished->loaded) {
            ready = true;
            catalog = std::move(finished->entries);
            std::vector<LocalRow> list;
            int selected = -1;
            for (const auto &[key, d] : catalog) {
                if (key == finished->name) selected = int(list.size());
                list.push_back({key, (d.contents ? tr("Text: ", "Tekst: ") : tr("File: ", "Plik: ")) + d.query + " · " +
                                     FileOperations::encode_path(d.base.path), ":folder"});
            }
            rows->set_entries(std::move(list));
            if (selected < 0 && !catalog.empty() && here.query.empty()) selected = 0;
            select(selected);
        }
        message = finished->message;
        controls();
        if (original.empty()) name->set_focus(); else rows->set_focus();
    }

    void submit(Job::Action action) {
        if (job || (action != Job::Load && !ready)) return;
        auto next = std::make_unique<Job>();
        next->action = action;
        next->original = original;
        if (!original.empty()) next->expected = catalog.at(original);
        if (action == Job::Save || action == Job::Rebind) {
            next->name = trim(name->text());
            if (!read_fields(next->proposed)) return;
            if (action == Job::Rebind) next->proposed.base = here.base;
            if (!SavedSearches::valid_text(next->name, 128) ||
                !SavedSearches::valid_text(next->proposed.query, SavedSearches::max_query))
                return notify(tr("Enter a name (128 bytes max) and query (1024 bytes max).", "Podaj nazwę (do 128 bajtów) i zapytanie (do 1024 bajtów)."));
            if (!SavedSearches::valid_base(next->proposed.base.path) || !Session::usable(next->proposed.base.identity))
                return notify(tr("Open an available folder outside Trash first.", "Otwórz najpierw dostępny katalog poza koszem."));
        }
        if ((action == Job::Remove || action == Job::Rebind) && confirmation != action) {
            confirmation = action;
            message = action == Job::Remove ? tr("Delete the selected saved search?", "Usunąć wybrane zapisane wyszukiwanie?") :
                tr("Save edits and bind to: ", "Zapisać zmiany i powiązać z: ") + FileOperations::encode_path(here.base.path);
            controls();
            return;
        }
        confirmation = Job::Load;
        if (pthread_create(&next->thread, nullptr, Job::run, next.get())) return notify(tr("Cannot start search profile worker.", "Nie można uruchomić obsługi profilu wyszukiwania."));
        job = std::move(next);
        message = action == Job::Load ? tr("Loading…", "Wczytywanie…") : tr("Saving…", "Zapisywanie…");
        controls();
        timer = Application::instance()->set_interval(50, [this] { complete(); });
    }

public:
    Btn run = std::make_shared<LocalButton>(tr("Run search", "Szukaj")), close = std::make_shared<LocalButton>(tr("Close", "Zamknij"));
    std::shared_ptr<LocalList> rows = std::make_shared<LocalList>();
    SavedSearchPanel() : Widget("SavedSearchPanel") {
        add_child(rows); add_child(name); add_child(query);
        add_child(minimum); add_child(maximum); add_child(modified); add_child(date_value);
        minimum->set_placeholder(tr("Min size (bytes)", "Min. rozmiar (bajty)"));
        maximum->set_placeholder(tr("Max size (bytes)", "Maks. rozmiar (bajty)"));
        modified->on_click.connect([this] {
            date_mode = date_mode == Range ? Any : DateMode(date_mode + 1);
            date_value->set_text(date_mode == Recent ? "7" : "");
            reset_confirmation();
            if (date_mode >= Recent) date_value->set_focus();
        });
        for (auto &b : {create, save, remove, bind, contents, exact, hidden, run, close}) add_child(b);
        name->set_placeholder(tr("Search name", "Nazwa wyszukiwania"));
        query->set_placeholder(tr("Search query", "Zapytanie"));
        rows->on_selected.connect([this](int i) { select(i); });
        create->on_click.connect([this] { select(-1); name->set_focus(); });
        save->on_click.connect([this] { submit(Job::Save); });
        remove->on_click.connect([this] { submit(Job::Remove); });
        bind->on_click.connect([this] { submit(Job::Rebind); });
        contents->on_click.connect([this] { draft.contents = !draft.contents; reset_confirmation(); });
        exact->on_click.connect([this] { draft.exact = !draft.exact; reset_confirmation(); });
        hidden->on_click.connect([this] { draft.hidden = !draft.hidden; reset_confirmation(); });
        for (auto &field : {name, query, minimum, maximum, date_value}) field->on_text_changed.connect([this](const auto &) { reset_confirmation(); });
        set_visible(false);
    }
    ~SavedSearchPanel() override {
        if (timer) Application::instance()->cancel_timer(timer);
        if (job) pthread_join(job->thread, nullptr);
    }
    bool busy() const { return !!job; }
    std::optional<Definition> selected() {
        Definition value;
        if (job || !ready || !read_fields(value)) return {};
        if (!SavedSearches::valid_text(value.query, SavedSearches::max_query) ||
            !SavedSearches::valid_base(value.base.path) || !Session::usable(value.base.identity)) {
            notify(tr("Enter a query and choose an available folder.", "Podaj zapytanie i wybierz dostępny katalog."));
            return {};
        }
        return value;
    }
    void notify(Message text) { message = std::move(text); update(); }
    void open(Definition current) {
        here = std::move(current);
        ready = false;
        original.clear();
        catalog.clear();
        rows->set_entries({});
        for (auto &field : {name, query, minimum, maximum, date_value}) field->set_text({});
        date_mode = Any;
        draft = here;
        set_visible(true);
        controls();
        submit(Job::Load);
    }
    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int pad = ui_px(8), w = std::min(width() - 2 * pad, ui_px(760)), h = std::min(height(), ui_px(580));
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        int row = ThemeManager::instance().control_height(), x = card.x + pad, y = card.bottom();
        auto group = [&](std::initializer_list<Btn> buttons) {
            y -= row + pad;
            int step = (w - pad) / int(buttons.size()), left = x;
            for (auto &b : buttons) { b->set_bounds({left, y, step - pad, row}); left += step; }
        };
        group({run, bind, remove, close});
        group({contents, exact, hidden});
        y -= row + pad;
        modified->set_bounds({x, y, w / 2 - pad, row});
        date_value->set_bounds({x + w / 2, y, w / 2 - 2 * pad, row});
        y -= row + pad;
        minimum->set_bounds({x, y, w / 2 - pad, row});
        maximum->set_bounds({x + w / 2, y, w / 2 - 2 * pad, row});
        y -= row + pad;
        query->set_bounds({x, y, w - 2 * pad, row});
        y -= row + pad;
        name->set_bounds({x, y, w / 2 - pad, row});
        create->set_bounds({x + w / 2, y, w / 4 - pad, row});
        save->set_bounds({x + 3 * w / 4, y, w / 4 - 2 * pad, row});
        y -= row;
        note = {x, y, w - 2 * pad, row};
        y -= row;
        location = {x, y, w - 2 * pad, row};
        rows->set_bounds({x, card.y + row + pad, w - 2 * pad, std::max(1, y - card.y - row - pad)});
    }
    void on_paint(Painter &p) override {
        auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
        p.fill_rounded_rect(card, theme.corner_radius_card(), theme.surface());
        p.push_clip(card);
        p.draw_text({location.x, card.y, location.width, location.height}, tr("Saved searches", "Zapisane wyszukiwania"), theme.title_font(), theme.text_primary());
        p.draw_text(location, (original.empty() ? tr("New · ", "Nowe · ") : tr("Base · ", "Baza · ")) + FileOperations::encode_path(draft.base.path),
                    theme.caption_font(), theme.text_primary());
        p.draw_text(note, message.empty() ? tr("To change the base, open the new folder first, then choose Use this folder.", "Aby zmienić bazę, otwórz nowy katalog i wybierz Użyj tego katalogu.") : message,
                    theme.caption_font(), theme.text_secondary());
        p.pop_clip();
    }
};

class OccurrencePanel final : public Widget {
public:
    FileItem item;
    MarkedOccurrences marked;
    size_t number{};
    Rect card;
    Message caption;
    std::shared_ptr<LocalList> rows = std::make_shared<LocalList>();
    std::shared_ptr<LocalButton> prev = std::make_shared<LocalButton>(tr("Prev page", "Poprz. strona")), next = std::make_shared<LocalButton>(tr("Next page", "Nast. strona")),
        open = std::make_shared<LocalButton>(tr("Open", "Otwórz")), choose = std::make_shared<LocalButton>(tr("Open with…", "Otwórz za pomocą…")),
        mark = std::make_shared<LocalButton>(tr("Mark", "Zaznacz")), save = std::make_shared<LocalButton>(tr("Export hit…", "Eksportuj trafienie…")),
        close = std::make_shared<LocalButton>(tr("Close", "Zamknij"));

    OccurrencePanel() : Widget("Occurrences") {
        add_child(rows);
        for (auto &b : {prev, next, open, choose, mark, save, close}) add_child(b);
        mark->on_click.connect([this] { toggle_mark(); });
        set_visible(false);
    }

    void display(FileItem document, size_t page, bool back);
    void toggle_mark();
    void refresh_rows(int selected);

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int w = std::min(width() - ui_px(12), ui_px(800)), h = std::min(height(), ui_px(600));
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        int pad = ui_px(8), x = card.x + pad, row = ThemeManager::instance().control_height();
        int step = (w - pad) / 7, y = card.bottom() - row - pad;
        rows->set_bounds({x, card.y + 2 * row, w - 2 * pad, std::max(1, h - 3 * row - 2 * pad)});
        for (auto &b : {prev, next, open, choose, mark, save, close}) {
            b->set_bounds({x, y, step - pad, row});
            x += step;
        }
    }

    void on_paint(Painter &p) override {
        auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
        p.fill_rounded_rect(card, theme.corner_radius_card(), theme.surface());
        int row = ThemeManager::instance().control_height();
        Rect title{card.x + ui_px(8), card.y, card.width - ui_px(16), row};
        p.push_clip(card);
        p.draw_text(title, FileOperations::encode_path(item.full_path), theme.title_font(), theme.text_primary());
        title.y += row;
        p.draw_text(title, caption, theme.caption_font(), theme.text_secondary());
        p.pop_clip();
    }
};

class UnavailableLocations final : public Widget {
public:
    UnavailableLocations() : Widget("UnavailableLocations") {
        add_child(rows);
        for (auto &button : {retry, replace, forget, done}) add_child(button);
        set_visible(false);
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int w = std::min(width() - ui_px(16), ui_px(680)), h = std::min(height(), ui_px(400));
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        int pad = ui_px(12), x = card.x + pad, row = ThemeManager::instance().control_height();
        int step = (w - pad) / 4, y = card.bottom() - row - pad;
        rows->set_bounds({x, card.y + ui_px(48), w - 2 * pad, h - ui_px(48) - row - 2 * pad});
        for (auto &button : {retry, replace, forget, done}) {
            button->set_bounds({x, y, step - pad, row});
            x += step;
        }
    }

    void on_paint(Painter &p) override {
        auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
        p.fill_rounded_rect(card, theme.corner_radius_card(), theme.surface());
        p.draw_text({card.x + ui_px(12), card.y + ui_px(8), card.width - ui_px(24), ui_px(32)},
                    title, theme.title_font(), theme.text_primary());
    }

    Rect card;
    Message title;
    std::vector<size_t> indices;
    std::shared_ptr<LocalList> rows{std::make_shared<LocalList>()};
    std::shared_ptr<LocalButton> retry{std::make_shared<LocalButton>(tr("Retry", "Ponów"))};
    std::shared_ptr<LocalButton> replace{std::make_shared<LocalButton>(tr("Choose folder…", "Wybierz katalog…"))};
    std::shared_ptr<LocalButton> forget{std::make_shared<LocalButton>(tr("Forget…", "Zapomnij…"))};
    std::shared_ptr<LocalButton> done{std::make_shared<LocalButton>(tr("Close", "Zamknij"))};
};

class SessionPanel final : public Widget {
public:
    SessionPanel() : Widget("SessionPanel") {
        add_child(rows);
        rows->set_visible(false);
        for (auto &button : {resume, retry, both, cancel}) add_child(button);
        both->set_visible(false);
        cancel->set_visible(false);
        set_visible(false);
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int w = std::min(width() - ui_px(16), ui_px(reviewing ? 720 : 560));
        int h = std::min(height(), ui_px(reviewing ? 440 : 164));
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        int row = ThemeManager::instance().control_height();
        int count = 1 + retry->is_visible() + both->is_visible() + cancel->is_visible();
        int step = (w - ui_px(24)) / count, x = card.x + ui_px(16);
        if (reviewing) rows->set_bounds({x, card.y + ui_px(76), w - ui_px(32), h - row - ui_px(104)});
        for (auto &button : {resume, retry, both, cancel}) {
            if (!button->is_visible()) continue;
            button->set_bounds({x, card.bottom() - row - ui_px(16), step - ui_px(8), row});
            x += step;
        }
    }

    void on_paint(Painter &p) override {
        auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
        p.fill_rounded_rect(card, theme.corner_radius_card(), theme.surface());
        int x = card.x + ui_px(16), w = card.width - ui_px(32);
        p.draw_text({x, card.y + ui_px(12), w, ui_px(32)}, title, theme.title_font(), theme.text_primary());
        p.draw_text({x, card.y + ui_px(46), w, ui_px(26)}, detail, theme.default_font(), theme.text_secondary());
    }

    Rect card;
    Message title, detail;
    bool reviewing{};
    std::shared_ptr<LocalList> rows{std::make_shared<LocalList>()};
    std::shared_ptr<LocalButton> resume{std::make_shared<LocalButton>(tr("Return to work", "Wróć do pracy"))};
    std::shared_ptr<LocalButton> retry{std::make_shared<LocalButton>(tr("Retry", "Ponów"))};
    std::shared_ptr<LocalButton> both{std::make_shared<LocalButton>(tr("Keep both", "Zachowaj oba"))};
    std::shared_ptr<LocalButton> cancel{std::make_shared<LocalButton>(tr("Cancel", "Anuluj"))};
};

void SzponterWindow::show_session_review(const Session::Conflict &conflict, size_t number) {
    auto &panel = *session_panel_;
    std::vector<LocalRow> rows;
    auto describe = [&](Message side, const Session::Workspace &space, const Message &detail) {
        if (space.windows.empty())
            rows.push_back({side, detail.empty() ? tr("Window closed", "Okno zamknięte") : Message(FileOperations::encode_path(detail.en), FileOperations::encode_path(detail.pl)), ""});
        for (size_t i = 0; i < space.windows.size(); ++i) {
            auto &window = space.windows[i];
            for (size_t j = 0; j < window.history.size(); ++j) {
                auto &entry = window.history[j];
                Message label = side + " #" + std::to_string(i + 1);
                if (space.active == i && space.windows.size() > 1) label += tr(" · active", " · aktywne");
                if (window.index == j) label += tr(" · current", " · bieżące");
                if (entry.deferred) label += tr(" · unavailable", " · niedostępne");
                label += " · " + FileOperations::encode_path(entry.path);
                Message selected = std::to_string(entry.selection.size()) + tr(" selected · object ", " zazn. · obiekt ") +
                    std::to_string(entry.identity.filesystem) + ":" + std::to_string(entry.identity.inode) +
                    ":" + std::to_string(entry.identity.generation);
                rows.push_back({label, selected, ":folder"});
                for (auto &child : entry.selection)
                    rows.push_back({"    " + FileOperations::encode_path(child.path), side + tr(" · selected · ", " · zaznaczono · ") +
                        std::to_string(child.identity.inode) + ":" + std::to_string(child.identity.generation), ""});
            }
        }
    };
    describe(tr("Local", "Lokalnie"), conflict.local, conflict.local_detail);
    describe(tr("Disk", "Dysk"), conflict.disk, conflict.disk_detail);
    panel.reviewing = true;
    panel.title = tr("Session conflict ", "Konflikt sesji ") + std::to_string(number) + " · " + conflict.title;
    panel.detail = tr("Cancel pauses saving until you resume the merge from the menu or exit.", "Anulowanie wstrzyma zapis do wznowienia scalania z menu lub wyjścia.");
    panel.rows->set_entries(std::move(rows));
    panel.rows->set_visible(true);
    panel.resume->set_text(tr("Use local", "Użyj lokalnej"));
    panel.retry->set_text(tr("Use disk", "Użyj z dysku"));
    panel.retry->set_visible(true);
    panel.both->set_visible(conflict.both);
    panel.cancel->set_visible(true);
    panel.set_visible(true);
    panel.arrange({0, 0, width(), height()});
    set_focus_scope(&panel);
    panel.rows->set_focus();
    panel.update();
}

void SzponterWindow::hide_session_review() {
    auto &panel = *session_panel_;
    panel.reviewing = false;
    panel.rows->set_visible(false);
    panel.resume->set_text(tr("Return to work", "Wróć do pracy"));
    panel.both->set_visible(false);
    panel.cancel->set_visible(false);
    if (closing_) return show_close_state();
    panel.set_visible(false);
    for (Widget *scope : std::initializer_list<Widget *>{properties_.get(), documents_.get(), report_.get(), chooser_.get(),
                                                        dialog_.get(), occurrences_.get(), searches_.get(), locations_panel_.get()}) {
        if (!scope->is_visible()) continue;
        set_focus_scope(scope);
        if (scope == occurrences_.get()) occurrences_->rows->set_focus();
        else scope->set_focus();
        return;
    }
    set_focus_scope(nullptr);
    focus_files();
}

void SzponterWindow::show_close_state(std::optional<ProfileSave> failure) {
    auto &panel = *session_panel_;
    panel.retry->set_visible(failure.has_value());
    panel.retry->set_text(tr("Retry", "Ponów"));
    if (!failure) {
        panel.title = tr("Closing Szponter…", "Zamykanie Szpontera…");
        panel.detail = tr("Finishing file operations and saving the session…", "Kończenie operacji na plikach i zapisywanie sesji…");
    } else if (failure == ProfileSave::Conflict) {
        panel.title = tr("Session conflict", "Konflikt sesji");
        panel.detail = tr("Check the profile directory and recovery journal before retrying.", "Przed ponowieniem sprawdź katalog profilu i dziennik odzyskiwania.");
    } else if (failure == ProfileSave::PublishedUnsynced || failure == ProfileSave::Indeterminate) {
        panel.title = tr("Session synchronization unconfirmed", "Synchronizacja sesji niepotwierdzona");
        panel.detail = tr("Retry to verify the recovery journal and finish syncing.", "Ponów, aby sprawdzić dziennik i dokończyć synchronizację.");
    } else {
        panel.title = tr("Could not save the session", "Nie udało się zapisać sesji");
        panel.detail = tr("Check free space and profile permissions, then retry.", "Sprawdź miejsce i uprawnienia profilu, a następnie ponów.");
    }
    panel.set_visible(true);
    panel.arrange({0, 0, width(), height()});
    set_focus_scope(&panel);
    panel.resume->set_focus();
    panel.update();
}

void SzponterWindow::resume_work() {
    closing_ = false;
    session_panel_->set_visible(false);
    set_focus_scope(report_->is_visible() ? report_.get() : nullptr);
    if (report_->is_visible()) report_->rows->set_focus();
    else if (editing_name()) new_folder_name_->set_focus();
    else list_->set_focus();
    if (!current_path_.empty()) {
        start_monitor(watch_directory(current_path_));
        schedule_scan();
    }
    if (request_) begin_navigation(1);
    else if (recursive_) restart_search(true);
    paste_btn_->set_enabled(!executor_.active() && !unavailable_);
    selection_state();
    update();
}

void SzponterWindow::finish_close() {
    approved_ = true;
    close();
}

SzponterWindow::SzponterWindow(const Session::Profile &profile)
    : Window({ui_px(880), ui_px(560)}, "Szponter"), profile_(profile) {
    set_app_id("szponter");
    session_panel_ = std::make_shared<SessionPanel>();
    searches_ = std::make_shared<SavedSearchPanel>();
    calendar_.refresh();
    search_region_ = ThemeManager::instance().region_changed.connect([this](auto) { refresh_calendar(); });
    occurrences_ = std::make_shared<OccurrencePanel>();
    occurrences_action_.on_click.connect([this] { show_occurrences(); });
    occurrences_->prev->on_click.connect([this] { change_page(true); });
    occurrences_->next->on_click.connect([this] { change_page(false); });
    occurrences_->close->on_click.connect([this] { close_occurrences(); });
    occurrences_->open->on_click.connect([this] { open_occurrence(false); });
    occurrences_->choose->on_click.connect([this] { open_occurrence(true); });
    occurrences_->save->on_click.connect([this] { open_occurrence(false, true); });
    occurrences_->rows->on_activated.connect([this](int) { open_occurrence(false); });
    searches_action_.on_click.connect([this] { show_searches(); });
    searches_->run->on_click.connect([this] { run_saved_search(); });
    searches_->rows->on_activated.connect([this](int) { run_saved_search(); });
    searches_->close->on_click.connect([this] {
        if (searches_->busy()) return;
        searches_->set_visible(false);
        set_focus_scope(nullptr);
        focus_files();
    });
    locations_panel_ = std::make_shared<UnavailableLocations>();
    locations_action_.on_click.connect([this] { show_locations(); });
    repair_action_.on_click.connect([this] { review_places(selected_bookmark()); });
    locations_panel_->retry->on_click.connect([this] { if (repair_) repair_action(0); else repair_location(false); });
    locations_panel_->replace->on_click.connect([this] { if (repair_) repair_action(1); else repair_location(true); });
    locations_panel_->forget->on_click.connect([this] { if (repair_) repair_action(2); else forget_location(); });
    locations_panel_->rows->on_activated.connect([this](int) { if (repair_) repair_action(repair_->stage == Repair::Map ? 0 : 1); });
    locations_panel_->done->on_click.connect([this] {
        locations_panel_->set_visible(false);
        repair_.reset();
        set_focus_scope(nullptr);
        focus_files();
    });
    auto action = [this](CloseAction close, Session::Choice choice) {
        return [this, close, choice] {
            if (session_panel_->reviewing) resolve_session(choice);
            else session_close(close);
        };
    };
    session_panel_->resume->on_click.connect(action(CloseAction::Resume, Session::Choice::Local));
    session_panel_->retry->on_click.connect(action(CloseAction::Retry, Session::Choice::Disk));
    session_panel_->both->on_click.connect([this] { resolve_session(Session::Choice::Both); });
    session_panel_->cancel->on_click.connect([this] { cancel_review(); });
    retry_review_.on_click.connect([this] { if (!closing_) retry_review(); });
    set_close_guard([this] {
        if (approved_) return true;
        if (session_panel_->reviewing) { cancel_review(); return false; }
        if (searches_->busy()) return false;
        if (searches_->is_visible()) searches_->close->on_click();
        if (manifest_picker_ && manifest_picker_->is_visible()) return false;
        if (manifest_) { paste_status(tr("Wait for the document list operation to finish.", "Poczekaj na zakończenie operacji na liście dokumentów.")); return false; }
        if (closing_ || !session_close) return false;
        closing_ = true;
        cancel_open();
        // Keep the navigation request and visible history intact for Resume.
        stop_search();
        stop_watch();
        waiting_ = false;
        X11Backend::instance().cancel_pastes(this);
        if (menu_->is_visible()) menu_->dismiss();
        locations_panel_->set_visible(false);
        repair_.reset();
        if (properties_->is_visible()) dismiss_properties();
        if (documents_->is_visible()) documents_->buttons[0]->on_click();
        dialog_->dismiss();
        if (executor_.active()) executor_.cancel();
        show_close_state();
        session_close(CloseAction::Request);
        return false;
    });
    on_close.connect([this] {
        closing_ = true;
        set_file_drop_handler({});
        cancel_open();
        stop_search();
        stop_monitor();
        waiting_ = false;
        X11Backend::instance().cancel_pastes(this);
    });
    chooser_ = std::make_shared<AppChooser>();
    report_ = std::make_shared<TrashReport>(calendar_);
    properties_ = std::make_shared<PropertyPanel>(calendar_);
    documents_ = std::make_shared<DocumentConflict>(calendar_);
    hint_ = std::make_shared<ToolHint>();
    menu_ = std::make_shared<ActionMenu>();
    auto tool = [this](Message label, const auto &icon) {
        return std::make_shared<ToolButton>(*hint_, label, icon);
    };
    back_ = tool(tr("Back  Alt+Left", "Wstecz  Alt+Left"), icons::back);
    forward_ = tool(tr("Forward  Alt+Right", "Dalej  Alt+Right"), icons::forward);
    up_ = tool(tr("Parent folder  Alt+Up", "Katalog nadrzędny  Alt+Up"), icons::up);
    refresh_ = tool(tr("Refresh  F5", "Odśwież  F5"), icons::refresh);
    recursive_btn_ = tool(tr("Search subfolders  Ctrl+Shift+F", "Przeszukaj podkatalogi  Ctrl+Shift+F"), icons::search);
    contents_btn_ = tool(tr("Search document text", "Szukaj tekstu w dokumentach"), icons::contents);
    case_btn_ = tool(tr("Match case", "Uwzględnij wielkość liter"), icons::lettercase);
    reveal_btn_ = tool(tr("Show in folder", "Pokaż w katalogu"), icons::reveal);
    new_folder_btn_ = tool(tr("New folder  Ctrl+Shift+N", "Nowy katalog  Ctrl+Shift+N"), icons::folder);
    new_document_btn_ = tool(tr("New document or project  Ctrl+N", "Nowy dokument lub projekt  Ctrl+N"), icons::document);
    copy_btn_ = tool(tr("Copy  Ctrl+C", "Kopiuj  Ctrl+C"), icons::copy);
    cut_btn_ = tool(tr("Cut  Ctrl+X", "Wytnij  Ctrl+X"), icons::cut);
    paste_btn_ = tool(tr("Paste  Ctrl+V", "Wklej  Ctrl+V"), icons::paste);
    rename_btn_ = tool(tr("Rename  F2", "Zmień nazwę  F2"), icons::rename);
    trash_btn_ = tool(tr("Move to trash  Delete", "Do kosza  Delete"), icons::trash);
    undo_btn_ = tool(tr("Undo  Ctrl+Z", "Cofnij  Ctrl+Z"), icons::undo);
    restore_btn_ = tool(tr("Restore selection", "Przywróć zaznaczone"), icons::restore);
    restore_to_btn_ = tool(tr("Restore to folder…", "Przywróć do katalogu…"), icons::folder);
    empty_btn_ = tool(tr("Empty trash", "Opróżnij kosz"), icons::empty);
    mode_ = tool(tr("List view", "Lista"), icons::list);
    sort_btn_ = tool(tr("Sort: Name", "Sortuj: nazwa"), icons::sort);
    direction_btn_ = tool(tr("Ascending", "Rosnąco"), icons::ascending);
    more_ = tool(tr("More  F10", "Więcej  F10"), icons::more);
    pin_ = tool(tr("Pin folder  Ctrl+Shift+D", "Przypnij katalog  Ctrl+Shift+D"), icons::pin);
    unpin_ = tool(tr("Unpin bookmark  Delete", "Odepnij zakładkę  Delete"), icons::unpin);
    for (auto &widget : std::vector<std::shared_ptr<Widget>>{
             back_, forward_, up_, refresh_, path_, search_, recursive_btn_, new_folder_btn_, new_document_btn_,
             contents_btn_, case_btn_, reveal_btn_, restore_btn_, restore_to_btn_, empty_btn_, copy_btn_, cut_btn_, paste_btn_,
             rename_btn_, trash_btn_, undo_btn_, mode_, sort_btn_, direction_btn_, more_, new_folder_name_,
             create_folder_btn_, cancel_folder_btn_, folder_mode_, link_mode_, link_preview_, template_list_, pin_, unpin_, places_, list_, cancel_operation_, hint_, menu_,
             locations_panel_, searches_, occurrences_, dialog_, chooser_, report_, documents_, properties_, session_panel_}) add_child(widget);

    more_->on_click.connect([this] {
        auto r = more_->bounds();
        show_actions({r.right() - ui_px(340), r.bottom() + ui_px(3)}, false);
    });
    list_->popup = [this](Point at, bool item) { show_actions(at, true, item); };
    open_action_.on_click.connect([this] {
        FileItem item;
        if (selected_item(item)) open_item(item);
        else open_selection(false);
    });
    browse_project_.on_click.connect([this] { act_on_project(ProjectAction::Browse); });
    open_project_.on_click.connect([this] { act_on_project(ProjectAction::Open); });
    import_project_.on_click.connect([this] { act_on_project(ProjectAction::Import); });
    inspect_.on_click.connect([this] { show_properties(); });
    properties_->done->on_click.connect([this] { dismiss_properties(); });
    properties_->links->on_click.connect([this] { find_hard_links(); });
    properties_->stop->on_click.connect([this] {
        executor_.cancel();
        properties_->stop->set_enabled(false);
    });
    properties_->apply->on_click.connect([this] {
        auto &panel = *properties_;
        if (!panel.edit.eligible || !panel.edit.mask || panel.scanning || !panel.is_visible()) return;
        if (request_ || unavailable_ || current_path_ != panel.directory.path || !same_object(directory_, panel.directory.version)) {
            panel.issue = tr("Folder changed. Reopen properties.", "Katalog zmienił się. Otwórz właściwości ponownie.");
            panel.edit = {};
            return panel.refresh();
        }
        if (!closing_ && !executor_.active()) run_properties(true);
    });
    report_->done->on_click.connect([this] {
        for (auto button : {report_->sync_selected, report_->clean_selected, report_->keep_selected, report_->session_retry})
            button->set_visible(false);
        open_report_.reset();
        report_->toggle_open = {};
        report_->recheck_positions = {};
        if (report_->reviewing) release_cut({});
        report_->reviewing = false;
        report_->stop_balance();
        review_.reset();
        terminal_plan_.reset();
        auto pending = std::move(report_->pending);
        report_->set_visible(false);
        report_->pending = {};
        report_->lines.clear();
        report_->groups.clear();
        report_->changes.clear();
        report_->line_numbers.clear();
        report_->discard->set_enabled(true);
        report_->rows->set_entries({});
        set_focus_scope(nullptr);
        list_->set_focus();
        if (pending.operation == Operation::PreviewRename && selected_.size() > 1 && current_path_ == pending.destination &&
            same_object(directory_, pending.directory)) begin_name_edit(NameEdit::Rename, pending.name);
        if (pending.operation == Operation::DirectoryTree && current_path_ == pending.destination &&
            same_object(directory_, pending.directory)) begin_name_edit(NameEdit::DirectoryTree, pending.name);
        if (pending.operation == Operation::PreviewProject && current_path_ == DocumentManifest::folder(pending.destination) &&
            same_object(directory_, pending.directory)) begin_name_edit(NameEdit::Document, pending.name);
        if (pending.operation == Operation::SaveTemplate && current_path_ == pending.source &&
            same_object(directory_, pending.directory)) begin_name_edit(NameEdit::SaveTemplate, pending.name);
        update();
    });
    report_->decision[2]->on_click.connect([this] {
        if (report_->pending.usage && report_->usage_files) usage_action(UsageAction::Move);
    });
    auto recover_selected = [this](FileOperations::RecoveryAction action) {
        report_->pending.recovery_action = action;
        recover_operation(Operation::Resume);
        report_->pending.recovery_action = FileOperations::RecoveryAction::Resume;
    };
    report_->sync_selected->on_click.connect([recover_selected] { recover_selected(FileOperations::RecoveryAction::Sync); });
    report_->clean_selected->on_click.connect([recover_selected] { recover_selected(FileOperations::RecoveryAction::Clean); });
    report_->keep_selected->on_click.connect([recover_selected] { recover_selected(FileOperations::RecoveryAction::KeepBoth); });
    report_->session_retry->on_click.connect([this] {
        report_->done->on_click();
        if (!closing_ && retry_publication) retry_publication();
    });
    report_->direction->on_click.connect([this] {
        auto &pending = report_->pending;
        if (!pending.comparison || !pending.comparison->checkpoint.filesystem || executor_.active() || waiting_ || closing_) return;
        auto job = pending;
        job.operation = Operation::DiscardComparison;
        report_->done->on_click();
        dialog_->present(tr("Discard synchronization plan?", "Porzucić plan synchronizacji?"), tr("The plan and interrupted transfer record will be removed. Files, temporary copies and folders will stay on disk.", "Usunięty zostanie plan i zapis przerwanego transferu. Pliki, kopie tymczasowe i katalogi pozostaną na dysku."),
                         tr("Discard plan", "Porzuć plan"), [this, job = std::move(job)]() mutable {
            if (!executor_.active() && !waiting_ && !closing_) run_comparison(std::move(job));
        });
    });
    report_->rescan->on_click.connect([this] {
        if (executor_.active() || waiting_ || closing_) return;
        auto scan = std::move(report_->pending);
        if (scan.comparison && scan.comparison->checkpoint.filesystem) scan.operation = Operation::Recompare;
        report_->done->on_click();
        run_comparison(std::move(scan));
    });
    report_->undo_confirmed->on_click.connect([this] {
        if (!open_report_) return recover_operation(Operation::Rollback);
        auto job = open_report_;
        if (job->step != OpenJob::Step::Save || !valid_open(*job)) return;
        report_->done->on_click();
        queue_open(std::move(job)); // Only compare and publish defaults again.
    });
    report_->redirect->on_click.connect([this] {
        if (open_report_) return locate_open();
        if (review_) return locate_position();
        if (report_->pending.operation == Operation::History || report_->pending.history_entry.positions) {
            auto project = report_->pending.history_entry.positions;
            if (report_->pending.operation == Operation::History) {
                auto index = report_->rows->selected();
                if (index < 0 || size_t(index) >= undo_history_.size()) return;
                project = undo_history_[undo_history_.size() - 1 - index].positions;
            }
            if (!project) {
                report_->summary = tr("Select a .positions0 transfer", "Wybierz transfer .positions0");
                return report_->update();
            }
            report_->done->on_click();
            return export_transfer(std::move(project));
        }
        if (!report_->pending.pending_transfers.empty()) return redirect_transfer();
        if (report_->pending.operation == Operation::PreviewLinks) return choose_link_destination();
        if (report_->pending.operation == Operation::ResumeRename) return recover_operation(Operation::RollbackRename);
        if (report_->pending.operation == Operation::Resume) return recover_operation(Operation::Rollback);
        redirect_transfer();
    });
    report_->folder->on_return_pressed.connect([this](const std::string &) { report_->redirect->on_click(); });
    report_->retry->on_click.connect([this] {
        if (executor_.active() || waiting_ || closing_ || !report_->is_visible()) return;
        if (open_report_) return retry_open(false);
        if (report_->pending.usage) return usage_action(UsageAction::Locate);
        if (report_->reviewing) {
            auto request = std::move(report_->pending);
            report_->reviewing = false; // Keep the X11 cut reservation across review.
            report_->done->on_click();
            return start_transfer_group(std::move(request));
        }
        if (terminal_plan_) {
            auto plan = std::move(terminal_plan_);
            report_->done->on_click();
            return launch_terminal(std::move(plan));
        }
        if (report_->pending.operation == Operation::RepairLinks) return publish_links();
        if (report_->pending.operation == Operation::FindLinks) return hard_link_action(false);
        if (review_) return confirm_manifest();
        if (report_->pending.comparison) return report_->toggle_change();
        if (report_->pending.operation == Operation::Synchronize) {
            report_->done->on_click();
            return load_history(true);
        }
        if (report_->pending.operation == Operation::Compare) return report_->rescan->on_click();
        if (!report_->groups.empty()) return report_->choose_keeper();
        if (report_->pending.operation == Operation::ResumeTrash || report_->pending.operation == Operation::Resume || report_->pending.operation == Operation::ResumeRename) {
            if (!report_->recheck) return recover_operation(report_->pending.operation);
            report_->done->on_click();
            return load_history(true);
        }
        if (report_->pending.operation == Operation::History || report_->pending.operation == Operation::Undo)
            return history_action(false);
        auto request = std::move(report_->pending);
        report_->pending = {};
        if (!request.resume.empty()) return resume_transfer(std::move(request));
        report_->done->on_click();
        if (request.archive) return run_archive(std::move(request));
        if (request.operation == Operation::SaveTemplate && request.template_plan) {
            return run_template_save(std::move(request));
        } else if (request.operation == Operation::PreviewProject) {
            request.operation = Operation::Copy;
            return run_project(std::move(request));
        } else if (request.operation == Operation::DirectoryTree) {
            if (request.levels.empty() || request_ || recursive_ || unavailable_ || current_path_ != request.destination ||
                !same_object(directory_, request.directory) || request.trash_root != trash_root_)
                return paste_status(tr("Base folder changed. Preview again.", "Katalog bazowy uległ zmianie. Ponów podgląd."));
            run_directory_tree(std::move(request));
        } else if (request.operation == Operation::PreviewRename) {
            if (request_ || recursive_ || unavailable_ || executor_.active() || current_path_ != request.destination ||
                !same_version(directory_, request.directory)) return refresh_operation(tr("Folder changed. Preview again.", "Katalog uległ zmianie. Ponów podgląd."));
            request.operation = Operation::BatchRename;
            run_rename_batch(std::move(request));
        } else if (!request.items.empty()) run_trash_action(std::move(request));
    });
    report_->discard->on_click.connect([this] {
        if (report_->pending.archive) {
            auto job = std::move(report_->pending);
            report_->pending = {};
            report_->done->on_click();
            return pick_archive_folder(std::move(job));
        }
        if (open_report_) return retry_open(true);
        if (review_) return confirm_manifest(true);
        if (report_->pending.usage) return usage_action(UsageAction::Trash);
        if (report_->reviewing) {
            auto &job = report_->pending;
            auto row = report_->rows->selected();
            if (row < 0 || size_t(row) >= report_->line_numbers.size()) return;
            if (!job.branch_rows.empty()) {
                auto index = report_->line_numbers[row] - (report_->lines.size() - job.branch_rows.size());
                if (index >= job.branch_rows.size()) return;
                const auto &branch = job.branch_rows[index];
                if (branch.disclosure) job.expanded[branch.suffix] = !branch.selected;
                else {
                    auto prefix = branch.suffix + "/";
                    auto it = job.included.lower_bound(prefix);
                    while (it != job.included.end() && it->first.rfind(prefix, 0) == 0) it = job.included.erase(it);
                    job.included[branch.suffix] = !branch.selected;
                }
                job.review_focus = index;
                return report_->recalculate->on_click();
            }
            if (job.held.empty()) return;
            auto index = report_->line_numbers[row] - (report_->lines.size() - job.sources.size());
            if (index >= job.sources.size()) {
                report_->summary = tr("Select a source row to toggle", "Wybierz wiersz źródła, aby zmienić zaznaczenie");
                return update();
            }
            if (index >= job.held.size()) return;
            job.held[index] = !job.held[index];
            job.review_focus = index;
            return report_->recalculate->on_click();
        }
        if (report_->pending.operation == Operation::FindLinks) return hard_link_action(true);
        if (report_->pending.comparison) {
            if (executor_.active() || waiting_ || closing_ || !report_->discard->is_enabled()) return;
            auto job = std::move(report_->pending);
            report_->done->on_click();
            job.operation = Operation::Synchronize;
            if (job.skip_active) {
                for (auto &[name, row] : job.comparison->rows) {
                    if (row.state != FileOperations::Comparison::State::Active) continue;
                    auto message = FileOperations::encode_path(name) +
                        tr("\nThis transfer record will be removed. Files will stay on disk. Resume remaining selections?", "\nZapis tego transferu zostanie usunięty. Pliki pozostaną na dysku. Wznowić pozostałe zaznaczone?");
                    return dialog_->present(tr("Skip interrupted transfer?", "Pominąć przerwany transfer?"), message, tr("Skip", "Pomiń"), [this, job = std::move(job)]() mutable {
                        if (!executor_.active() && !waiting_ && !closing_) run_comparison(std::move(job));
                    });
                }
                return;
            }
            return run_comparison(std::move(job));
        }
        if (!report_->groups.empty()) return confirm_duplicates();
        if (report_->pending.operation == Operation::ResumeTrash) return recover_operation(Operation::StopTrash);
        if (report_->pending.operation == Operation::Resume) return recover_operation(Operation::Discard);
        history_action(true);
    });
    history_action_.on_click.connect([this] { load_history(true); });
    cancel_operation_->set_visible(false);
    cancel_operation_->on_click.connect([this] { executor_.cancel(); });
    create_folder_btn_->set_style(ButtonStyle::Primary);
    new_folder_name_->set_placeholder(tr("New folder name", "Nazwa nowego katalogu"));
    new_folder_name_->set_visible(false);
    create_folder_btn_->set_visible(false);
    cancel_folder_btn_->set_visible(false);

    setup_xdg_places();
    refresh_bookmarks();
    pin_->on_click.connect([this] { edit_bookmark(false); });
    unpin_->on_click.connect([this] { edit_bookmark(true); });

    places_->on_activated.connect([this](int index) {
        open_place(index);
        list_->set_focus();
    });
    places_->on_selected.connect([this](int index) { open_place(index); });

    list_->set_grid(true);
    auto press = [this](int index, bool activate) {
        if (index < 0 || static_cast<size_t>(index) >= visible_.size()) return;
        auto item = files_[visible_[index]];
        if (list_->context) {
            list_->context = false;
            if (!selected_.count(item.row_key())) select_row(index);
            return;
        }
        if (list_->modifiers.ctrl || list_->modifiers.shift) return select_row(index, false, activate);
        if (!list_->pointer) {
            if (activate && selected_.size() > 1) return open_selection(false);
            return activate ? open_item(item) : select_row(index);
        }

        // Preserve a group until release, even when pressing a non-cursor member.
        bool selected = selected_.count(item.row_key());
        bool open = activate && selected && selected_.size() == 1;
        if (!selected) select_row(index);
        list_->pending_click = [this, item, index, open, navigation = navigation_](bool drag) {
            if (navigation != navigation_ || request_ || size_t(index) >= visible_.size() ||
                files_[visible_[index]].row_key() != item.row_key() || !selected_.count(item.row_key()) ||
                !same_object(selected_.at(item.row_key()), item.version)) return;
            if (!drag) return open ? open_item(item) : select_row(index);
            if (collection_ || in_trash() || !current_directory()) return;
            std::vector<FileOperations::Source> sources;
            Message error;
            if (!prepare_drag_selection(sources, error)) return paste_status(error);
            std::vector<std::string> paths;
            paths.reserve(sources.size());
            for (const auto &source : sources) paths.push_back(source.path);
            if (!drag_files(paths)) paste_status(tr("Cannot start file drag.", "Nie można rozpocząć przeciągania."));
        };
    };
    list_->on_selected.connect([press](int row) { press(row, false); });
    list_->on_activated.connect([press](int row) { press(row, true); });

    path_->set_placeholder(tr("Folder path (supports ~)", "Ścieżka katalogu (obsługuje ~)"));
    path_->on_return_pressed.connect([this](const std::string &folder) { navigate_to(folder); });
    search_->set_placeholder(tr("Filter files", "Filtruj pliki"));
    search_->on_text_changed.connect([this](const std::string &) {
        if (recursive_ && !collection_) restart_search();
        else update_filter();
    });
    recursive_btn_->on_click.connect([this] { toggle_search(); });
    contents_btn_->on_click.connect([this] {
        search_contents_ = !search_contents_;
        contents_btn_->set_style(search_contents_ ? ButtonStyle::Primary : ButtonStyle::Default);
        restart_search();
        search_->set_focus();
    });
    case_btn_->on_click.connect([this] {
        match_case_ = !match_case_;
        case_btn_->set_style(match_case_ ? ButtonStyle::Primary : ButtonStyle::Default);
        restart_search();
        search_->set_focus();
    });
    reveal_btn_->on_click.connect([this] { reveal_result(); });

    back_->on_click.connect([this]() { visit(-1); });
    forward_->on_click.connect([this]() { visit(1); });
    up_->on_click.connect([this]() { go_up(); });
    home_btn_->on_click.connect([this]() { navigate_to(home_dir_); });
    refresh_->on_click.connect([this]() { load_directory(current_path_, Route::Refresh); });
    new_window_->on_click.connect([this] { open_windows(false); });
    open_folders_->on_click.connect([this] { open_windows(true); });
    new_folder_btn_->on_click.connect([this]() { begin_name_edit(NameEdit::Folder); });
    folder_mode_->on_click.connect([this] {
        begin_name_edit(name_edit_ == NameEdit::Folder ? NameEdit::DirectoryTree : NameEdit::Folder,
                        new_folder_name_->text());
    });
    new_document_btn_->on_click.connect([this]() { begin_document(); });
    template_list_->set_visible(false);
    template_list_->on_selected.connect([this](int index) {
        if (name_edit_ != NameEdit::Document || index < 0 || size_t(index) > templates_.size()) return;
        std::string name;
        if (index) {
            const auto &path = templates_[index - 1].file.path;
            name = path.substr(path.find_last_of('/') + 1);
        }
        new_folder_name_->set_text(name);
        create_folder_btn_->set_text(index && templates_[index - 1].project ? tr("Preview", "Podgląd") : tr("Create", "Utwórz"));
        error_.clear();
        update(status_);
    });
    template_list_->on_activated.connect([this](int) { new_folder_name_->set_focus(); });
    terminal_btn_->on_click.connect([this]() { open_terminal(); });
    terminal_tabs_.on_click.connect([this] { open_terminal(true); });
    hidden_btn_->on_click.connect([this]() { toggle_hidden(); });
    restore_windows_.on_click.connect([this] { if (!closing_) toggle_restore(); });
    sort_btn_->on_click.connect([this] { change_order(false); });
    direction_btn_->on_click.connect([this] { change_order(true); });
    mode_->on_click.connect([this]() {
        grid_ = !grid_;
        sync_view_controls();
        refresh_file_rows();
        remember_view(Session::Grid);
    });
    rename_btn_->on_click.connect([this]() { begin_name_edit(NameEdit::Rename); });
    copy_btn_->on_click.connect([this]() { copy_selected(false); });
    duplicate_btn_->on_click.connect([this] { duplicate_selected(); });
    find_copies_.on_click.connect([this] { find_duplicates(false); });
    usage_folder_.on_click.connect([this] { scan_usage(false); });
    usage_selection_.on_click.connect([this] { scan_usage(true); });
    purge_selected_.on_click.connect([this] { prepare_purge(); });
    compare_.on_click.connect([this] { choose_directory(); });
    find_selected_.on_click.connect([this] { find_duplicates(true); });
    import_list_.on_click.connect([this] { pick_manifest(false, false); });
    recover_list_.on_click.connect([this] { recover_manifest(); });
    rebase_list_.on_click.connect([this] {
        if (relative_collection_ && collection_source_) review_manifest(*collection_source_, true);
    });
    transfer_list_.on_click.connect([this] { pick_manifest(false, false, false, nullptr, true); });
    collect_files_.on_click.connect([this] { pick_manifest(false, true); });
    save_template_.on_click.connect([this] { begin_name_edit(NameEdit::SaveTemplate); });
    export_selection_.on_click.connect([this] { pick_manifest(true, false); });
    export_results_.on_click.connect([this] { pick_manifest(true, true); });
    export_positions_.on_click.connect([this] { pick_manifest(true, false, true); });
    export_all_positions_.on_click.connect([this] { pick_manifest(true, true, true); });
    create_link_.on_click.connect([this] { begin_name_edit(NameEdit::Link); });
    link_mode_->on_click.connect([this] {
        absolute_link_ = !absolute_link_;
        update_link_preview();
        new_folder_name_->set_focus();
    });
    locate_target_.on_click.connect([this] {
        FileItem item;
        if (selected_item(item) && item.is_symlink) locate_link(item, false);
    });
    repair_selected_.on_click.connect([this] { repair_links(true); });
    repair_tree_.on_click.connect([this] { repair_links(false); });
    cut_btn_->on_click.connect([this]() { copy_selected(true); });
    paste_btn_->on_click.connect([this]() { paste_clipboard(); });
    clipboard_document_.on_click.connect([this] { paste_clipboard({}, true); });
    trash_btn_->on_click.connect([this] { prompt_delete_selected(); });
    undo_btn_->on_click.connect([this] { undo_last(); });
    restore_btn_->on_click.connect([this] { prompt_trash_action(false); });
    restore_to_btn_->on_click.connect([this] {
        if (in_trash() && !unavailable_ && !dialog_->is_visible() && !executor_.active() && !waiting_ && !request_)
            confirm_trash_selection(true, true);
    });
    empty_btn_->on_click.connect([this] { prompt_trash_action(true); });
    open_with_btn_->on_click.connect([this]() { open_selection(true); });
    compare_action_.on_click.connect([this]() { open_selection(false, true); });
    chooser_->cancel->on_click.connect([this]() {
        auto job = choosing_;
        cancel_open();
        if (job && job->navigation == navigation_ && !closing_) {
            job->cancelled = true;
            job->id = open_id_;
            report_open(std::move(job));
        }
    });
    chooser_->programs->on_activated.connect([this](int) { chooser_->open->on_click(); });
    chooser_->open->on_click.connect([this]() {
        auto &choice = *chooser_;
        int index = choice.programs->selected();
        if (!choosing_ || index < 0) return;
        auto &handler = choosing_->handlers.at(choosing_->prompts.back());
        if (static_cast<size_t>(index) >= handler.apps.size()) return;
        auto job = std::move(choosing_);
        handler.app = std::move(handler.apps[index]);
        handler.remember = choice.remember->is_checked();
        for (size_t i = 0; i < job->types.size(); ++i)
            if (job->types[i] == job->prompts.back()) job->outcomes[job->active[i]].select(handler.app);
        job->prompts.pop_back();
        if (!job->prompts.empty()) return show_apps(std::move(job));
        job->step = OpenJob::Step::Launch;
        choice.set_visible(false);
        set_focus_scope(nullptr);
        list_->set_focus();
        update();
        queue_open(std::move(job));
    });

    new_folder_name_->on_return_pressed.connect([this](const std::string &) { finish_name_edit(); });
    create_folder_btn_->on_click.connect([this]() { finish_name_edit(); });
    cancel_folder_btn_->on_click.connect([this]() { end_name_edit(); });
    dialog_->on_dismissed.connect([this]() {
        if (!report_->confirming_duplicates) return list_->set_focus();
        report_->confirming_duplicates = false;
        report_->set_visible(true);
        set_focus_scope(report_.get());
        report_->rows->set_focus();
        update();
    });
    const Decision choices[]{Decision::Waiting, Decision::Skip, Decision::KeepBoth, Decision::Replace, Decision::SkipIdentical};
    for (int i = 0; i < 5; ++i) {
        documents_->buttons[i]->on_click.connect([this, choice = choices[i]] {
            if (!documents_->is_visible()) return;
            documents_->set_visible(false);
            set_focus_scope(nullptr);
            list_->set_focus();
            update();
            if (choice == Decision::Waiting) executor_.cancel();
            else executor_.resolve(choice == Decision::Replace && documents_->folders ? Decision::Merge : choice);
        });
    }

    signal(SIGCHLD, SIG_IGN);
    navigation_state();
    refresh_style();
}

void SzponterWindow::on_focus_in(Event &event) {
    Window::on_focus_in(event);
    if (!closing_ && activated) activated();
}

void SzponterWindow::remember_selection(Session::Entry &entry) const {
    if (recursive_ || unavailable_ || entry.path != current_path_ || !entry.matches(directory_)) return;
    entry.selection.clear();
    auto add = [&](const auto &item) {
        auto name = item.first.substr(item.first.find_last_of('/') + 1);
        if (!name.empty() && name.size() <= 255 && Session::usable(item.second))
            entry.selection.push_back({std::move(name), item.second});
    };
    auto cursor = selected_.find(cursor_);
    if (cursor != selected_.end()) add(*cursor);
    for (auto it = selected_.begin(); it != selected_.end() && entry.selection.size() < Session::max_selection; ++it)
        if (it != cursor) add(*it);
}

Session::Location SzponterWindow::location() const {
    if (detached_) return *detached_;
    if (history_index_ < 0 || !Session::valid(current_path_) || !Session::usable(directory_)) return {};
    size_t cursor = history_index_;
    size_t first = cursor > Session::max_history / 2 ? cursor - Session::max_history / 2 : 0;
    size_t end = std::min(history_.size(), first + Session::max_history);
    first = end > Session::max_history ? end - Session::max_history : 0;
    Session::Location result;
    for (size_t i = first; i < end; ++i) {
        if (!Session::valid(history_[i].path) || (!history_[i].deferred && !Session::usable(history_[i].identity))) continue;
        if (i == cursor) result.index = result.history.size();
        result.history.push_back(history_[i]);
    }
    if (!result.history.empty()) remember_selection(result.history[result.index]);
    return result;
}

void SzponterWindow::Repair::survey(const DirectoryBookmarks::Bookmarks &marks) {
    auto add = [&](Session::Directory old, bool bookmark, size_t window, size_t index) {
        Row row;
        row.old = std::move(old);
        row.bookmark = bookmark;
        row.window = window;
        row.index = index;
        row.label = bookmark ? tr("Bookmark", "Zakładka") : tr("Window ", "Okno ") + std::to_string(window + 1) +
            tr(" · history ", " · historia ") + std::to_string(index + 1) +
            (profile.workspace.windows[window].index == index ? tr(" (current)", " (bieżący)") : "");
        file_version_t now{};
        if (!Session::inspect(row.old.path, now, true)) row.status = tr("Unavailable", "Niedostępne");
        else if (!Session::usable(row.old.identity)) row.status = tr("Unverified", "Niezweryfikowane");
        else row.status = (row.available = row.old.matches(now)) ? tr("Available", "Dostępne") : tr("Replaced", "Podmienione");
        rows.push_back(std::move(row));
    };
    for (size_t i = 0; i < marks.size(); ++i) add({marks[i].path, marks[i].identity}, true, 0, i);
    for (size_t i = 0; i < profile.workspace.windows.size(); ++i) {
        auto &history = profile.workspace.windows[i].history;
        for (size_t j = 0; j < history.size(); ++j) add(history[j], false, i, j);
    }
    std::stable_partition(rows.begin(), rows.end(), [](const Row &r) { return !r.available; });
}

void SzponterWindow::Repair::map() {
    // Match components, not prefixes: /work must never include /work-old.
    const auto prefix = root == "/" ? root : root + "/";
    rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const Row &row) {
        return row.old.path != root && row.old.path.compare(0, prefix.size(), prefix);
    }), rows.end());
    for (auto &row : rows) {
        auto &target = row.target;
        target.path = destination.path;
        if (row.old.path != root) {
            if (target.path != "/") target.path += '/';
            target.path += row.old.path.substr(prefix.size());
        }
        if (!Session::valid(target.path) || (row.bookmark && !valid_bookmark(target.path)) ||
            !Session::inspect(target.path, target.identity, true) ||
            (row.bookmark && !target.identity.filesystem)) {
            row.status = tr("Cannot verify target", "Nie można sprawdzić celu");
            continue;
        }
        bool same = row.old.matches(target.identity);
        if (same && target.path == row.old.path) {
            row.status = tr("Unchanged", "Bez zmian");
            continue;
        }
        row.enabled = true;
        row.checked = same && target.identity.filesystem;
        row.status = row.checked ? tr("Moved · same object", "Przeniesiono · ten sam obiekt") : tr("Rebind · new or unverified identity", "Powiąż · nowa lub niezweryfikowana tożsamość");
    }
}

void SzponterWindow::Repair::execute(BookmarkEdit &job) {
    auto &error = job.notice;
    if (job.account != geteuid()) { error = tr("Account changed.", "Konto zmienione."); return; }
    if (stage == Map) {
        if (!Session::confirm(destination, true)) { error = tr("Destination changed or unavailable.", "Cel zmieniony lub niedostępny."); return; }
        return map();
    }
    transfer(job);
    if (!job.loaded) return;
    // Probing offline volumes must not block other profile writers.
    for (auto &entry : job.entries) entry.state = DirectoryBookmarks::inspect(entry.path, entry.identity);
    if (stage == Survey) survey(job.entries);
}

void SzponterWindow::Repair::transfer(BookmarkEdit &job) {
    auto &error = job.notice;
    // Hold both locks in a fixed order from snapshot through publication. A
    // pending session intent belongs to normal recovery, never supersede it.
    ProfileIO::ProfileFile session(Session::name()), marks("bookmarks-" + std::to_string(job.account));
    Session::SessionJournal journal(revision, Session::name());
    auto pending = ProfileIO::profile_directory() + "/" + Session::name() + ".conf.pending";
    auto clear = [&] {
        struct stat info{};
        return journal.check_parent() == ProfileSave::Saved && lstat(pending.c_str(), &info) && errno == ENOENT;
    };
    error = tr("Cannot lock or verify saved places and session. Retry after saving.", "Nie można zablokować lub sprawdzić miejsc i sesji. Ponów po zapisie.");
    if (session.open_locked(true) != ProfileRead::Loaded || !journal.pin() || !clear() ||
        marks.open_locked(true) != ProfileRead::Loaded) return;
    file_version_t current{}, pins{};
    Session::Profile disk;
    DirectoryBookmarks::Bookmarks original;
    auto ok = [](ProfileRead state) { return state == ProfileRead::Loaded || state == ProfileRead::Missing; };
    if (!ok(session.snapshot([&](int fd, const std::string &) {
            return !fversion(fd, &current) && Session::load(fd, disk);
        })) || !ok(marks.snapshot([&](int fd, const std::string &) {
            return !fversion(fd, &pins) && DirectoryBookmarks::load(fd, original);
        }))) return;
    if (stage == Survey) {
        revision.seen = current;
        revision.observed = true;
        marks_version = pins;
        profile = std::move(disk);
        job.entries = std::move(original);
        error.clear();
    } else {
        error = tr("Bookmarks or session changed. Review again.", "Zakładki lub sesja zmienione. Przejrzyj ponownie.");
        if (!Session::same(current, revision.seen) || !Session::same(pins, marks_version) ||
            Session::encode(profile) != Session::encode(disk)) return;
        job.entries = original;
        bool write_marks = false, write_session = false;
        for (auto &row : rows) if (row.checked) {
            if (row.bookmark) {
                job.entries[row.index] = {row.target.path, row.target.identity};
                write_marks = true;
            } else {
                auto &entry = profile.workspace.windows[row.window].history[row.index];
                if (!entry.matches(row.target.identity) || !row.target.identity.filesystem) entry.selection.clear();
                static_cast<Session::Directory &>(entry) = row.target;
                entry.deferred = false;
                write_session = true;
            }
        }
        std::set<std::string> paths;
        for (auto &mark : job.entries) if (!paths.insert(mark.path).second) {
            error = tr("Destination already bookmarked. No changes saved.", "Cel już w zakładkach. Nie zapisano zmian.");
            return;
        }
        auto valid = [&] {
            if (!clear() || !Session::confirm(destination, true)) return false;
            for (auto &row : rows) if (row.checked && !Session::confirm(row.target, true)) return false;
            return true;
        };
        if (!valid()) { error = tr("A selected directory changed or became unavailable.", "Wybrany katalog zmieniony lub niedostępny."); return; }
        file_version_t installed{}, staged{};
        bool published_marks = false;
        std::string mark_error;
        auto publish_marks = [&](const std::string &, int) {
            if (!write_marks) return valid();
            auto result = marks.publish([&](FILE *out) { return DirectoryBookmarks::write_profile(out, job.entries); },
                [&](const std::string &, int fd) { return !fversion(fd, &installed) && valid(); }, mark_error,
                [&](int fd, const std::string &) {
                    DirectoryBookmarks::Bookmarks check;
                    return DirectoryBookmarks::load(fd, check) && check == job.entries;
                });
            published_marks = result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced;
            return published_marks;
        };
        if (write_session) {
            // Stage and decode the session first, then publish bookmarks just
            // before the guarded session rename. Compensate only our own revision.
            auto data = Session::encode(profile);
            auto result = session.publish([&](FILE *out) { return fwrite(data.data(), 1, data.size(), out) == data.size(); },
                publish_marks, job.error, [&](int fd, const std::string &) {
                    Session::Profile check;
                    return !fversion(fd, &staged) && Session::load(fd, check) && Session::encode(check) == data;
                });
            error = std::move(job.error);
            if (result != ProfileSave::Saved && result != ProfileSave::PublishedUnsynced) {
                if (published_marks && result != ProfileSave::Indeterminate) {
                    auto state = marks.snapshot([&](int fd, const std::string &) {
                        file_version_t now{};
                        return !fversion(fd, &now) && Session::same(now, installed);
                    });
                    std::string rollback;
                    if (state != ProfileRead::Loaded || marks.publish([&](FILE *out) {
                            return DirectoryBookmarks::write_profile(out, original);
                        }, {}, rollback) != ProfileSave::Saved) error += tr(" Check bookmark changes.", " Sprawdź zmiany zakładek.");
                }
                return;
            }
            revision.seen = staged;
            if (result == ProfileSave::PublishedUnsynced) {
                revision.outstanding = true;
                revision.pending = staged;
            }
            saved_session = true;
        } else {
            if (!publish_marks({}, -1)) { error = mark_error; return; }
            error.clear();
        }
        if (!mark_error.empty()) error = mark_error;
    }
    job.loaded = true;
}

void SzponterWindow::review_places(const std::string &preferred) {
    if (bookmark_edit_ || !repair_ready() || waiting_ || locations_panel_->is_visible())
        return paste_status(tr("Finish the current operation and retry with Ctrl+Shift+B.", "Zakończ bieżącą operację i ponów przez Ctrl+Shift+B."));
    auto edit = std::make_unique<BookmarkEdit>();
    edit->repair = std::make_shared<Repair>();
    edit->repair->preferred = preferred;
    start_bookmarks(std::move(edit));
}

void SzponterWindow::render_repair(size_t index) {
    auto &panel = *locations_panel_;
    if (repair_->rows.empty()) {
        repair_.reset();
        return paste_status(tr("No bookmarks or saved session locations.", "Brak zakładek lub zapisanych lokalizacji sesji."));
    }
    bool preview = repair_->stage == Repair::Map;
    std::vector<LocalRow> entries;
    size_t count = 0;
    for (auto &row : repair_->rows) {
        auto title = FileOperations::encode_path(row.old.path);
        if (preview) {
            if (row.checked) ++count;
            title = (row.checked ? "[x] " : row.enabled ? "[ ] " : "— ") + title + " → " +
                    FileOperations::encode_path(row.target.path);
        }
        entries.push_back({title, row.label + " · " + row.status, ":folder"});
    }
    panel.title = preview ? tr("Review changes · ", "Przejrzyj zmiany · ") + std::to_string(count) + tr(" selected", " zazn.") :
        tr("Repair places · select a folder or its parent tree", "Napraw miejsca · wybierz katalog lub drzewo nadrzędne");
    panel.retry->set_text(preview ? tr("Toggle", "Przełącz") : tr("Parent tree ↑", "Drzewo wyżej ↑"));
    panel.replace->set_text(preview ? tr("Apply…", "Zastosuj…") : tr("Choose folder…", "Wybierz katalog…"));
    panel.forget->set_text(preview ? tr("Back", "Wstecz") : tr("Reload", "Wczytaj ponownie"));
    panel.rows->set_entries(std::move(entries));
    panel.rows->set_selected(static_cast<int>(index), false);
    panel.set_visible(true);
    set_focus_scope(&panel);
    panel.rows->set_focus();
    panel.update();
}

void SzponterWindow::repair_action(int action) {
    auto plan = repair_;
    auto &panel = *locations_panel_;
    size_t index = panel.rows->selected();
    if (index >= plan->rows.size() || bookmark_edit_ || closing_) return;
    auto &row = plan->rows[index];
    if (action == 2) {
        panel.done->on_click();
        return review_places(row.old.path);
    }
    if (plan->stage == Repair::Survey) {
        if (action == 0) {
            auto parent = row.old.path.substr(0, row.old.path.find_last_of('/'));
            if (parent.empty()) parent = "/";
            if (parent == row.old.path) return;
            Repair::Row tree;
            tree.tree = true;
            tree.old.path = parent;
            tree.label = tr("Tree", "Drzewo");
            tree.status = tr("Map all saved descendants", "Mapuj wszystkie zapisane podkatalogi");
            if (plan->rows.front().tree) plan->rows.front() = std::move(tree);
            else plan->rows.insert(plan->rows.begin(), std::move(tree));
            return render_repair(0);
        }
        plan->root = plan->preferred = row.old.path;
        if (plan->rows.front().tree) plan->rows.erase(plan->rows.begin());
        panel.done->on_click();
        manifest_picker_ = std::make_shared<LocalPicker>(tr("New root for ", "Nowa baza dla ") + FileOperations::encode_path(plan->root),
                                                       false, unavailable_ ? home_dir_ : current_path_, this);
        manifest_picker_->choose_directory().connect([this, plan](const std::string &path, file_version_t id) {
            if (closing_ || bookmark_edit_ || plan->stage != Repair::Survey || !Session::valid(path) || !Session::usable(id))
                return paste_status(tr("Cannot review this directory. Retry with Ctrl+Shift+B.", "Nie można sprawdzić katalogu. Ponów przez Ctrl+Shift+B."));
            plan->destination = {path, id};
            plan->stage = Repair::Map;
            auto edit = std::make_unique<BookmarkEdit>();
            edit->repair = plan;
            start_bookmarks(std::move(edit));
        });
        manifest_picker_->show();
        return;
    }
    if (action == 0) {
        if (row.enabled) row.checked = !row.checked;
        return render_repair(index);
    }
    size_t count = 0, replacements = 0;
    for (auto &item : plan->rows) if (item.checked) {
        ++count;
        if (!item.old.matches(item.target.identity) || !item.target.identity.filesystem) ++replacements;
    }
    if (!count) { panel.title = tr("Toggle at least one available target", "Zaznacz przynajmniej jeden dostępny cel"); panel.update(); return; }
    panel.done->on_click();
    auto message = std::to_string(count) + tr(" selected. ", " zazn. ") + std::to_string(replacements) +
        tr(" new or unverified identities will lose saved child selections.", " nowych lub niezweryfikowanych lokalizacji utraci zapisane zaznaczenia.");
    dialog_->present(replacements ? tr("Accept different directory identities?", "Zaakceptować inne tożsamości katalogów?") : tr("Update moved directories?", "Zaktualizować przeniesione katalogi?"),
                     message, replacements ? tr("Accept and apply", "Akceptuj i zastosuj") : tr("Apply", "Zastosuj"), [this, plan] {
        if (closing_ || bookmark_edit_ || !reserve_repair(plan->revision))
            return paste_status(tr("Session busy or changed. Review again with Ctrl+Shift+B.", "Sesja zajęta lub zmieniona. Ponów przez Ctrl+Shift+B."));
        plan->stage = Repair::Apply;
        auto edit = std::make_unique<BookmarkEdit>();
        edit->repair = plan;
        start_bookmarks(std::move(edit));
    });
}

void SzponterWindow::apply_repair(const Session::Location &before, const Session::Location &after) {
    auto live = location();
    bool changed = false, reopen = false;
    for (size_t i = 0; i < before.history.size() && i < live.history.size(); ++i) {
        auto &old = before.history[i];
        auto &now = after.history[i];
        auto &entry = live.history[i];
        if ((old.path == now.path && old.matches(now.identity)) || entry.path != old.path ||
            !entry.matches(old.identity)) continue;
        if (!old.matches(now.identity) || !now.identity.filesystem) entry.selection.clear();
        static_cast<Session::Directory &>(entry) = now;
        entry.deferred = false;
        changed = true;
        if (i == live.index) reopen = true;
    }
    if (!changed) return;
    if (detached_ || reopen) detached_ = live;
    else {
        history_ = live.history;
        history_index_ = static_cast<int>(live.index);
    }
    navigated();
    if (reopen && !closing_) restore_window(std::move(live), true);
    update();
}

void SzponterWindow::show_locations() {
    if (closing_ || request_ || executor_.active() || waiting_ || editing_name()) return;
    auto saved = location();
    auto &panel = *locations_panel_;
    panel.title = tr("Unavailable locations — saved history", "Niedostępne lokalizacje — zapisana historia");
    panel.retry->set_text(tr("Retry", "Ponów"));
    panel.replace->set_text(tr("Review repairs…", "Przejrzyj naprawy…"));
    panel.forget->set_text(tr("Forget…", "Zapomnij…"));
    panel.indices.clear();
    std::vector<LocalRow> rows;
    for (size_t i = 0; i < saved.history.size(); ++i) {
        const auto &entry = saved.history[i];
        if (!entry.deferred) continue;
        panel.indices.push_back(i);
        auto detail = tr("History #", "Historia nr") + std::to_string(i + 1) + (i == saved.index ? tr(" (current)", " (bieżący)") : "");
        if (!Session::usable(entry.identity)) detail += tr(" · Choose a folder to confirm its identity", " · Wybierz katalog, aby potwierdzić jego tożsamość");
        else detail += " · " + std::to_string(entry.selection.size()) + tr(" selected", " zazn.");
        rows.push_back({FileOperations::encode_path(entry.path), detail, ":folder"});
    }
    if (rows.empty()) return;
    panel.rows->set_entries(std::move(rows));
    panel.rows->set_selected(0);
    panel.set_visible(true);
    set_focus_scope(&panel);
    panel.rows->set_focus();
}

void SzponterWindow::repair_location(bool replace) {
    auto &panel = *locations_panel_;
    size_t row = panel.rows->selected();
    if (closing_ || request_ || row >= panel.indices.size()) return;
    auto saved = location();
    saved.index = panel.indices[row];
    if (saved.index >= saved.history.size() || !saved.history[saved.index].deferred) return;
    panel.done->on_click();
    if (!replace) return restore_window(std::move(saved));
    review_places(saved.history[saved.index].path);
}

void SzponterWindow::forget_location() {
    auto &panel = *locations_panel_;
    size_t row = panel.rows->selected();
    if (closing_ || request_ || row >= panel.indices.size()) return;
    auto saved = location();
    size_t index = panel.indices[row];
    if (index >= saved.history.size() || !saved.history[index].deferred) return;
    panel.done->on_click();
    dialog_->present(tr("Forget this history entry?", "Zapomnieć ten wpis historii?"), FileOperations::encode_path(saved.history[index].path),
                     tr("Forget", "Zapomnij"), [this, saved, index, serial = request_serial_]() mutable {
        if (closing_ || request_ || serial != request_serial_) return;
        saved.history.erase(saved.history.begin() + index);
        if (saved.index && index <= saved.index) --saved.index;
        if (detached_) {
            detached_.reset();
            if (!saved.history.empty()) {
                detached_ = saved;
                navigated();
                return restore_window(std::move(saved), true);
            }
            if (unavailable_ || history_index_ < 0) {
                history_.clear();
                history_index_ = -1;
                navigated();
                return load_directory(current_path_ == home_dir_ ? "/" : resolve_path(home_dir_), Route::Initial);
            }
        } else {
            history_ = std::move(saved.history);
            history_index_ = static_cast<int>(saved.index);
        }
        navigation_state();
        navigated();
        update();
    });
}

void SzponterWindow::restore_window(Session::Location saved, bool startup) {
    const auto &entry = saved.history[saved.index];
    load_directory(entry.path, Route::Restore);
    request_->identity = entry.identity;
    request_->startup = startup;
    request_->opened = true;
    request_->saved = std::move(saved);
}

void SzponterWindow::start(const std::string &initial_path, const file_version_t *expected,
                           const Session::Location *saved, std::map<std::string, file_version_t> selection,
                           const FilePicker::OpenFile *manifest, bool review_publications) {
    if (review_publications) load_history(false);
    if (saved) {
        detached_ = *saved;
        detached_->history[saved->index].deferred = true;
        restore_window(*saved, true);
    }
    else if (initial_path.empty()) load_directory(resolve_path(home_dir_), Route::Initial);
    else {
        // The controller supplies a canonical path, not editable location text.
        load_directory(initial_path);
        request_->launch_selection = std::move(selection);
        if (manifest) request_->launch_manifest = *manifest;
        if (expected) {
            request_->identity = *expected;
            request_->opened = true;
        }
    }
}

void SzponterWindow::setup_xdg_places() {
    const char *env_home = getenv("HOME");
    if (env_home && env_home[0] == '/') {
        home_dir_ = normalize_path(env_home);
    } else if (struct passwd *pw = getpwuid(getuid()); pw && pw->pw_dir && pw->pw_dir[0] == '/') {
        home_dir_ = normalize_path(pw->pw_dir);
    } else {
        home_dir_ = "/";
    }

    const char *xdg_cfg_env = getenv("XDG_CONFIG_HOME");
    std::string config_dir = (xdg_cfg_env && xdg_cfg_env[0] == '/')
        ? normalize_path(xdg_cfg_env)
        : (home_dir_ == "/" ? std::string{"/.config"} : home_dir_ + "/.config");
    const char *data = getenv("XDG_DATA_HOME");
    auto data_home = data && data[0] == '/' ? normalize_path(data) : (home_dir_ == "/" ? "" : home_dir_) + "/.local/share";
    trash_root_ = (data_home == "/" ? "" : data_home) + "/Trash";
    refresh_trashes(true);
    user_dirs_ = std::make_unique<UserDirectories::Monitor>(home_dir_, config_dir);
    if (user_dirs_->fd() >= 0) Application::instance()->watch_fd(user_dirs_->fd(), [this] {
        auto next = user_dirs_->snapshot(templates_path_);
        if (closing_ || next == user_places_) return;
        auto selected = selected_bookmark();
        user_places_ = std::move(next);
        rebuild_places(selected);
    });
}

void SzponterWindow::refresh_trashes(bool initial) {
    auto roots = FileOperations::volume_trashes();
    if (!initial && roots == volume_trashes_) return;
    auto selected = selected_bookmark();
    volume_trashes_ = std::move(roots);
    rebuild_places(selected);
}

std::string SzponterWindow::selected_bookmark() const {
    int index = places_->selected() - static_cast<int>(shortcuts_.size());
    return index >= 0 && static_cast<size_t>(index) < bookmarks_.size() ? bookmarks_[index].path : std::string{};
}

void SzponterWindow::refresh_bookmarks() {
    if (!closing_ && !bookmark_edit_ && !repair_ && !dialog_->is_visible() &&
        !(manifest_picker_ && manifest_picker_->is_visible())) start_bookmarks(std::make_unique<BookmarkEdit>());
}

void SzponterWindow::rebuild_places(const std::string &selected) {
    shortcuts_ = {{tr("Home", "Dom"), home_dir_, ":folder"}, {tr("Trash", "Kosz"), trash_root_ + "/files", ":folder"}};
    for (const auto &[index, path] : user_places_) {
        if (trash_for(path).empty() &&
            std::find(bookmarks_.begin(), bookmarks_.end(), path) == bookmarks_.end())
            shortcuts_.push_back({Message(UserDirectories::specs[index].label, UserDirectories::specs[index].pl), path, ":folder"});
    }
    if (home_dir_ != "/") shortcuts_.push_back({tr("Filesystem", "System plików"), "/", ":folder"});
    for (const auto &root : volume_trashes_) {
        auto label = tr("Trash: ", "Kosz: ") + FileOperations::trash_volume(root);
        if (root.find("/.Trash/") != std::string::npos) label += tr(" (shared site)", " (wspólny)");
        shortcuts_.push_back({label, root + "/files", ":folder"});
    }
    std::vector<LocalRow> place_entries;
    place_entries.reserve(shortcuts_.size() + bookmarks_.size());
    for (const auto &item : shortcuts_) {
        place_entries.push_back({item.label, {}, item.icon});
    }
    for (const auto &entry : bookmarks_) place_entries.push_back({entry.title(), entry.path, {}});
    places_->set_entries(std::move(place_entries), true);
    auto found = std::find(bookmarks_.begin(), bookmarks_.end(), selected);
    if (selected.empty()) return restore_location();
    if (found == bookmarks_.end()) {
        // A removed row must not silently retarget the next Delete key.
        places_->set_selected(-1, false);
        bookmark_state();
        return;
    }
    places_->set_selected(static_cast<int>(shortcuts_.size() + (found - bookmarks_.begin())), false);
    bookmark_state();
}

void SzponterWindow::open_place(int index) {
    bookmark_state();
    if (index < 0) return;
    if (static_cast<size_t>(index) < shortcuts_.size()) {
        const auto &path = shortcuts_[index].path;
        if (request_ || unavailable_ || path != current_path_) {
            // XDG paths are already canonical; preserve literal trailing spaces.
            if (trash_for(path).empty()) load_directory(path);
            else navigate_to(path);
        }
        return;
    }
    size_t row = index - shortcuts_.size();
    if (row >= bookmarks_.size()) return;
    const auto &entry = bookmarks_[row];
    if (entry.state != DirectoryBookmarks::State::Available) return review_places(entry.path);
    load_directory(entry.path, Route::Bookmark);
    request_->identity = entry.identity;
    request_->opened = true;
}

void SzponterWindow::bookmark_state() {
    auto mark = std::find(bookmarks_.begin(), bookmarks_.end(), current_path_);
    bool rebind = mark != bookmarks_.end() && !same_object(mark->identity, directory_);
    pin_->set_text(rebind ? tr("Rebind bookmark  Ctrl+Shift+B", "Powiąż zakładkę  Ctrl+Shift+B") : tr("Pin folder  Ctrl+Shift+D", "Przypnij katalog  Ctrl+Shift+D"));
    pin_->set_enabled(!bookmark_edit_ && !request_ && !unavailable_ && !current_path_.empty() &&
                      (mark == bookmarks_.end() || rebind));
    unpin_->set_enabled(!bookmark_edit_ && !selected_bookmark().empty());
}

void SzponterWindow::edit_bookmark(bool remove) {
    if (bookmark_edit_ || closing_ || (!remove && (request_ || unavailable_))) return;
    auto path = remove ? selected_bookmark() : current_path_;
    if (path.empty()) return;
    auto edit = std::make_unique<BookmarkEdit>();
    auto mark = std::find(bookmarks_.begin(), bookmarks_.end(), path);
    if (mark != bookmarks_.end()) {
        if (!remove && same_object(mark->identity, directory_)) return;
        if (!remove) return review_places(path);
        edit->previous = mark->identity;
        edit->operation = BookmarkOperation::Remove;
    } else edit->operation = BookmarkOperation::Add;
    edit->path = std::move(path);
    edit->displayed = directory_;
    start_bookmarks(std::move(edit));
}

void SzponterWindow::start_bookmarks(std::unique_ptr<BookmarkEdit> edit) {
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (!rc) {
        rc = pthread_attr_setstacksize(&attr, 512 * 1024);
        if (!rc) rc = pthread_create(&edit->thread, &attr, BookmarkEdit::run, edit.get());
        pthread_attr_destroy(&attr);
    }
    if (rc) {
        if (edit->repair && edit->repair->stage == Repair::Apply) finish_repair(nullptr, nullptr);
        return paste_status(tr("Cannot start bookmark update.", "Nie można rozpocząć aktualizacji zakładek."));
    }
    bookmark_edit_ = std::move(edit);
    bookmark_state();
    bookmark_timer_ = Application::instance()->set_interval(60, [this] {
        if (!bookmark_edit_->done) return;
        Application::instance()->cancel_timer(bookmark_timer_);
        bookmark_timer_ = 0;
        auto completed = std::move(bookmark_edit_);
        pthread_join(completed->thread, nullptr);
        auto plan = completed->repair;
        if (completed->loaded && completed->entries != bookmarks_) {
            auto selected = selected_bookmark();
            if (plan && plan->stage == Repair::Apply)
                for (auto &row : plan->rows) if (row.bookmark && row.checked && row.old.path == selected) {
                    selected = row.target.path;
                    break;
                }
            bookmarks_ = std::move(completed->entries);
            rebuild_places(selected);
        }
        bookmark_state();
        if (plan && plan->stage == Repair::Apply) {
            finish_repair(plan->saved_session ? &plan->revision : nullptr,
                          plan->saved_session ? &plan->profile.workspace : nullptr);
            if (completed->notice.empty()) paste_status(tr("Selected locations repaired.", "Naprawiono wybrane lokalizacje."));
        } else if (plan && completed->notice.empty() && !closing_ && !dialog_->is_visible()) {
            repair_ = plan;
            size_t index = 0;
            while (index < plan->rows.size() && plan->rows[index].old.path != plan->preferred) ++index;
            render_repair(index < plan->rows.size() ? index : 0);
        }
        if (!completed->notice.empty()) paste_status(completed->notice);
    });
}

std::string SzponterWindow::trash_for(const std::string &path) const {
    if (path.size() <= 6 || path.compare(path.size() - 6, 6, "/files")) return {};
    auto root = path.substr(0, path.size() - 6);
    if (root == trash_root_ || !FileOperations::trash_volume(root).empty()) return root;
    return {};
}

std::string SzponterWindow::expand_user_path(const std::string &raw) const {
    std::string trimmed = trim(raw);
    if (trimmed.empty()) return home_dir_;
    if (trimmed == "~") return home_dir_;
    if (trimmed.rfind("~/", 0) == 0) {
        std::string base = home_dir_ == "/" ? std::string{} : home_dir_;
        return normalize_path(base + "/" + trimmed.substr(2));
    }
    return normalize_path(trimmed);
}

void SzponterWindow::navigate_to(const std::string &path) {
    if (auto root = trash_for(path); !root.empty() && path != current_path_) {
        if (waiting_ || request_) return restore_location();
        cancel_open();
        // A running batch already owns the executor. Scan an existing Trash
        // through the normal validated navigation path instead of creating it.
        if (executor_.active()) return load_directory(path);
        return start_operation({Operation::OpenTrash, {}, root}, [this, path](auto result, auto, bool current) {
            if (result.trash_recovery) {
                restore_location();
                return show_report(std::move(result));
            }
            if (!result.ok) {
                restore_location();
                return paste_status(tr("Cannot open Trash: ", "Nie można otworzyć kosza: ") + result.detail);
            }
            if (current) load_directory(path);
        });
    }
    // A volume shortcut must be validated at its exact mount path, even if
    // a component was replaced by a symlink since discovery.
    load_directory(trash_for(path).empty() ? resolve_path(path) : path);
}

bool SzponterWindow::protected_path(const std::string &path) const {
    return path == trash_root_ || path.rfind(trash_root_ + "/", 0) == 0 || FileOperations::reserved_trash_path(path);
}

std::string SzponterWindow::resolve_path(const std::string &path) const {
    std::string next = expand_user_path(path);
    if (next.front() != '/') {
        std::string base = current_path_.empty() ? home_dir_ : current_path_;
        next = normalize_path((base == "/" ? std::string{} : base) + "/" + next);
    }
    if (char *resolved = realpath(next.c_str(), nullptr)) {
        next = normalize_path(resolved);
        free(resolved);
    }
    return next;
}

bool SzponterWindow::prepare_drag_selection(std::vector<FileOperations::Source> &sources,
                                            Message &error) const {
    if (selected_.empty()) {
        error = tr("Select a file or folder to drag.", "Wybierz plik lub katalog do przeciągnięcia.");
        return false;
    }
    std::set<std::tuple<unsigned long, unsigned long, unsigned long>> identities;
    sources.reserve(selected_.size());
    for (const auto &[path, selected_version] : selected_) {
        if (protected_path(path)) {
            error = tr("Cannot drag an item from Trash.", "Nie można przeciągać z kosza.");
            return false;
        }
        struct stat st{};
        if (lstat(path.c_str(), &st) || S_ISLNK(st.st_mode) ||
            (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))) {
            error = tr("Select available files and folders to drag.", "Wybierz dostępne pliki i katalogi.");
            return false;
        }
        file_version_t version{};
        if (szpont_lversion(path.c_str(), &version) || !same_object(selected_version, version)) {
            error = tr("Selection unavailable or replaced: ", "Zaznaczenie niedostępne lub podmienione: ") + path.substr(path.find_last_of('/') + 1);
            return false;
        }
        if (!identities.emplace(version.filesystem, version.inode, version.generation).second) {
            error = tr("Invalid or repeated drag source.", "Błędne lub powtórzone źródło.");
            return false;
        }
        sources.push_back({path, version});
    }
    for (size_t i = 0; i < sources.size(); ++i) {
        for (size_t j = i + 1; j < sources.size(); ++j) {
            const auto &a = sources[i].path;
            const auto &b = sources[j].path;
            if ((b.size() > a.size() && b.rfind(a + "/", 0) == 0) ||
                (a.size() > b.size() && a.rfind(b + "/", 0) == 0)) {
                error = tr("Cannot drag nested sources.", "Nie można przeciągać zagnieżdżonych źródeł.");
                return false;
            }
        }
    }
    return true;
}

void SzponterWindow::visit(int direction) {
    int index = (request_ && request_->route == Route::History ? request_->index : history_index_) + direction;
    if (index < 0 || index >= static_cast<int>(history_.size())) return;
    load_directory(history_[index].path, Route::History, index);
    request_->identity = history_[index].identity;
    request_->opened = true;
}

void SzponterWindow::go_up() {
    const auto &base = request_ && request_->route == Route::Parent ? request_->target : current_path_;
    if (base.empty() || base == "/") return;
    load_directory(normalize_path(base.substr(0, base.find_last_of('/'))), Route::Parent);
}

void SzponterWindow::navigation_state() {
    bookmark_state();
    int index = request_ && request_->route == Route::History ? request_->index : history_index_;
    back_->set_enabled(index > 0);
    forward_->set_enabled(index + 1 < static_cast<int>(history_.size()));
    up_->set_enabled(!current_path_.empty() && current_path_ != "/");
}

static uint32_t fold_letter(uint32_t cp) {
    switch (cp) {
        case U'Ą': case U'Ć': case U'Ę': case U'Ł': case U'Ń':
        case U'Ś': case U'Ź': case U'Ż': return cp + 1;
        case U'Ó': return U'ó';
        default: return towlower(cp);
    }
}

// Leave two weights between base letters for Polish accents (z, ź, ż).
static uint32_t letter_weight(uint32_t cp) {
    switch (cp) {
        case U'ą': return 'a' * 3 + 1;
        case U'ć': return 'c' * 3 + 1;
        case U'ę': return 'e' * 3 + 1;
        case U'ł': return 'l' * 3 + 1;
        case U'ń': return 'n' * 3 + 1;
        case U'ó': return 'o' * 3 + 1;
        case U'ś': return 's' * 3 + 1;
        case U'ź': return 'z' * 3 + 1;
        case U'ż': return 'z' * 3 + 2;
        default: return cp * 3;
    }
}

static std::vector<uint32_t> name_key(const std::string &name) {
    std::vector<uint32_t> key;
    key.reserve(name.size());
    for (size_t i = 0; i < name.size();) {
        if (name[i] < '0' || name[i] > '9') {
            key.push_back(letter_weight(fold_letter(StringUtils::decode_utf8(name, i))));
            continue;
        }
        // Significant length then digits: no integer overflow even for long runs.
        while (i < name.size() && name[i] == '0') ++i;
        size_t start = i;
        while (i < name.size() && name[i] >= '0' && name[i] <= '9') ++i;
        key.push_back('0' * 3);
        key.push_back(i - start);
        key.insert(key.end(), name.begin() + start, name.begin() + i);
    }
    return key;
}

struct SzponterWindow::SortJob {
    SortOrder order;
    std::vector<FileItem> entries;
    std::atomic<bool> cancelled{}, done{};
    pthread_t thread{};
    bool started{};

    ~SortJob() {
        cancelled = true;
        if (started) pthread_join(thread, nullptr);
    }

    void sort() {
        const size_t n = entries.size();
        std::vector<std::vector<uint32_t>> keys;
        keys.reserve(n);
        std::vector<size_t> indices(n), scratch(n);
        for (size_t i = 0; i < n; ++i) {
            if (cancelled) return;
            keys.push_back(name_key(entries[i].name));
            indices[i] = i;
        }
        auto before = [&](size_t i, size_t j) {
            if ((entries[i].type == FileType::Directory) != (entries[j].type == FileType::Directory))
                return entries[i].type == FileType::Directory;
            if (order.descending) std::swap(i, j);
            const auto &a = entries[i], &b = entries[j];
            switch (order.by) {
                case SortBy::Size: if (a.size != b.size) return a.size < b.size; break;
                case SortBy::Modified:
                    if (a.modified.tv_sec != b.modified.tv_sec) return a.modified.tv_sec < b.modified.tv_sec;
                    if (a.modified.tv_nsec != b.modified.tv_nsec) return a.modified.tv_nsec < b.modified.tv_nsec;
                    break;
                case SortBy::Type: if (a.type != b.type) return a.type < b.type; break;
                case SortBy::Name: break;
            }
            return std::tie(keys[i], a.name, a.full_path) < std::tie(keys[j], b.name, b.full_path);
        };
        // Merge indices so cancellation never leaves a partially moved snapshot.
        for (size_t width = 1; width < n; width *= 2) {
            for (size_t base = 0; base < n; base += 2 * width) {
                size_t mid = std::min(n, base + width), end = std::min(n, mid + width);
                size_t left = base, right = mid;
                for (size_t k = base; k < end; ++k) {
                    if (cancelled) return;
                    bool take_left = right == end || (left < mid && before(indices[left], indices[right]));
                    scratch[k] = indices[take_left ? left++ : right++];
                }
            }
            indices.swap(scratch);
        }
        std::vector<FileItem> sorted;
        sorted.reserve(n);
        for (auto index : indices) sorted.push_back(std::move(entries[index]));
        entries.swap(sorted);
    }

    static void *run(void *data) {
        auto &job = *static_cast<SortJob *>(data);
        job.sort();
        job.done = true;
        return nullptr;
    }
};

struct SzponterWindow::Scan {
    std::unique_ptr<SortJob> sorting;
    SortOrder order;
    std::string target;
    std::string trash;
    unsigned long generation{}, navigation{};
    DIR *dir{};
    std::vector<FileItem> entries;
    file_version_t version{};
    int error{};
    bool skipped{};

    Scan() = default; // Snapshot of published recursive matches.
    Scan(const std::string &path, std::string root, bool nofollow = false, int parent = AT_FDCWD,
         const FileOperations::Request *tree = nullptr)
        : target(path), trash(std::move(root)) {
        if (nofollow || tree) {
            auto leaf = parent == AT_FDCWD ? target : target.substr(target.find_last_of('/') + 1);
            int fd = tree ? FileOperations::open_directory_tree(*tree) :
                            openat(parent, leaf.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0) { error = errno; return; }
            dir = fdopendir(fd);
            if (!dir) { error = errno; ::close(fd); return; }
        } else {
            do { dir = opendir(target.c_str()); } while (!dir && errno == EINTR);
        }
        if (!dir) error = errno;
        else error = Session::identify(dirfd(dir), version);
        if (!error && !trash.empty()) error = FileOperations::validate_trash(trash, version).error;
    }
    ~Scan() { if (dir) closedir(dir); }

    // The folder can change while the worker is ordering the snapshot.
    void validate() {
        if (error) return;
        if (version.filesystem) {
            file_version_t after{};
            if (!directory_version(target, after)) error = errno;
            else if (!same_object(version, after)) error = ENOENT;
            else if (!same_version(version, after)) error = EAGAIN;
            else if (!trash.empty()) error = FileOperations::validate_trash(trash, after).error;
        } else if (!directory_matches(target, version)) error = ENOENT;
    }

    bool next(bool searching = false, bool hidden = true) {
        if (error) return false;
        errno = 0;
        auto *entry = readdir(dir);
        if (!entry) {
            if (errno == EINTR) return true;
            error = errno;
            if (closedir(dir) && !error) error = errno;
            dir = nullptr;
            if (searching) validate();
            return false;
        }
        std::string name(entry->d_name);
        if (name.empty() || name == "." || name == ".." || (!hidden && name.front() == '.')) return true;
        std::string full = target == "/" ? target + name : target + "/" + name;
        struct stat lst {};
        int rc;
        do { rc = lstat(full.c_str(), &lst); } while (rc && errno == EINTR);
        if (rc && searching) { skipped = true; return true; }
        if (rc && errno == ENOENT) return true;
        if (rc) { error = errno; return false; }
        if (searching && !S_ISDIR(lst.st_mode) && !S_ISREG(lst.st_mode)) return true;

        file_version_t id{};
        if (szpont_lversion(full.c_str(), &id)) {
            if (searching && errno != ENOTSUP && errno != ENOSYS) { skipped = true; return true; }
            if (errno == ENOENT) return true;
            if (errno != ENOTSUP && errno != ENOSYS) {
                error = errno; return false;
            }
            id.inode = lst.st_ino;
            id.generation = lst.st_dev;
        }

        bool is_sym = S_ISLNK(lst.st_mode);
        bool broken = false;
        struct stat eff = lst;
        if (is_sym) {
            struct stat tst {};
            if (stat(full.c_str(), &tst) == 0) eff = tst;
            else broken = true;
        }
        FileType ftype = broken ? FileType::Other : file_type(name, eff.st_mode);
        entries.push_back({name, full, ftype, eff.st_mode, static_cast<size_t>(eff.st_size),
                          !name.empty() && name.front() == '.', is_sym, broken, id});
        entries.back().modified = eff.st_mtim;
        entries.back().parent = version;
        if (is_sym && !broken) {
            entries.back().target_device = eff.st_dev;
            entries.back().target_inode = eff.st_ino;
            char path[PATH_MAX];
            if (S_ISREG(eff.st_mode) && realpath(full.c_str(), path))
                szpont_lversion(path, &entries.back().target_version);
        }
        if (!trash.empty() && id.filesystem == version.filesystem)
            entries.back().restore = FileOperations::restore_target(trash, name, version.filesystem);
        return true;
    }
};

// Scalar offsets also identify the same source byte across both legacy pages.
struct Occurrence {
    size_t offset, line, column, nano_column;
    std::string excerpt, encoding;

    void select(FileItem &item) const {
        item.match_line = line;
        item.match_column = column;
        item.nano_column = nano_column;
        item.excerpt = excerpt;
        item.match_encoding = encoding;
    }
};

struct OccurrencePage {
    static constexpr size_t limit = 24;
    std::vector<Occurrence> hits;
    bool more{};

    void merge(OccurrencePage other, bool back, size_t capacity = limit) {
        more |= other.more;
        for (auto &hit : other.hits) {
            auto it = std::lower_bound(hits.begin(), hits.end(), hit.offset,
                [](const Occurrence &a, size_t offset) { return a.offset < offset; });
            hits.insert(it, std::move(hit));
        }
        if (hits.size() > capacity) {
            more = true;
            if (back) hits.erase(hits.begin(), hits.end() - capacity);
            else hits.resize(capacity);
        }
    }
};

// A single producer owns the traversal. Once published, a slot belongs to
// the UI and is never touched again by the worker, even on cancellation.
struct SzponterWindow::Search {
    std::shared_ptr<const DocumentCriteria> criteria;
    static constexpr size_t limit = 1024, max_depth = 32, max_query = SavedSearches::max_query;
    static constexpr size_t max_document = 64 * 1024 * 1024, context = 12, preview = 80;
    FileItem hits[limit];
    std::atomic<size_t> published{};
    std::atomic<bool> cancelled{}, done{};
    pthread_t thread{};
    unsigned long generation{};
    std::string root, trash;
    std::vector<uint32_t> query;
    std::vector<size_t> prefix;
    file_version_t identity{};
    bool hidden{}, incomplete{}, started{}, contents{}, exact{};
    std::optional<FilePicker::OpenFile> source;
    std::optional<FilePicker::SaveTarget> destination;
    std::shared_ptr<const DocumentManifest::ExportPlan> plan;
    std::shared_ptr<DocumentManifest::ExportPlan> draft;
    std::vector<bool> included;
    bool exporting{}, exporting_positions{};
    int save_error{};
    std::vector<DocumentManifest::Record> paths;
    std::optional<DocumentManifest::File> position_source;
    std::map<std::string, std::shared_ptr<const OccurrencePage>> matches;
    std::vector<FileItem> documents;
    std::vector<Message> failures;
    Message message;
    bool recheck{}, sync_failed{}, relative_export{}, pending_export{};
    std::optional<DocumentManifest::RecoveryAction> recovery;
    DocumentManifest::Intent intent;
    DocumentManifest::Placement placement{DocumentManifest::Placement::Conflict};
    bool relative_import{};
    bool reviewing_positions{}, source_changed{}, opening_positions{}, choose_position_app{}, collection_relative{};
    file_version_t import_base{};
    std::shared_ptr<FileOperations::ManifestTransfer> transfer;
    std::map<size_t, DocumentManifest::File> previous_positions;
    std::map<size_t, DocumentManifest::File> replacements;
    std::vector<std::string> original_paths;
    std::vector<size_t> failed_records;
    bool move_manifest{}, transferred{};
    std::atomic_flag commit_gate = ATOMIC_FLAG_INIT;

    bool matches_replacement(const DocumentManifest::Record &record) const {
        auto found = replacements.find(record.ordinal);
        if (found == replacements.end()) return true;
        const auto &picked = found->second;
        return record.file.path == picked.path && same_object(record.file.parent, picked.parent) &&
               same_version(record.file.version, picked.version) && !same_object(picked.version, source->version);
    }

    // A recheck may refresh the preview but never its baseline. In particular,
    // remember even legacy records whose coordinates failed validation.
    void bind_position(FileItem &item, const DocumentManifest::Record &record) {
        item.record = record.ordinal;
        item.match_line = record.line;
        item.match_column = record.column;
        item.match_encoding = record.encoding;
        item.automatic_position = record.expected.filesystem && record.encoding.empty();
        item.position_expected = record.expected;
        auto old = previous_positions.try_emplace(record.ordinal, record.file).first;
        auto parent = old->second.parent;
        if (!item.position_expected.filesystem) item.position_expected = old->second.version;
        if (transfer) {
            auto reviewed = transfer->reviewed.find(record.ordinal);
            if (reviewed != transfer->reviewed.end()) {
                const auto &approval = reviewed->second;
                item.position_expected = approval.version;
                parent = approval.parent;
                item.match_encoding = approval.encoding;
                item.automatic_position = approval.encoding.empty();
            }
        }
        item.needs_review |= !same_version(item.position_expected, item.version) || !same_object(parent, item.parent);
        item.needs_review |= replacements.count(record.ordinal) != 0;
    }

    void process_manifest() {
        namespace M = DocumentManifest;
        if (recovery) {
            M::ManifestJournal journal;
            save_error = journal.open_record(false);
            if (save_error) return;
            if (*recovery == M::RecoveryAction::Inspect) {
                placement = journal.placement();
                intent = journal.entry;
            } else if (!M::matches(intent.ticket, journal.entry.ticket) || intent.encode() != journal.entry.encode()) {
                save_error = EAGAIN;
            } else if (!commit_gate.test_and_set()) {
                save_error = journal.finish(*recovery);
            }
            return;
        }
        if (destination) return publish_manifest();
        if (source) {
            if (int rc = M::load(*source, paths, message)) {
                if (message.empty()) message = tr("Cannot read document list: ", "Nie można odczytać listy dokumentów: ") + error_text(rc);
                return;
            }
            if (M::positioned(source->path)) {
                position_source = source;
                relative_import = !transfer && paths.front().file.path.front() != '/';
                for (auto &record : paths) {
                    original_paths.push_back(record.file.path);
                    // Keep the literal report separate from the picker snapshot.
                    // Each retry resolves the latter through the same root checks.
                    if (auto it = replacements.find(record.ordinal); it != replacements.end())
                        record.file.path = it->second.path;
                    else if (transfer && transfer->reviewed.count(record.ordinal))
                        record.file.path = transfer->reviewed.at(record.ordinal).path;
                }
            }
        }
        auto prepared = std::make_shared<M::ExportPlan>();
        auto &base = prepared->base;
        if (transfer) {
            const auto &folder = transfer->base;
            if (!base.prepare(folder.path.c_str(), true) || base.path() != folder.path ||
                !(reviewing_positions ? same_object(folder.version, base.version()) : same_version(folder.version, base.version()))) {
                message = tr("Source folder changed or linked. Choose again.", "Katalog źródłowy zmieniony lub dowiązany. Wybierz ponownie.");
                return;
            }
            if (reviewing_positions) transfer->base.version = base.version();
            for (auto &record : paths) {
                if (cancelled) return;
                auto reviewed = transfer->reviewed.find(record.ordinal);
                if (!transfer->reviewed.empty() && reviewed == transfer->reviewed.end()) continue;
                auto &file = record.file;
                auto relative = file.path;
                if (base.contains(relative)) relative.erase(0, folder.path.size() + (folder.path != "/"));
                auto literal = file.path;
                struct stat st{};
                if (!base.snapshot(relative, file.path, file.parent, file.version) ||
                    !matches_replacement(record) ||
                    FileOperations::reserved_trash_path(file.path) || file.path.rfind(trash + "/", 0) == 0 ||
                    same_object(file.version, source->version) ||
                    (record.line && (lstat(file.path.c_str(), &st) || !S_ISREG(st.st_mode) || !M::current(file)))) {
                    auto issue = tr("Record ", "Wpis ") + std::to_string(record.ordinal) + tr(": outside base, linked, protected or unavailable", ": poza bazą, dowiązany, chroniony lub niedostępny");
                    if (!position_source) { message = issue; return; }
                    failed_records.push_back(record.ordinal);
                    failures.push_back(issue + ": " + FileOperations::encode_path(literal));
                    continue;
                }
                if (position_source) {
                    auto name = file.path.substr(file.path.rfind('/') + 1);
                    FileItem item{name, file.path, file_type(name, st.st_mode), st.st_mode, size_t(st.st_size)};
                    item.modified = st.st_mtim;
                    item.version = file.version;
                    item.parent = file.parent;
                    bind_position(item, record);
                    documents.push_back(std::move(item));
                }
            }
            if (position_source) {
                validate_positions();
                if (cancelled) return;
            }
            if (!base.current() || !M::current(*source)) message = tr("List or source folder changed. Choose again.", "Lista lub katalog źródłowy zmieniony. Wybierz ponownie.");
            return;
        }
        if (!position_source) relative_import = source && paths.front().file.path.front() != '/';
        const bool relative = relative_import;
        const auto &expected_base = import_base.filesystem ? import_base : identity;
        const bool project = exporting && !exporting_positions;
        const bool absolute_project = (project || transferred) && !relative_export;
        prepared->positions = exporting_positions;
        prepared->relative = relative_export;
        if ((relative || exporting) && (!base.prepare(absolute_project ? "/" : root.c_str(), relative || relative_export) ||
            (!absolute_project && (!same_object(expected_base, base.version()) || base.path() != root)))) {
            message = tr("Base folder changed or linked. Choose again.", "Katalog bazowy zmieniony lub dowiązany. Wybierz ponownie.");
            return;
        }
        std::vector<M::Record> output;
        std::vector<FileItem> ready_positions;
        std::set<std::string> seen;
        for (auto &record : paths) {
            if (cancelled) return;
            if (record.line && !record.ordinal) record.ordinal = size_t(&record - paths.data()) + 1;
            auto &file = record.file;
            auto &path = file.path;
            if (!record.line && !seen.insert(path).second) continue;
            auto reject = [&](const Message &reason) {
                bool escape = !Utf8::valid(path) || path.find_first_of("\r\n\t") != std::string::npos;
                auto label = record.ordinal ? tr("Record ", "Wpis ") + std::to_string(record.ordinal) + ": " : Message{};
                failed_records.push_back(record.ordinal);
                failures.push_back(label + reason + ": " + (escape ? FileOperations::encode_path(path) : path));
            };
            if (relative) {
                std::string absolute;
                if (replacements.count(record.ordinal) && base.contains(path)) path.erase(0, root.size() + (root != "/"));
                if (!base.snapshot(path, absolute, file.parent, file.version)) {
                    reject(tr("Invalid, linked or unavailable path under base folder", "Błędna, dowiązana lub niedostępna ścieżka pod bazą"));
                    continue;
                }
                path = std::move(absolute);
            }
            if (!M::valid(path) || path == trash || path.rfind(trash + "/", 0) == 0 || FileOperations::reserved_trash_path(path)) {
                reject(tr("Invalid or protected path", "Błędna lub chroniona ścieżka"));
                continue;
            }
            if (relative_export && !base.contains(path)) {
                reject(tr("Outside collection folder — use absolute paths", "Poza katalogiem kolekcji — użyj ścieżek bezwzględnych"));
                continue;
            }
            if (project || transferred) {
                if (!prepared->verify(record, base)) {
                    reject(tr("Replaced, linked or unsupported entry", "Wpis podmieniony, dowiązany lub nieobsługiwany"));
                } else if (access(path.c_str(), record.directory ? R_OK | X_OK : R_OK)) {
                    reject(error_text(errno));
                } else output.push_back(record);
                continue;
            }
            struct stat st{};
            bool changed = false;
            if (((!exporting && source) || record.line) && !relative) {
                file_version_t old_parent = file.parent;
                if (szpont_lversion(path.c_str(), &file.version) || !directory_version(M::folder(path), file.parent)) {
                    reject(error_text(errno));
                    continue;
                }
                changed = old_parent.filesystem && !same_object(old_parent, file.parent);
            }
            changed |= record.expected.filesystem && !same_version(record.expected, file.version);
            if (!matches_replacement(record)) {
                reject(tr("Replacement changed or aliases the report", "Zamiennik zmienił się lub wskazuje raport"));
                continue;
            }
            if (lstat(path.c_str(), &st) || access(path.c_str(), R_OK)) {
                reject(error_text(errno));
                continue;
            }
            auto name = path.substr(path.rfind('/') + 1);
            FileItem item{name, path, file_type(name, st.st_mode), st.st_mode, size_t(st.st_size)};
            item.modified = st.st_mtim;
            item.parent = file.parent;
            item.version = file.version;
            char resolved[PATH_MAX];
            const bool directory = !record.line && S_ISDIR(st.st_mode);
            if ((!directory && !S_ISREG(st.st_mode)) || !realpath(path.c_str(), resolved) || path != resolved ||
                !M::current(file)) {
                reject(tr("Changed, linked or unsupported document", "Dokument zmieniony, dowiązany lub nieobsługiwany"));
                continue;
            }
            auto mime = directory || record.line ? std::string{} : document_mime(item);
            if ((!directory && !record.line && mime.empty()) || !M::current(file)) {
                reject(tr("Changed, linked or unsupported document", "Dokument zmieniony, dowiązany lub nieobsługiwany"));
                continue;
            }
            if (!exporting || (exporting_positions && (changed || opening_positions))) {
                if (exporting && matches.count(path)) {
                    reject(tr("Search matches changed. Search this file again.", "Trafienia zmieniły się. Przeszukaj ten plik ponownie."));
                    continue;
                }
                item.needs_review = changed;
                if (record.line) bind_position(item, record);
                documents.push_back(std::move(item));
                continue;
            }
            auto found = matches.find(path);
            auto retain = [&](M::Record hit) {
                output.push_back(std::move(hit));
                if (!exporting_positions) return;
                const auto &saved = output.back();
                auto row = item;
                row.occurrences.reset();
                bind_position(row, saved);
                ready_positions.push_back(std::move(row));
            };
            if (found == matches.end()) retain(record);
            else {
                auto page = found->second;
                if (page->more) {
                    // Replay a dense result once, without building preview strings.
                    if (query.empty() || !content_matches(AT_FDCWD, item)) {
                        reject(tr("Cannot verify search matches", "Nie można sprawdzić trafień"));
                        continue;
                    }
                    page = item.occurrences;
                }
                if (page->more || page->hits.size() > M::max_paths - output.size()) {
                    message = tr("More than 4096 matches. Narrow the search.", "Ponad 4096 trafień. Zawęź wyszukiwanie.");
                    return;
                }
                // Every expanded hit is an independent report record, even
                // when two legacy readings have the same editor coordinates.
                for (const auto &hit : page->hits)
                    retain({file, hit.line, hit.column, output.size() + 1, false, hit.encoding, record.expected});
            }
            if (output.size() > M::max_paths) { message = tr("More than 4096 records.", "Ponad 4096 wpisów."); return; }
        }
        if (exporting_positions && documents.size() + output.size() > M::max_paths) {
            message = tr("More than 4096 matches. Narrow the search.", "Ponad 4096 trafień. Zawęź wyszukiwanie.");
            return;
        }
        if ((!documents.empty() || (exporting_positions && !failures.empty())) &&
            (exporting_positions || position_source || recheck || opening_positions)) {
            if (exporting_positions) {
                // Merge ready and changed records in original order for selective approval.
                for (auto &row : ready_positions) documents.push_back(std::move(row));
                std::stable_sort(documents.begin(), documents.end(), [](const auto &a, const auto &b) { return a.record < b.record; });
            }
            validate_positions();
        }
        if (opening_positions) {
            reviewing_positions = true;
            return;
        }
        if ((source && !M::current(*source)) || (position_source && !M::current(*position_source)) || !base.current())
            message = tr("Document list or base folder changed. Choose again.", "Lista lub baza zmieniona. Wybierz ponownie.");
        if (!exporting || !message.empty() || cancelled) return;
        prepared->files = std::move(output);
        prepared->source = position_source;
        if (exporting_positions && !transferred && (!documents.empty() || !failures.empty())) {
            draft = std::move(prepared);
            reviewing_positions = true;
            return;
        }
        if (project || transferred) {
            draft = std::move(prepared);
            return;
        }
        if (!failures.empty()) return;
        if (int rc = prepared->encode()) {
            message = rc == EFBIG ? tr("List exceeds 512 KiB. Select fewer matches.", "Lista przekracza 512 KiB. Wybierz mniej trafień.") :
                                    tr("Invalid document list.", "Nieprawidłowa lista dokumentów.");
            return;
        }
        plan = std::move(prepared);
    }

    void publish_manifest() {
        bool published = false;
        std::string changed;
        int rc = DocumentManifest::save(*destination, *plan, published, pending_export, commit_gate, changed,
                                       [this] { return !criteria || criteria->current(); });
        if (rc == ECANCELED) { cancelled = true; return; }
        save_error = rc;
        source_changed = !changed.empty();
        sync_failed = published && rc;
        if (sync_failed && !pending_export) message = tr("Published. Check export journal cleanup: ", "Opublikowano. Sprawdź sprzątanie dziennika eksportu: ");
        else if (sync_failed) message = tr("List published, but directory sync failed: ", "Lista opublikowana, błąd synchronizacji katalogu: ");
        else if (pending_export && rc == EBUSY) message = tr("Resolve the previous export before saving: ", "Przed zapisem rozstrzygnij poprzedni eksport: ");
        else if (!changed.empty()) message = tr("Source changed: ", "Źródło zmienione: ") + FileOperations::encode_path(changed) + "\n";
        else if (rc == EAGAIN || rc == EEXIST) message = tr("Document or destination changed. Choose again: ", "Dokument lub cel zmieniony. Wybierz ponownie: ");
        else if (rc == EFBIG) message = tr("List exceeds 512 KiB. Select fewer matches: ", "Lista przekracza 512 KiB. Wybierz mniej trafień: ");
        else if (rc) message = tr("Cannot save document list: ", "Nie można zapisać listy dokumentów: ");
        else message = message_text(plan->positions
            ? tr("Saved %1 positions to %2", "Zapisano pozycje (%1) w %2")
            : tr("Saved %1 entries to %2", "Zapisano wpisy (%1) w %2"),
            std::to_string(plan->files.size()), destination->path);
        if (rc) message += error_text(rc);
    }

    ~Search() {
        cancelled = true;
        if (started) pthread_join(thread, nullptr);
    }

    uint32_t fold(uint32_t cp) const {
        return exact ? cp : fold_letter(cp);
    }

    // KMP state is a code-point count, independent of read boundaries.
    size_t advance(size_t matched, uint32_t cp) const {
        cp = fold(cp);
        while (matched && query[matched] != cp) matched = prefix[matched - 1];
        return matched + (query[matched] == cp);
    }

    void prepare(const std::string &text) {
        query = StringUtils::to_codepoints(text);
        prefix.resize(query.size());
        for (size_t i = 0; i < query.size(); ++i) {
            query[i] = fold(query[i]);
            if (i) prefix[i] = advance(prefix[i - 1], query[i]);
        }
    }

    bool name_matches(const std::string &name) const {
        size_t matched = 0;
        for (size_t i = 0; i < name.size();) {
            matched = advance(matched, StringUtils::decode_utf8(name, i));
            if (matched == query.size()) return true;
        }
        return false;
    }

    size_t boundary{};
    const std::atomic<bool> *launch_cancelled{};
    bool positions_only() const { return exporting || launch_cancelled; }
    bool backwards{};
    std::optional<FileItem> page_item;

    enum class ScanResult { Valid, Invalid, RetryLegacy, Interrupted };

    template<class Emit>
    ScanResult decode(int fd, size_t size, const SzpontDesktop::LegacyText::CodePage *page, Emit emit,
                      std::string *detected = nullptr, std::string_view requested = {}) {
        DocumentDecoder decoder(page, requested);
        size_t remaining = size;
        while (remaining && !cancelled) {
            if (launch_cancelled && *launch_cancelled) return ScanResult::Interrupted;
            ssize_t n = pread(fd, decoder.data(), std::min(remaining, decoder.block_size), size - remaining);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { incomplete = true; return ScanResult::Interrupted; }
            remaining -= n;
            if (!decoder.consume(n, !remaining, [&](uint32_t cp) {
                emit(cp, decoder);
                return true;
            })) return decoder.may_retry_legacy() ? ScanResult::RetryLegacy : ScanResult::Invalid;
        }
        if (!size && !decoder.consume(0, true, [](uint32_t) { return true; })) return ScanResult::Invalid;
        if (detected) *detected = decoder.encoding();
        return cancelled ? ScanResult::Interrupted : ScanResult::Valid;
    }

    // Sort only indices: duplicate and out-of-order records keep their original
    // rows. Decode each interpretation once per document, even for thousands of positions.
    void validate_positions() {
        namespace Legacy = SzpontDesktop::LegacyText;
        using Point = std::pair<size_t, size_t>;
        auto point = [&](size_t i) { return Point{documents[i].match_line, documents[i].match_column}; };
        using Key = std::tuple<std::string, std::string, unsigned long, unsigned long, unsigned long, unsigned long,
                               unsigned long, unsigned long, unsigned long>;
        std::map<Key, std::vector<size_t>> groups;
        struct Position { size_t nano; std::string context; };
        using Positions = std::map<size_t, Position>;
        struct Reading { std::string encoding; Positions positions; };
        std::vector<std::vector<FileItem>> verified(documents.size());
        for (size_t i = 0; i < documents.size(); ++i) {
            const auto &d = documents[i];
            const auto &v = d.version, &p = d.parent;
            groups[{d.full_path, d.match_encoding, v.filesystem, v.inode, v.generation, v.changes,
                    p.filesystem, p.inode, p.generation}].push_back(i);
        }
        for (auto &[key, indices] : groups) {
            if (cancelled) return;
            std::sort(indices.begin(), indices.end(), [&](size_t a, size_t b) { return point(a) < point(b); });
            const auto &item = documents[indices.front()];
            const auto &requested = item.match_encoding;
            const auto &path = item.full_path;
            std::vector<Reading> readings;
            auto check = [&](int fd, const Legacy::CodePage *page) {
                Reading reading;
                size_t line = 1, cursor = 0;
                EditorColumn editor;
                NanoColumn nano;
                bool cr = false, first = true;
                std::string before, after;
                size_t seen = 0, tail = 0;
                std::vector<size_t> pending;
                auto finish_context = [&] {
                    for (auto i : pending) reading.positions.at(i).context += after;
                    pending.clear();
                    after.clear();
                    tail = 0;
                };
                auto visit = [&](size_t column, size_t nano_column, uint32_t cp = 0) {
                    Point here{line, column};
                    std::string text;
                    if (cp && ((cursor < indices.size() && point(indices[cursor]).first == line) || !pending.empty()))
                        text = Utf8::encode(cp == '\t' || cp == '\f' ? ' ' : cp);
                    if (!pending.empty() && !text.empty() && tail++ < context) after += text;
                    bool starts = cursor < indices.size() && point(indices[cursor]) <= here;
                    if (starts || tail > context) finish_context();
                    while (cursor < indices.size() && point(indices[cursor]) <= here) {
                        auto i = indices[cursor++];
                        if (point(i) != here) continue;
                        std::string excerpt = seen > context ? "…" + before : before;
                        excerpt += "▏";
                        excerpt += text;
                        reading.positions.emplace(i, Position{nano_column, std::move(excerpt)});
                        pending.push_back(i);
                    }
                    if (!text.empty()) {
                        before += text;
                        if (++seen > context) before.erase(0, Utf8::next(before, 0));
                    }
                };
                auto status = decode(fd, item.size, page, [&](uint32_t cp, const DocumentDecoder &decoder) {
                    if (cursor == indices.size() && pending.empty()) return;
                    if (first && decoder.utf8_bom()) nano.push(0xfeff);
                    first = false;
                    if (cp == '\n' && cr) { cr = false; return; }
                    cr = cp == '\r';
                    if (cr || cp == '\n') {
                        visit(editor.end_column(), decoder.utf8() ? nano.end_column() : 0, {});
                        finish_context();
                        before.clear();
                        seen = 0;
                        ++line;
                        editor = {};
                        nano = {};
                    } else visit(editor.push(cp), decoder.utf8() ? nano.push(cp) : 0, cp);
                }, &reading.encoding, requested);
                if (status == ScanResult::Valid) {
                    visit(editor.end_column(), reading.encoding == "UTF-8" ? nano.end_column() : 0, {});
                    finish_context();
                    readings.push_back(std::move(reading));
                }
                return status;
            };
            bool valid = checked_read(AT_FDCWD, item, [&](int fd) {
                if (requested == "Windows-1250") return check(fd, &Legacy::windows1250) == ScanResult::Valid;
                if (requested == "ISO-8859-2") return check(fd, &Legacy::iso88592) == ScanResult::Valid;
                auto status = check(fd, nullptr);
                if (requested.empty() && status == ScanResult::RetryLegacy) {
                    if (check(fd, &Legacy::windows1250) == ScanResult::Interrupted ||
                        check(fd, &Legacy::iso88592) == ScanResult::Interrupted) return false;
                }
                return !readings.empty();
            });
            if (cancelled) return;
            valid = valid && DocumentManifest::current({path, item.version, item.parent});
            for (auto i : indices) {
                const auto &row = documents[i];
                if (valid) for (auto &reading : readings) {
                    auto found = reading.positions.find(i);
                    if (found == reading.positions.end()) continue;
                    auto candidate = row;
                    candidate.match_encoding = reading.encoding;
                    candidate.nano_column = found->second.nano;
                    candidate.excerpt = std::move(found->second.context);
                    candidate.needs_review |= readings.size() > 1;
                    // An explicit choice between legacy interpretations must
                    // survive export; unambiguous automatic records stay auto.
                    if (readings.size() > 1) candidate.automatic_position = false;
                    verified[i].push_back(std::move(candidate));
                }
                if (!verified[i].empty()) continue;
                failed_records.push_back(row.record);
                failures.push_back(tr("Record ", "Wpis ") + std::to_string(row.record) +
                    (row.position_expected.filesystem && !same_version(row.position_expected, row.version) ?
                        tr(": Version conflict", ": Konflikt wersji") : Message{}) + tr(": Cannot verify line ", ": Nie można sprawdzić wiersza ") +
                    std::to_string(row.match_line) + ":" + std::to_string(row.match_column) + tr(" in ", " w ") +
                    FileOperations::encode_path(path));
            }
        }
        documents.clear();
        for (auto &rows : verified) for (auto &row : rows) documents.push_back(std::move(row));
    }

    ScanResult scan_text(int fd, size_t size, OccurrencePage &result,
                         const SzpontDesktop::LegacyText::CodePage *page = nullptr,
                         std::optional<size_t> skip = {}) {
        EditorColumn editor;
        NanoColumn nano;
        uint32_t recent[max_query + context];
        struct Columns { size_t editor, nano; } columns[max_query + context];
        const size_t capacity = query.size() + context;
        size_t line = 1, column = 0, matched = 0, offset = 0, count = 0;
        size_t pending = 0, tails[OccurrencePage::limit]{};
        bool cr = false;
        auto append = [](Occurrence &hit, uint32_t cp) {
            hit.excerpt += Utf8::encode(cp == '\t' || cp == '\f' ? ' ' : cp);
        };
        auto &hits = result.hits;
        auto status = decode(fd, size, page, [&](uint32_t cp, const DocumentDecoder &decoder) {
                // Reserve a separate pagination/mark key for each interpretation.
                offset += 2;
                const size_t key = offset + (page == &SzpontDesktop::LegacyText::iso88592);
                if (cp == '\r' || cp == '\n') {
                    if (!cr || cp != '\n') ++line;
                    cr = cp == '\r';
                    column = matched = 0;
                    pending = hits.size();
                    editor = {};
                    nano = {};
                    return true;
                }
                cr = false;
                for (size_t i = pending; i < hits.size(); ++i) {
                    if (tails[i]) {
                        append(hits[i], cp);
                        --tails[i];
                    }
                    if (!tails[i]) pending = i + 1;
                }
                // Even after filling the page, the decoder must validate to EOF.
                if (backwards ? key >= boundary : result.more) return true;
                matched = advance(matched, cp);
                bool found = matched == query.size();
                if (found) matched = prefix.back(); // include overlapping occurrences
                if (backwards && !skip) {
                    count += found;
                    return true;
                }
                // nano retains the BOM that the search decoder strips.
                if (line == 1 && !column && decoder.utf8_bom()) nano.push(0xfeff);
                columns[column % capacity] = {editor.push(cp), decoder.utf8() ? nano.push(cp) : 0};
                recent[column++ % capacity] = cp;
                if (!found || (!backwards && key <= boundary) || ++count <= skip.value_or(0)) return true;
                if (hits.size() == (positions_only() ? DocumentManifest::max_paths : OccurrencePage::limit)) {
                    result.more = true;
                    return true;
                }
                size_t start = column - query.size();
                auto pos = columns[start % capacity];
                hits.push_back({key, line, pos.editor, pos.nano, {}, decoder.encoding()});
                if (positions_only()) { pending = hits.size(); return true; }
                auto &hit = hits.back();
                size_t before = query.size() < preview ? std::min(context, preview - query.size()) : 0;
                start -= std::min(start, before);
                if (start) hit.excerpt = "…";
                size_t shown = std::min(preview, column - start);
                tails[hits.size() - 1] = std::min(context, preview - shown);
                for (size_t i = 0; i < shown; ++i) append(hit, recent[(start + i) % capacity]);
                return true;
        });
        if (status != ScanResult::Valid) return status;
        // Count first when going backwards, so dense documents never require
        // retaining every preceding excerpt or an unbounded page index.
        if (backwards && !skip && count) {
            result.more = count > OccurrencePage::limit;
            return scan_text(fd, size, result, page, result.more ? count - OccurrencePage::limit : 0);
        }
        return ScanResult::Valid;
    }

    bool read_text(int fd, FileItem &item) {
        namespace Legacy = SzpontDesktop::LegacyText;
        OccurrencePage hit;
        auto result = scan_text(fd, item.size, hit);
        if (result == ScanResult::RetryLegacy) {
            if (cancelled || item.type == FileType::Image) return false;
            // Replay the same descriptor with fresh KMP, CRLF and column state.
            // Never publish a partial Unicode hit or mix pages within a match.
            hit = {};
            for (auto page : {&Legacy::windows1250, &Legacy::iso88592}) {
                OccurrencePage candidate;
                auto status = scan_text(fd, item.size, candidate, page);
                if (status == ScanResult::Interrupted) return false;
                if (status != ScanResult::Valid || candidate.hits.empty()) continue;
                hit.merge(std::move(candidate), backwards, positions_only() ? DocumentManifest::max_paths : OccurrencePage::limit);
            }
        } else if (result != ScanResult::Valid) return false;
        if (cancelled || hit.hits.empty()) return false;
        hit.hits.front().select(item);
        item.occurrences = std::make_shared<OccurrencePage>(std::move(hit));
        return true;
    }

    template<class Read>
    bool checked_read(int parent, const FileItem &item, Read read) {
        if (!item.version.filesystem || item.size > max_document) { incomplete = true; return false; }
        const auto &name = parent == AT_FDCWD ? item.full_path : item.name;
        int fd = openat(parent, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
        if (fd < 0) { incomplete = true; return false; }
        struct stat st{};
        file_version_t version{};
        auto unchanged = [&] { return !fversion(fd, &version) && same_version(version, item.version); };
        bool valid = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0 &&
                     static_cast<size_t>(st.st_size) == item.size && unchanged();
        bool found = valid && read(fd);
        if (!cancelled && valid) valid = unchanged() && !szpont_lversion(item.full_path.c_str(), &version) &&
                                         same_version(version, item.version);
        if (::close(fd) || !valid) { incomplete = true; return false; }
        return found && !cancelled;
    }

    bool content_matches(int parent, FileItem &item) {
        if (!checked_read(parent, item, [&](int fd) { return read_text(fd, item); })) return false;
        item.type = FileType::Text;
        return true;
    }

    void walk(const std::string &path, const file_version_t &expected, size_t depth, int parent = AT_FDCWD) {
        if (depth >= max_depth) { incomplete = true; return; }
        Scan scan(path, {}, true, parent);
        if (scan.error || !same_object(scan.version, expected)) { incomplete = true; return; }
        while (!cancelled && published < limit && scan.next(true, hidden)) {
            if (scan.entries.empty()) continue;
            auto item = std::move(scan.entries.back());
            scan.entries.clear();
            if (item.version.filesystem != identity.filesystem ||
                (!identity.filesystem && item.version.generation != identity.generation)) continue;
            if (item.type == FileType::Directory) {
                if (item.full_path == trash || FileOperations::reserved_trash_path(item.full_path)) continue;
                if (!criteria && !contents && name_matches(item.name)) {
                    size_t index = published.load();
                    hits[index] = item;
                    published.store(index + 1);
                }
                if (published < limit) walk(item.full_path, item.version, depth + 1, dirfd(scan.dir));
            } else if (item.type != FileType::Executable && item.type != FileType::DesktopApp &&
                       (!criteria || criteria->matches(item.size, item.modified.tv_sec)) &&
                       (contents ? content_matches(dirfd(scan.dir), item) : name_matches(item.name))) {
                if (item.type == FileType::Other) {
                    if (!still_present(item) || document_mime(item).empty()) continue;
                    item.type = FileType::Text;
                }
                size_t index = published.load();
                hits[index] = std::move(item);
                published.store(index + 1);
            }
        }
        if (scan.error || scan.skipped) incomplete = true;
    }

    static void *run(void *data) {
        auto &job = *static_cast<Search *>(data);
        if (job.page_item) {
            auto &item = *job.page_item;
            auto path = DocumentManifest::folder(item.full_path);
            file_version_t parent{};
            int fd = open(path.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            bool ok = fd >= 0 && !fversion(fd, &parent) && same_object(parent, item.parent) &&
                      job.content_matches(fd, item) && directory_version(path, parent) && same_object(parent, item.parent);
            if (fd >= 0) ::close(fd);
            if (!ok) job.page_item.reset();
        } else if (job.recovery || job.source || job.destination || !job.paths.empty()) job.process_manifest();
        else if (job.message.empty()) job.walk(job.root, job.identity, 0);
        job.done = true;
        return nullptr;
    }

    int start() {
        pthread_attr_t attr;
        int rc = pthread_attr_init(&attr);
        if (rc) return rc;
        rc = pthread_attr_setstacksize(&attr, 512 * 1024);
        if (!rc) rc = pthread_create(&thread, &attr, run, this);
        pthread_attr_destroy(&attr);
        started = !rc;
        return rc;
    }
};

Session::View SzponterWindow::view_for(const Scan &scan) const {
    for (auto &[key, view] : profile_.views)
        if (key.path == scan.target && key.matches(scan.version)) return view;
    return {};
}

void SzponterWindow::remember_view(Session::Field field) {
    if (!unavailable_ && Session::valid(current_path_) && Session::usable(directory_))
        view_changed({current_path_, directory_}, {order_.by, order_.descending, grid_, hidden_preference_, field});
}

void SzponterWindow::sync_view_controls() {
    list_->set_grid(!recursive_ && grid_);
    if (grid_) mode_->set_icon(icons::list);
    else mode_->set_icon(icons::grid);
    mode_->set_text(grid_ ? tr("List view", "Lista") : tr("Grid view", "Siatka"));
    hidden_btn_->set_style(show_hidden_ ? ButtonStyle::Primary : ButtonStyle::Default);
    const Message labels[] = {tr("Sort: Name", "Sortuj: nazwa"), tr("Sort: Size", "Sortuj: rozmiar"), tr("Sort: Modified", "Sortuj: zmiana"), tr("Sort: Type", "Sortuj: typ")};
    sort_btn_->set_text(labels[static_cast<size_t>(order_.by)]);
    direction_btn_->set_text(order_.descending ? tr("Descending", "Malejąco") : tr("Ascending", "Rosnąco"));
    if (order_.descending) direction_btn_->set_icon(icons::descending);
    else direction_btn_->set_icon(icons::ascending);
}

void SzponterWindow::change_order(bool reverse) {
    if (reverse) order_.descending = !order_.descending;
    else order_.by = static_cast<SortBy>((static_cast<size_t>(order_.by) + 1) % 4);
    sync_view_controls();
    remember_view(reverse ? Session::Direction : Session::Sort);
    ++order_.generation;
    if (scan_ && scan_->sorting) scan_->sorting->cancelled = true;
    if (recursive_) {
        dirty_ = true; // The saved local listing also needs the new order on return.
        resort_results_ = !files_.empty() && !scan_;
        if (!search_timer_ && resort_results_) {
            search_timer_ = Application::instance()->set_interval(60, [this, generation = query_generation_] {
                if (generation == query_generation_) poll_search();
            });
        }
    } else if (request_) {
        dirty_ = true; // Replay on the current directory if navigation is cancelled.
    } else if (!scan_ && !batch_timer_) schedule_scan();
}

bool SzponterWindow::sort_ready(Scan &scan) {
    if (scan.error) return true;
    // Sort the candidate without changing the visible directory on failure.
    auto desired = order_;
    if (request_ && (request_->target != current_path_ || !same_object(directory_, scan.version))) {
        auto view = view_for(scan);
        desired.by = view.by;
        desired.descending = view.descending;
    }
    if (retired_sort_) {
        if (!retired_sort_->done) return false;
        retired_sort_.reset();
    }
    if (scan.sorting) {
        if (!scan.sorting->done) return false;
        scan.entries.swap(scan.sorting->entries);
        scan.sorting.reset();
        if (scan.order.generation == desired.generation && scan.order.by == desired.by &&
            scan.order.descending == desired.descending) return true;
    }
    scan.order = desired;
    if (scan.entries.size() < 2) return true;
    scan.sorting = std::make_unique<SortJob>();
    auto &job = scan.sorting;
    job->order = scan.order;
    job->entries.swap(scan.entries);
    int rc = pthread_create(&job->thread, nullptr, SortJob::run, job.get());
    if (rc) {
        scan.error = rc;
        job.reset();
        return true;
    }
    job->started = true;
    return false;
}

bool SzponterWindow::OpenJob::verify_position(size_t i) {
    auto check = std::make_unique<Search>();
    check->launch_cancelled = &cancelled;
    check->documents.push_back(items[i]);
    check->documents.front().record = 1;
    check->validate_positions();
    if (check->documents.size() != 1 || check->documents.front().needs_review) return false;
    outcomes[active[i]].nano = items[i].nano_column = check->documents.front().nano_column;
    outcomes[active[i]].encoding = items[i].match_encoding = check->documents.front().match_encoding;
    return true;
}

bool SzponterWindow::OpenJob::append_matches(size_t i, Document doc,
                                             const std::function<bool(const Document &, size_t)> &append) {
    auto page = items[i].occurrences;
    // Imported records and explicit panel selections already denote one exact hit.
    if (!page || items[i].record) return append(doc, active[i]);
    bool first = true;
    std::unique_ptr<Search> replay;
    for (;;) {
        for (const auto &hit : page->hits) {
            if (cancelled) return false;
            doc.line = hit.line;
            doc.column = hit.column;
            doc.encoding = hit.encoding;
            size_t slot = active[i];
            if (!first) {
                auto row = outcomes[slot];
                row.state = State::Pending;
                row.reason.clear();
                slot = outcomes.size();
                outcomes.push_back(std::move(row));
            }
            first = false;
            outcomes[slot].line = hit.line;
            outcomes[slot].column = hit.column;
            outcomes[slot].nano = hit.nano_column;
            outcomes[slot].encoding = hit.encoding;
            if (!append(doc, slot)) return false;
        }
        if (!page->more) return true;
        // Continue after the preview, retaining only one bounded page of coordinates.
        if (!replay) {
            replay = std::make_unique<Search>();
            replay->launch_cancelled = &cancelled;
            replay->exact = exact;
            replay->prepare(search_text);
        }
        replay->boundary = page->hits.back().offset;
        auto next = items[i];
        if (replay->query.empty() || replay->query.size() > Search::max_query ||
            !replay->content_matches(AT_FDCWD, next)) {
            if (!cancelled) failures.push_back(doc.path + tr(": Cannot verify remaining matches. Repeat the search.", ": Nie można sprawdzić pozostałych trafień. Powtórz wyszukiwanie."));
            return !cancelled;
        }
        page = next.occurrences;
    }
}

void SzponterWindow::pick_manifest(bool save, bool all, bool positions, const OccurrencePanel *panel, bool transfer) {
    if (closing_ || manifest_ || request_ || waiting_ || executor_.active() || opening_ || unavailable_ ||
        protected_path(current_path_) || editing_name() || (manifest_picker_ && manifest_picker_->is_visible())) return;
    auto job = std::make_shared<Search>();
    job->root = current_path_;
    job->identity = directory_;
    job->generation = navigation_;
    job->trash = trash_root_;
    job->exporting = save;
    if (save && recursive_ && !collection_) {
        if (refresh_calendar()) return;
        job->criteria = criteria_;
    }
    job->exporting_positions = positions;
    if (save) job->position_source = collection_source_ ? collection_source_ : position_source_;
    if (transfer) job->transfer = std::make_shared<FileOperations::ManifestTransfer>();
    if (panel) {
        const auto &item = panel->item;
        if (filters_.active() && (!criteria_ || !criteria_->matches(item.size, item.modified.tv_sec)))
            return paste_status(tr("This document is outside the current date range.", "Dokument jest poza bieżącym zakresem dat."));
        if (panel->rows->selected() < 0 && panel->marked.empty()) return;
        DocumentManifest::File file{item.full_path, item.version, item.parent};
        if (panel->marked.empty()) {
            const auto &hit = item.occurrences->hits[panel->rows->selected()];
            job->paths.push_back({file, hit.line, hit.column, 0, false, hit.encoding, item.version});
        } else {
            for (const auto &[offset, point] : panel->marked)
                job->paths.push_back({file, point.line, point.column, 0, false, point.encoding, item.version});
        }
        close_occurrences();
    } else if (save) {
        if ((all || positions) && (!recursive_ || search_pending_ || (job_ && !collection_) || scan_))
            return paste_status(tr("Wait for search to finish.", "Poczekaj na koniec wyszukiwania."));
        if (positions && !collection_) {
            auto text = trim(search_->text());
            if (text.empty()) return paste_status(tr("Search for document text first.", "Najpierw wyszukaj tekst w dokumentach."));
            job->exact = match_case_;
            job->prepare(text);
        }
        for (auto index : visible_) {
            const auto &item = files_[index];
            auto it = selected_.find(item.row_key());
            if (!all && it == selected_.end()) continue;
            if (!positions && !current_result(item, all ? item.version : it->second)) return restart_search();
            if (positions && (!item.match_line || !item.match_column || (!all && !same_version(item.version, it->second))))
                return paste_status(tr("Select current text matches to export.", "Wybierz aktualne trafienia do eksportu."));
            if (positions && item.occurrences) job->matches.emplace(item.full_path, item.occurrences);
            job->paths.push_back({{item.full_path, all ? item.version : it->second, item.parent},
                                  positions ? item.match_line : 0, positions ? item.match_column : 0, item.record,
                                  S_ISDIR(item.mode) && !item.is_symlink, positions ? item.position_encoding() : std::string{},
                                  positions ? item.version : file_version_t{}});
        }
        if (job->paths.empty() || (!all && job->paths.size() != selected_.size()))
            return paste_status(tr("Select files or folders to export.", "Wybierz pliki lub katalogi do eksportu."));
        if (job->paths.size() > DocumentManifest::max_paths) return paste_status(tr("Select at most 4096 entries.", "Wybierz do 4096 wpisów."));
        if (positions && position_source_) {
            // Sorting the browser must not reorder a producer's hit stream.
            std::stable_sort(job->paths.begin(), job->paths.end(), [](const auto &a, const auto &b) { return a.ordinal < b.ordinal; });
        }
    }
    if (positions) {
        bool partial = !collection_ && (search_incomplete_ || search_pending_ || job_ || scan_);
        auto choose = [this, job](bool relative) {
            job->relative_export = relative;
            start_manifest(job);
        };
        return dialog_->present(partial ? tr("Incomplete search — export found hits?", "Wyszukiwanie niepełne — eksportować znalezione trafienia?") : tr("Export text positions", "Eksportuj pozycje tekstu"),
            tr("Relative paths use this folder (--base-directory):\n", "Baza ścieżek względnych (--base-directory):\n") + FileOperations::encode_path(job->root),
            tr("Absolute", "Bezwzględne"), [choose] { choose(false); }, tr("Relative", "Względne"), [choose] { choose(true); });
    }
    if (save) return choose_project_paths(job);
    show_manifest_picker(job, all);
}

void SzponterWindow::choose_project_paths(std::shared_ptr<Search> job) {
    dialog_->present(tr("Export project (.files0)", "Eksportuj projekt (.files0)"),
        tr("Folders are listed without their contents. For portable paths, choose the project folder next.",
           "Katalogi zostaną zapisane bez zawartości. Dla ścieżek względnych wybierz następnie katalog projektu."),
        tr("Absolute", "Bezwzględne"), [this, job] { start_manifest(job); },
        tr("Relative", "Względne"), [this, job] { pick_manifest_root(job, false); });
}

void SzponterWindow::export_transfer(std::shared_ptr<const FileOperations::PositionProject> project) {
    auto job = std::make_shared<Search>();
    job->generation = navigation_;
    job->root = "/";
    job->trash = trash_root_;
    job->exporting = job->exporting_positions = job->transferred = true;
    for (const auto &hit : project->hits) {
        const auto &doc = project->documents.at(hit.document);
        job->paths.push_back({{doc.file.path, doc.file.version, doc.parent}, hit.line, hit.column, hit.ordinal, false, hit.encoding, hit.expected});
    }
    start_manifest(job);
}

void SzponterWindow::review_project(std::shared_ptr<Search> job) {
    const auto &draft = *job->draft;
    FileOperations::Result report;
    report.detail = tr("Ready: ", "Gotowe: ") + std::to_string(draft.files.size()) +
                    tr(" · rejected: ", " · odrzucone: ") + std::to_string(job->failures.size());
    report.report.push_back(draft.relative ? tr("Project base: ", "Baza projektu: ") + FileOperations::encode_path(draft.base.path())
                                           : tr("Absolute paths", "Ścieżki bezwzględne"));
    report.report.push_back(tr("Enter toggles an entry. Folders do not include their contents.",
                               "Enter zmienia zaznaczenie. Katalogi nie obejmują zawartości."));
    for (const auto &failure : job->failures) report.report.push_back("[!] " + failure);
    const auto first = report.report.size();
    const auto prefix = draft.prefix();
    for (const auto &record : draft.files) {
        Message label = record.directory ? tr("[x] Folder: ", "[x] Katalog: ") : tr("[x] File: ", "[x] Plik: ");
        auto line = label + FileOperations::encode_path(record.file.path.substr(prefix));
        if (record.line) line = "[x] #" + std::to_string(record.ordinal) + " " + FileOperations::encode_path(record.file.path.substr(prefix)) +
            ":" + std::to_string(record.line) + ":" + std::to_string(record.column) +
            " · " + (record.encoding.empty() ? tr("Automatic", "Automatyczne") : Message(record.encoding));
        report.report.push_back(std::move(line));
    }
    job->included.assign(draft.files.size(), true);
    show_report(std::move(report), {});
    review_ = job;
    report_->done->set_text(tr("Cancel", "Anuluj"));
    report_->discard->set_text(tr("Change paths…", "Zmień ścieżki…"));
    report_->discard->set_visible(!job->transferred);
    report_->retry->set_text(tr("Save selected…", "Zapisz wybrane…"));
    report_->retry->set_visible(!draft.files.empty());
    report_->toggle_open = [this, first](size_t line) {
        if (!review_ || line < first || line - first >= review_->included.size()) return;
        auto &marks = review_->included;
        marks[line - first].flip();
        report_->lines[line].set_mark(marks[line - first]);
        const auto count = std::count(marks.begin(), marks.end(), true);
        report_->summary = tr("Selected: ", "Wybrane: ") + std::to_string(count) + " / " + std::to_string(marks.size()) +
                           tr(" · rejected: ", " · odrzucone: ") + std::to_string(review_->failures.size());
        report_->retry->set_visible(count != 0);
        report_->discard->set_enabled(count != 0 || !review_->failures.empty());
        report_->arrange(report_->bounds());
        report_->update();
    };
    report_->arrange(report_->bounds());
    report_->rows->set_selected(0);
    update();
}

void SzponterWindow::review_positions(std::shared_ptr<Search> job) {
    job->reviewing_positions = true;
    FileOperations::Result report;
    const auto conflicts = std::count_if(job->documents.begin(), job->documents.end(), [](const auto &row) { return row.needs_review; });
    report.detail = tr("Review positions · unconfirmed: ", "Przegląd pozycji · niezatwierdzone: ") + std::to_string(conflicts) +
        tr(" · unavailable: ", " · niedostępne: ") + std::to_string(job->failures.size()) +
        tr(" · Enter toggles approval", " · Enter przełącza zatwierdzenie");
    job->included.clear();
    for (const auto &row : job->documents) {
        job->included.push_back(!row.needs_review);
        Message label = row.needs_review ? "[ ] #" : "[x] #";
        label += std::to_string(row.record) + " " + FileOperations::encode_path(row.full_path) + ":" +
            std::to_string(row.match_line) + ":" + std::to_string(row.match_column) + " · " + row.match_encoding;
        if (row.automatic_position) label += tr(" (automatic)", " (automatyczne)");
        if (row.position_expected.filesystem && !same_version(row.position_expected, row.version))
            label += same_object(row.position_expected, row.version) ?
                tr(" · Modified — select to approve this revision", " · Zmieniony — zaznacz, by zatwierdzić tę wersję") :
                tr(" · Replaced — select to approve this source", " · Podmieniony — zaznacz, by zatwierdzić to źródło");
        else if (row.needs_review) label += tr(" · Confirm current interpretation", " · Potwierdź aktualną interpretację");
        label += ": " + row.excerpt;
        report.report.push_back(std::move(label));
    }
    for (auto &failure : job->failures) report.report.push_back("[!] " + failure);
    show_report(std::move(report), {});
    review_ = job;
    report_->done->set_text(tr("Cancel", "Anuluj"));
    report_->retry->set_text(job->draft ? tr("Save selected…", "Zapisz wybrane…") :
        job->opening_positions ? tr("Open selected", "Otwórz wybrane") : tr("Accept selected", "Zatwierdź wybrane"));
    report_->retry->set_visible(std::count(job->included.begin(), job->included.end(), true) != 0);
    report_->discard->set_text(tr("Change base…", "Zmień bazę…"));
    report_->discard->set_visible(job->transfer || (job->relative_import && bool(job->source)));
    if (!job->position_source && recursive_ && search_contents_ && !collection_ && !trim(search_->text()).empty()) {
        report_->recalculate->set_text(tr("Search again", "Szukaj ponownie"));
        report_->recalculate->set_enabled(true);
        report_->recalculate->set_visible(true);
        report_->recheck_positions = [this] {
            report_->done->on_click();
            restart_search();
        };
    } else if (job->source && job->position_source) {
        report_->recalculate->set_text(tr("Recheck", "Sprawdź ponownie"));
        report_->recalculate->set_enabled(true);
        report_->recalculate->set_visible(true);
        report_->recheck_positions = [this, job] { recheck_report(job); };
        report_->redirect->set_text(tr("Locate source…", "Wskaż źródło…"));
        report_->redirect->set_visible(true);
    }
    report_->toggle_open = [this](size_t index) {
        if (!review_ || index >= review_->included.size()) return;
        auto &marks = review_->included;
        const auto &rows = review_->documents;
        marks[index].flip();
        if (marks[index]) {
            // An old unversioned row may offer two mutually exclusive readings.
            for (size_t i = 0; i < rows.size(); ++i) if (i != index && rows[i].record == rows[index].record) {
                marks[i] = false;
                report_->lines[i].set_mark(false);
            }
        }
        report_->lines[index].set_mark(marks[index]);
        report_->retry->set_visible(std::count(marks.begin(), marks.end(), true) != 0);
        report_->arrange(report_->bounds());
        report_->update();
    };
    report_->arrange(report_->bounds());
    report_->rows->set_selected(0);
    update();
}

void SzponterWindow::recheck_report(const std::shared_ptr<Search> &job) {
    auto next = std::make_shared<Search>();
    next->generation = job->generation;
    next->source = job->source;
    next->trash = job->trash;
    next->root = job->root;
    next->identity = job->identity;
    next->import_base = job->import_base;
    if (job->transfer) next->transfer = std::make_shared<FileOperations::ManifestTransfer>(*job->transfer);
    next->move_manifest = job->move_manifest;
    next->reviewing_positions = true;
    next->previous_positions = job->previous_positions;
    next->replacements = job->replacements;
    report_->done->on_click();
    start_manifest(next);
}

void SzponterWindow::locate_position() {
    auto job = review_;
    const auto selected = size_t(report_->rows->selected());
    if (!job || job->original_paths.empty() || selected >= report_->line_numbers.size() ||
        (manifest_picker_ && manifest_picker_->is_visible())) return;
    const auto line = report_->line_numbers[selected];
    if (line >= job->documents.size() + job->failed_records.size()) return;
    const auto ordinal = line < job->documents.size() ? job->documents[line].record : job->failed_records[line - job->documents.size()];
    if (!ordinal || ordinal > job->original_paths.size()) return;
    const auto &literal = job->original_paths[ordinal - 1];
    manifest_picker_ = std::make_shared<LocalPicker>(tr("New source for ", "Nowe źródło dla ") + FileOperations::encode_path(literal), false, "", this);
    manifest_picker_->set_multiple(true);
    manifest_picker_->on_paths.connect([this, job, literal](const std::vector<FilePicker::OpenFile> &files) {
        if (closing_ || review_ != job || navigation_ != job->generation) return;
        if (files.size() != 1 || protected_path(files.front().path) || !DocumentManifest::current(files.front()) ||
            same_object(files.front().version, job->source->version)) {
            report_->summary = tr("Choose one current document outside Trash.", "Wybierz jeden aktualny dokument spoza kosza.");
            return report_->update();
        }
        // Revalidate all occurrences, including duplicates and failed rows.
        // Picking a path alone does not authorize any of its coordinates.
        for (size_t i = 0; i < job->original_paths.size(); ++i)
            if (job->original_paths[i] == literal) job->replacements[i + 1] = files.front();
        recheck_report(job);
    });
    manifest_picker_->show();
}

void SzponterWindow::confirm_manifest(bool change_base) {
    auto job = review_;
    if (job->reviewing_positions && !change_base) {
        std::vector<FileItem> approved;
        for (size_t i = 0; i < job->documents.size(); ++i) if (job->included[i]) {
            auto row = job->documents[i];
            row.position_expected = row.version;
            row.needs_review = false;
            approved.push_back(std::move(row));
        }
        if (approved.empty()) return;
        if (approved.size() > DocumentManifest::max_paths) {
            report_->summary = tr("Select at most 4096 positions.", "Wybierz do 4096 pozycji.");
            return report_->update();
        }
        if (job->draft) {
            auto &draft = *job->draft;
            draft.files.clear();
            for (const auto &row : approved) draft.files.push_back({{row.full_path, row.version, row.parent},
                row.match_line, row.match_column, row.record, false, row.position_encoding(), row.position_expected});
            if (int rc = draft.encode()) {
                report_->summary = error_text(rc);
                return report_->update();
            }
            job->plan = std::move(job->draft);
        }
        job->documents.swap(approved);
        report_->done->on_click();
        if (job->plan) return show_manifest_picker(job);
        if (job->transfer) return transfer_manifest(job);
        if (job->opening_positions) {
            if (navigation_ != job->generation || !directory_matches(job->root, job->identity) ||
                (job->position_source && !DocumentManifest::current(*job->position_source)))
                return paste_status(tr("View or report changed. Select again.", "Widok lub raport zmieniony. Zaznacz ponownie."));
            return open_positions(std::move(job->documents), job->choose_position_app);
        }
        return accept_collection(job);
    }
    if (job->transfer) {
        report_->done->on_click();
        if (change_base) {
            auto next = std::make_shared<Search>();
            next->generation = navigation_;
            next->source = job->source;
            next->transfer = std::make_shared<FileOperations::ManifestTransfer>();
            next->transfer->list = job->transfer->list;
            next->move_manifest = job->move_manifest;
            next->trash = trash_root_;
            return pick_manifest_root(next, false);
        }
        return transfer_manifest(job);
    }
    if (!job->draft) {
        report_->done->on_click();
        if (change_base && job->relative_import && job->source) return review_manifest(*job->source, true);
        return accept_collection(std::move(job));
    }
    if (change_base) {
        auto next = std::make_shared<Search>();
        next->generation = job->generation;
        next->criteria = job->criteria;
        next->trash = job->trash;
        next->position_source = job->position_source;
        // Reconsider rejected paths under the new base, retaining explicit exclusions.
        std::set<std::string> excluded;
        for (size_t i = 0; i < job->included.size(); ++i)
            if (!job->included[i]) excluded.insert(job->draft->files[i].file.path);
        for (auto &record : job->paths)
            if (!excluded.count(record.file.path)) next->paths.push_back(std::move(record));
        if (next->paths.empty()) return;
        next->exporting = true;
        report_->done->on_click();
        return choose_project_paths(next);
    }
    auto &draft = *job->draft;
    std::vector<DocumentManifest::Record> selected;
    for (size_t i = 0; i < draft.files.size(); ++i)
        if (job->included[i]) selected.push_back(draft.files[i]);
    if (selected.empty()) return;
    draft.files.swap(selected);
    if (int rc = draft.encode()) {
        draft.files.swap(selected);
        report_->summary = rc == EFBIG ? tr("Over 512 KiB — deselect some entries", "Ponad 512 KiB — odznacz część wpisów") : error_text(rc);
        return report_->update();
    }
    job->plan = std::move(job->draft);
    report_->done->on_click();
    show_manifest_picker(job);
}

void SzponterWindow::show_manifest_picker(std::shared_ptr<Search> job, bool all) {
    const bool save = bool(job->plan);
    const bool positions = save && job->plan->positions;
    if (closing_ || manifest_ || (!save && job->generation != navigation_)) return paste_status(tr("Folder changed. Choose again.", "Katalog zmieniony. Wybierz ponownie."));
    auto title = positions ? (job->plan->relative ? tr("Save relative matches", "Zapisz trafienia względne") : tr("Save absolute matches", "Zapisz trafienia bezwzględne")) :
        save ? (job->plan->relative ? tr("Save relative .files0", "Zapisz względny .files0") : tr("Save absolute .files0", "Zapisz bezwzględny .files0")) :
        all ? tr("Collect documents", "Zbierz dokumenty") : job->transfer ? tr("Transfer .files0 or .positions0", "Transfer .files0 lub .positions0") : tr("Import .files0 or .positions0", "Importuj .files0 lub .positions0");
    manifest_picker_ = std::make_shared<LocalPicker>(title, save, positions ? "matches.positions0" : save ? "documents.files0" : "", this);
    if (save) {
        paste_status({});
        manifest_picker_->set_save_requirements({job->plan->bytes.size()});
        manifest_picker_->set_save_extension(positions ? ".positions0" : ".files0");
        manifest_picker_->on_save().connect([this, job, positions](const FilePicker::SaveTarget &target) {
            if (closing_) return;
            if (protected_path(target.path) || DocumentManifest::positioned(target.path) != positions)
                return dialog_->present(tr("Cannot save here.", "Nie można tu zapisać."), target.path,
                    tr("Save as…", "Zapisz jako…"), [this, job] { show_manifest_picker(job); });
            job->destination = target;
            if (!target.version) return start_manifest(job);
            dialog_->present(tr("Replace existing file?", "Zastąpić istniejący plik?"), target.path + tr("\nThe previous contents will be replaced.", "\nPoprzednia zawartość zostanie zastąpiona."),
                             tr("Replace", "Zastąp"), [this, job] { start_manifest(job); },
                             tr("Save as…", "Zapisz jako…"), [this, job] { show_manifest_picker(job); });
        });
    } else {
        manifest_picker_->set_multiple(true); // Receive the approved file and parent identities.
        manifest_picker_->on_paths.connect([this, job, all](const std::vector<FilePicker::OpenFile> &files) {
            if (files.empty() || closing_) return;
            if (all) {
                for (const auto &file : files) job->paths.push_back({file});
            }
            else if (files.size() == 1) job->source = files.front();
            else return paste_status(tr("Choose exactly one document list.", "Wybierz dokładnie jedną listę dokumentów."));
            if (job->transfer) {
                if (SzpontDesktop::DocumentLaunch::manifest(job->source->path) == SzpontDesktop::DocumentLaunch::Manifest::Unknown)
                    return paste_status(tr("Choose a .files0 or .positions0 collection.", "Wybierz kolekcję .files0 lub .positions0."));
                job->transfer->list = {job->source->path, job->source->version};
                return dialog_->present(tr("Transfer collection", "Transfer kolekcji"), tr("Choose the source folder next. All entries must be inside it.", "Następnie wybierz katalog źródłowy zawierający wszystkie wpisy."),
                    tr("Copy", "Kopiuj"), [this, job] { pick_manifest_root(job, false); },
                    tr("Move", "Przenieś"), [this, job] { job->move_manifest = true; pick_manifest_root(job, false); });
            }
            if (job->source)
                return dialog_->present(tr("Review collection?", "Przejrzeć kolekcję?"), tr("Absolute paths are used directly. Relative paths must stay under:\n", "Ścieżki bezwzględne są używane wprost. Względne muszą pozostać w:\n") +
                    FileOperations::encode_path(job->root), tr("Review", "Przejrzyj"), [this, job] { start_manifest(job); },
                    tr("Change base…", "Zmień bazę…"), [this, job] { pick_manifest_root(job, false); });
            start_manifest(job);
        });
    }
    manifest_picker_->show();
}

void SzponterWindow::recover_manifest() {
    auto job = std::make_shared<Search>();
    job->generation = navigation_;
    job->recovery = DocumentManifest::RecoveryAction::Inspect;
    start_manifest(job);
}

void SzponterWindow::show_manifest_recovery(std::shared_ptr<Search> job) {
    using Action = DocumentManifest::RecoveryAction;
    using State = DocumentManifest::Placement;
    auto title = tr("Project export recovery", "Odzyskiwanie eksportu projektu");
    if (job->save_error) {
        if (*job->recovery == Action::Inspect && job->save_error == ENOENT)
            return paste_status(tr("No pending project exports.", "Brak oczekujących eksportów projektów."));
        return dialog_->present(title, tr("Export recovery failed: ", "Błąd odzyskiwania eksportu: ") + error_text(job->save_error),
            tr("Recheck", "Sprawdź ponownie"), [this] { recover_manifest(); });
    }
    if (*job->recovery != Action::Inspect) {
        return paste_status(*job->recovery == Action::Sync ? tr("Project synchronized.", "Projekt zsynchronizowany.") :
            *job->recovery == Action::Clean ? tr("Staging cleanup confirmed.", "Potwierdzono sprzątanie pliku tymczasowego.") :
            tr("Export record forgotten. Files retained.", "Usunięto wpis eksportu. Pliki zachowano."));
    }
    auto run = [this, entry = job->intent](Action action) {
        auto next = std::make_shared<Search>();
        next->generation = navigation_;
        next->intent = entry;
        next->recovery = action;
        start_manifest(next);
    };
    auto path = FileOperations::encode_path(job->intent.path);
    if (job->placement == State::Published) {
        return dialog_->present(title, tr("Published. Directory sync unconfirmed.\n", "Opublikowano. Synchronizacja katalogu niepotwierdzona.\n") + path,
            tr("Retry sync", "Ponów synchronizację"), [run] { run(Action::Sync); },
            tr("Review project", "Przejrzyj projekt"), [this, entry = job->intent] {
                FilePicker::OpenFile source{entry.path, entry.staged, entry.parent};
                if (entry.root.empty()) return review_manifest(source);
                if (protected_path(entry.root) || protected_path(entry.path) || protected_path(current_path_))
                    return paste_status(tr("Protected location.", "Chroniona lokalizacja."));
                auto view = std::make_shared<Search>();
                view->source = source;
                view->root = entry.root;
                view->import_base = entry.base;
                view->identity = directory_;
                view->generation = navigation_;
                view->trash = trash_root_;
                start_manifest(view);
            });
    }
    if (job->placement == State::Conflict) {
        return dialog_->present(tr("Export conflict", "Konflikt eksportu"),
            tr("Folder, target or temporary file changed or unavailable. Files retained.\n", "Katalog, cel lub plik tymczasowy zmieniony lub niedostępny. Zachowano pliki.\n") + path + "\n" + FileOperations::encode_path(job->intent.temp),
            tr("Recheck", "Sprawdź ponownie"), [this] { recover_manifest(); },
            tr("Forget record…", "Zapomnij wpis…"), [this, run, path] {
                dialog_->present(tr("Forget only the recovery record?", "Zapomnieć tylko wpis odzyskiwania?"), path,
                    tr("Forget", "Zapomnij"), [run] { run(Action::Forget); });
            });
    }
    auto detail = job->placement == State::Prepared ?
        tr("Unpublished. Remove the verified temporary file?\n", "Nie opublikowano. Usunąć zweryfikowany plik tymczasowy?\n") + FileOperations::encode_path(job->intent.temp) :
        tr("Temporary file absent. Confirm cleanup for:\n", "Brak pliku tymczasowego. Potwierdź sprzątanie dla:\n") + path;
    dialog_->present(title, detail, tr("Finish cleanup", "Dokończ sprzątanie"), [run] { run(Action::Clean); });
}

void SzponterWindow::review_manifest(const FilePicker::OpenFile &source, bool choose_base) {
    if (protected_path(source.path) || protected_path(current_path_) || !DocumentManifest::current(source))
        return paste_status(tr("Document list changed or protected. Choose again.", "Lista zmieniona lub chroniona. Wybierz ponownie."));
    // Each attempt reads the original approved list, never paths resolved by
    // a previous attempt. Import jobs have no transfer or export destination.
    auto job = std::make_shared<Search>();
    job->source = source;
    job->root = current_path_;
    job->identity = directory_;
    job->generation = navigation_;
    job->trash = trash_root_;
    if (choose_base) return pick_manifest_root(job, false);
    start_manifest(job);
}

void SzponterWindow::pick_manifest_root(std::shared_ptr<Search> job, bool destination) {
    if (closing_ || manifest_ || request_ || executor_.active() || job->generation != navigation_)
        return paste_status(tr("View changed. Choose again.", "Widok zmieniony. Wybierz ponownie."));
    manifest_picker_ = std::make_shared<LocalPicker>(destination ? tr("Choose destination folder", "Wybierz katalog docelowy") : tr("Choose source base folder", "Wybierz katalog bazowy źródeł"),
                                                   false, current_path_, this);
    manifest_picker_->choose_directory().connect([this, job, destination](const std::string &path, file_version_t v) {
        if (protected_path(path) || !v.filesystem) return paste_status(tr("Choose an available, unprotected folder.", "Wybierz dostępny, niechroniony katalog."));
        if (job->exporting) {
            job->relative_export = true;
            job->root = path;
            job->identity = v;
            return start_manifest(job);
        }
        if (!job->transfer) {
            // Keep identity pinned to the browser view, independently of the base.
            job->root = path;
            job->import_base = v;
            return start_manifest(job);
        }
        if (destination) {
            job->transfer->destination = {path, v};
            return start_manifest(job);
        }
        job->transfer->base = {path, v};
        dialog_->present(tr("Collection layout", "Układ kolekcji"), tr("Keep paths relative to:\n", "Zachować ścieżki względem:\n") + FileOperations::encode_path(path) +
            tr("\nor place all entries in one folder?", "\nczy umieścić wszystko w jednym katalogu?"), tr("Keep tree", "Zachowaj drzewo"), [this, job] { pick_manifest_root(job, true); },
            tr("Flatten", "Spłaszcz"), [this, job] { job->transfer->flatten = true; pick_manifest_root(job, true); });
    });
    manifest_picker_->show();
}

void SzponterWindow::start_manifest(std::shared_ptr<Search> job) {
    if (job->criteria && !job->criteria->current()) {
        refresh_calendar();
        return paste_status(tr("Search date changed. Select results again.", "Data wyszukiwania zmieniła się. Wybierz wyniki ponownie."));
    }
    if (manifest_ || closing_ || (request_ && !job->transferred) || executor_.active() || (!job->plan && job->generation != navigation_))
        return paste_status(tr("Folder or operation changed. Choose again.", "Katalog lub operacja zmienione. Wybierz ponownie."));
    if (job->plan) {
        // A new thread and cancellation gate per attempt; only the snapshot is shared.
        auto attempt = std::make_shared<Search>();
        attempt->plan = job->plan;
        attempt->transferred = job->transferred;
        attempt->criteria = job->criteria;
        attempt->generation = job->generation;
        attempt->destination = job->destination;
        attempt->exporting = true;
        job = std::move(attempt);
    }
    if (int rc = job->start()) return paste_status(tr("Cannot process document list: ", "Nie można przetworzyć listy dokumentów: ") + error_text(rc));
    manifest_ = std::move(job);
    paste_status(tr("Checking document list… · Esc to cancel", "Sprawdzanie listy… · Esc anuluje"));
    manifest_timer_ = Application::instance()->set_interval(60, [this] { finish_manifest(); });
}

void SzponterWindow::finish_manifest() {
    if (!manifest_ || !manifest_->done || report_->is_visible() || dialog_->is_visible() ||
        documents_->is_visible() || properties_->is_visible() || chooser_->is_visible() || menu_->is_visible()) return;
    Application::instance()->cancel_timer(manifest_timer_);
    manifest_timer_ = 0;
    auto job = std::move(manifest_);
    if (manifest_picker_ && !manifest_picker_->is_visible()) manifest_picker_.reset();
    if (job->cancelled && !job->pending_export) return paste_status(job->exporting ? tr("Export cancelled.", "Eksport anulowany.") : tr("Import cancelled.", "Import anulowany."));
    if (job->recovery) return show_manifest_recovery(job);
    if (job->sync_failed || job->pending_export) {
        return dialog_->present(tr("Check pending project export", "Sprawdź oczekujący eksport projektu"), job->message + "\n" + FileOperations::encode_path(job->destination->path),
            tr("Recovery…", "Odzyskiwanie…"), [this] { recover_manifest(); });
    }
    if (job->save_error) {
        if (job->source_changed && job->plan && job->plan->positions && job->generation == navigation_ &&
            (!job->plan->source || DocumentManifest::current(*job->plan->source))) {
            auto check = std::make_shared<Search>();
            check->root = job->plan->base.path();
            check->identity = job->plan->base.version();
            check->generation = navigation_;
            check->criteria = job->criteria;
            check->trash = trash_root_;
            check->paths = job->plan->files;
            check->position_source = job->plan->source;
            check->exporting = check->exporting_positions = true;
            check->transferred = job->transferred;
            check->relative_export = job->plan->relative;
            return start_manifest(check);
        }
        return dialog_->present(tr("List not saved", "Lista niezapisana"), job->message + "\n" + job->destination->path,
            tr("Retry", "Ponów"), [this, job] { start_manifest(job); },
            tr("Save as…", "Zapisz jako…"), [this, job] { show_manifest_picker(job); });
    }
    if (!job->message.empty()) return paste_status(job->message);
    if (job->reviewing_positions || ((job->position_source || job->opening_positions) &&
        (!job->failures.empty() || std::any_of(job->documents.begin(), job->documents.end(),
            [](const auto &row) { return row.needs_review; })))) return review_positions(job);
    if (job->draft) return review_project(job);
    if (job->plan && !job->destination) return show_manifest_picker(job);
    if (job->transfer) {
        if (job->failures.empty()) return transfer_manifest(job);
        FileOperations::Result report;
        report.detail = std::to_string(job->failures.size()) + tr(" unavailable hits · ", " niedostępnych trafień · ") +
                        std::to_string(job->paths.size()) + tr(" documents ready", " gotowych dokumentów");
        report.report = std::move(job->failures);
        show_report(std::move(report), {});
        review_ = job;
        report_->retry->set_text(tr("Skip unavailable", "Pomiń niedostępne"));
        report_->retry->set_visible(!job->paths.empty());
        report_->discard->set_text(tr("Retry with base…", "Ponów z bazą…"));
        report_->discard->set_visible(true);
        return;
    }
    if (job->recheck && !collection_) return paste_status(tr("Collection closed.", "Kolekcja zamknięta."));
    if (job->failures.empty()) return accept_collection(std::move(job));
    paste_status(tr("Some documents are unavailable.", "Część dokumentów jest niedostępna."));
    FileOperations::Result report;
    report.detail = job->exporting ? tr("List not saved — check selection", "Lista niezapisana — sprawdź zaznaczenie") :
        std::to_string(job->failures.size()) + tr(" unavailable · ", " niedostępnych · ") + std::to_string(job->documents.size()) + tr(" ready", " gotowych");
    report.report = std::move(job->failures);
    show_report(std::move(report), {});
    if (!job->destination && (!job->documents.empty() || job->relative_import)) {
        review_ = std::move(job);
        report_->done->set_text(tr("Cancel", "Anuluj"));
        report_->retry->set_text(tr("Skip unavailable", "Pomiń niedostępne"));
        report_->retry->set_visible(!review_->documents.empty());
        if (review_->relative_import) {
            report_->discard->set_text(tr("Change base…", "Zmień bazę…"));
            report_->discard->set_visible(true);
        }
    }
}

void SzponterWindow::transfer_manifest(std::shared_ptr<Search> job) {
    if (job->generation != navigation_ || closing_ || request_ || waiting_ || executor_.active() || !current_directory())
        return paste_status(tr("View changed. Choose the collection again.", "Widok zmieniony. Wybierz kolekcję ponownie."));
    if (job->position_source) {
        job->paths.clear();
        job->transfer->list_parent = job->position_source->parent;
        job->transfer->reviewed.clear();
        for (const auto &row : job->documents) {
            job->transfer->reviewed.emplace(row.record, FileOperations::ManifestTransfer::Approval{
                row.position_expected, row.parent, row.position_encoding(), row.full_path});
            job->paths.push_back({{row.full_path, row.version, row.parent}, row.match_line, row.match_column,
                row.record, false, row.position_encoding(), row.position_expected});
        }
        if (!DocumentManifest::current(*job->position_source) || job->paths.empty() ||
            !DocumentManifest::index_positions(job->paths, *job->transfer))
            return paste_status(tr("Report or documents changed. Import again.", "Raport lub dokumenty zmienione. Importuj ponownie."));
    }
    const auto &dst = job->transfer->destination;
    FileOperations::Request batch{job->move_manifest ? Operation::Move : Operation::Copy, {}, dst.path, {}, dst.version};
    batch.manifest = job->transfer;
    batch.trash_root = trash_root_;
    batch.preserve_conflicts = true;
    for (auto &record : job->paths) {
        batch.sources.push_back({record.file.path, record.file.version});
        batch.source_parents.push_back(record.file.parent);
    }
    start_transfer_group(std::move(batch));
}

void SzponterWindow::accept_collection(std::shared_ptr<Search> job) {
    if ((job->source && !DocumentManifest::current(*job->source)) ||
        (job->recheck && collection_source_ && !DocumentManifest::current(*collection_source_)) ||
        (job->relative_import && job->import_base.filesystem && !directory_matches(job->root, job->import_base)))
        return paste_status(tr("Document list changed. Import again.", "Lista dokumentów zmieniona. Importuj ponownie."));
    if (closing_ || request_ || waiting_ || executor_.active() || editing_name() || pending_created_.filesystem ||
        !pending_selection_.empty() || job->generation != navigation_ || !same_object(directory_, job->identity) ||
        !current_directory() || job->documents.empty()) return paste_status(tr("View changed. Import the list again.", "Widok zmieniony. Importuj listę ponownie."));
    if (job->position_source && std::any_of(job->documents.begin(), job->documents.end(), [](const auto &row) {
        return !DocumentManifest::current({row.full_path, row.version, row.parent});
    })) {
        auto next = std::make_shared<Search>();
        next->root = current_path_;
        next->identity = directory_;
        next->generation = navigation_;
        next->trash = trash_root_;
        next->position_source = job->position_source;
        next->collection_relative = job->relative_import || job->collection_relative;
        next->recheck = job->recheck;
        for (const auto &row : job->documents) next->paths.push_back({{row.full_path, row.version, row.parent},
            row.match_line, row.match_column, row.record, false, row.position_encoding(), row.position_expected});
        return start_manifest(next);
    }
    cancel_open();
    if (!recursive_) {
        if (scan_ || batch_timer_) dirty_ = true;
        local_files_.swap(files_);
        recursive_ = true;
    }
    stop_search();
    collection_ = true;
    filters_ = {};
    criteria_.reset();
    if (!job->recheck) {
        collection_source_ = job->source ? job->source : job->position_source;
        relative_collection_ = job->relative_import || job->collection_relative;
    }
    position_source_ = job->position_source;
    refresh_results_ = false;
    error_.clear();
    auto top = replace_entries(job->documents, job->recheck);
    search_status_ = tr("Collection · select documents to open · Esc to exit", "Kolekcja · wybierz dokumenty do otwarcia · Esc kończy");
    if (!job->recheck) search_->set_text({});
    search_->set_placeholder(tr("Filter collection", "Filtruj kolekcję"));
    recursive_btn_->set_text(tr("Close collection  Esc", "Zamknij kolekcję  Esc"));
    recursive_btn_->set_style(ButtonStyle::Primary);
    list_->set_grid(false);
    update_filter({}, job->recheck, top);
    layout_controls();
    list_->set_focus();
    if (job_) search_timer_ = Application::instance()->set_interval(60, [this] { poll_search(); });
}

void OccurrencePanel::display(FileItem document, size_t page, bool back) {
    item = std::move(document);
    number = page;
    prev->set_enabled(number != 0);
    next->set_enabled(back || item.occurrences->more);
    for (auto &b : {mark, save, open, choose}) b->set_enabled(true);
    rows->set_enabled(true);
    refresh_rows(back ? int(item.occurrences->hits.size()) - 1 : 0);
}

void OccurrencePanel::toggle_mark() {
    size_t i = rows->selected();
    if (!mark->is_enabled() || !item.occurrences || i >= item.occurrences->hits.size()) return;
    const auto &hit = item.occurrences->hits[i];
    if (!marked.erase(hit.offset)) {
        if (marked.size() == DocumentManifest::max_paths) {
            caption = tr("4096 matches marked. Unmark a match before adding another.", "Zaznaczono 4096 trafień. Odznacz jedno przed dodaniem kolejnego.");
            return update();
        }
        marked.emplace(hit.offset, EditorPosition{hit.line, hit.column, hit.nano_column, hit.encoding});
    }
    refresh_rows(i);
}

void OccurrencePanel::refresh_rows(int selected) {
    const auto &matches = *item.occurrences;
    std::vector<LocalRow> entries;
    for (const auto &hit : matches.hits) {
        auto title = std::to_string(number * OccurrencePage::limit + entries.size() + 1) +
            tr(" · Line ", " · Wiersz ") + std::to_string(hit.line) + ":" + std::to_string(hit.column);
        if (!hit.encoding.empty()) title += tr(" · Import as ", " · Importuj jako ") + hit.encoding;
        if (hit.nano_column && hit.nano_column != hit.column)
            title += tr(" · nano column ", " · kolumna nano ") + std::to_string(hit.nano_column);
        if (marked.count(hit.offset)) title = "[x] " + title;
        entries.push_back({title, hit.excerpt, "szpontedit"});
    }
    caption = tr("Page ", "Strona ") + std::to_string(number + 1) + " · " + std::to_string(marked.size()) +
              tr(" marked across pages · M toggles mark · ←/→ pages · Enter opens · Esc closes", " zazn. na stronach · M zaznacza · ←/→ strony · Enter otwiera · Esc zamyka");
    save->set_text(marked.empty() ? tr("Export hit…", "Eksportuj trafienie…") : tr("Export marked…", "Eksportuj zaznaczone…"));
    open->set_text(marked.empty() ? tr("Open", "Otwórz") : tr("Open marked", "Otwórz zaznaczone"));
    rows->set_entries(std::move(entries));
    rows->set_selected(selected, false);
    rows->set_focus();
    update();
}

void SzponterWindow::show_occurrences() {
    FileItem item;
    if (request_ || closing_ || opening_ || manifest_ || executor_.active() || waiting_ || editing_name() || search_->text().empty()) return;
    if (!selected_item(item) || !item.occurrences) return paste_status(tr("Select one document text result.", "Wybierz jeden wynik tekstowy."));
    if (!OpenJob::present(item)) return restart_search();
    occurrences_->set_visible(true);
    set_focus_scope(occurrences_.get());
    occurrences_->display(std::move(item), 0, false);
}

void SzponterWindow::close_occurrences() {
    if (page_job_) page_job_->cancelled = true;
    if (!occurrences_->is_visible()) return;
    occurrences_->set_visible(false);
    occurrences_->item = {};
    occurrences_->marked.clear();
    if (!session_panel_->reviewing) {
        set_focus_scope(nullptr);
        if (!closing_) focus_files();
    }
    update();
}

void SzponterWindow::change_page(bool back) {
    auto &panel = *occurrences_;
    if (page_job_ || !panel.is_visible() || !(back ? panel.prev : panel.next)->is_enabled()) return;
    const auto &hits = panel.item.occurrences->hits;
    page_job_ = std::make_unique<Search>();
    page_job_->page_item = panel.item;
    page_job_->backwards = back;
    page_job_->boundary = (back ? hits.front() : hits.back()).offset;
    page_job_->exact = match_case_;
    page_job_->prepare(trim(search_->text()));
    if (int rc = page_job_->start()) {
        page_job_.reset();
        panel.caption = tr("Cannot read matches: ", "Nie można odczytać trafień: ") + error_text(rc);
        return panel.update();
    }
    panel.caption = tr("Checking document and loading matches… · Esc to cancel", "Sprawdzanie dokumentu i wczytywanie trafień… · Esc anuluje");
    for (auto &b : {panel.prev, panel.next, panel.open, panel.choose, panel.mark, panel.save}) b->set_enabled(false);
    panel.rows->set_enabled(false);
    panel.update();
    page_timer_ = Application::instance()->set_interval(40, [this] {
        if (!page_job_->done) return;
        Application::instance()->cancel_timer(page_timer_);
        page_timer_ = 0;
        auto job = std::move(page_job_);
        if (job->cancelled || !occurrences_->is_visible()) return;
        if (!job->page_item) {
            auto &panel = *occurrences_;
            panel.caption = tr("Document changed or unavailable. Open or export marked positions to review them.",
                               "Dokument zmieniony lub niedostępny. Otwórz lub eksportuj zaznaczone pozycje, aby je sprawdzić.");
            for (auto &b : {panel.open, panel.choose, panel.mark, panel.save}) b->set_enabled(true);
            panel.rows->set_enabled(true);
            return panel.update();
        }
        auto n = occurrences_->number;
        occurrences_->display(std::move(*job->page_item), job->backwards ? n - 1 : n + 1, job->backwards);
    });
}

void SzponterWindow::open_occurrence(bool choose, bool save) {
    auto &panel = *occurrences_;
    if (!panel.is_visible() || (page_job_ && !page_job_->cancelled)) return;
    size_t index = panel.rows->selected();
    auto item = panel.item;
    if (index >= item.occurrences->hits.size()) return;
    if (save) return pick_manifest(true, false, true, &panel);
    item.occurrences->hits[index].select(item);
    item.occurrences.reset();
    auto marked = std::move(panel.marked);
    close_occurrences();
    std::vector<FileItem> selection;
    for (const auto &[offset, point] : marked) {
        item.match_line = point.line;
        item.match_column = point.column;
        item.nano_column = point.nano_column;
        item.match_encoding = point.encoding;
        selection.push_back(item);
    }
    if (selection.empty()) selection.push_back(std::move(item));
    open_positions(std::move(selection), choose);
}

void SzponterWindow::open_positions(std::vector<FileItem> items, bool choose) {
    if (manifest_) return;
    if (std::none_of(items.begin(), items.end(), [](const auto &item) {
        return item.match_line && !DocumentManifest::current({item.full_path, item.version, item.parent});
    })) return begin_open(std::move(items), choose);
    if (std::any_of(items.begin(), items.end(), [](const auto &item) { return bool(item.occurrences); })) {
        // The preview is only one page. A different revision must be searched
        // from the beginning, never expanded from an obsolete page boundary.
        return dialog_->present(tr("Search results changed", "Wyniki wyszukiwania zmieniły się"),
            tr("Repeat the search and select matches in the current documents.",
               "Powtórz wyszukiwanie i wybierz trafienia w aktualnych dokumentach."),
            tr("Search again", "Szukaj ponownie"), [this] { restart_search(); });
    }
    auto job = std::make_shared<Search>();
    job->root = current_path_;
    job->identity = directory_;
    job->generation = navigation_;
    job->trash = trash_root_;
    job->position_source = position_source_;
    job->opening_positions = true;
    job->choose_position_app = choose;
    for (const auto &item : items) {
        if (!item.match_line || !item.version.filesystem)
            return paste_status(tr("Select current matches again.", "Zaznacz aktualne trafienia ponownie."));
        job->paths.push_back({{item.full_path, item.version, item.parent}, item.match_line, item.match_column,
            item.record, false, item.position_encoding(), item.version});
    }
    start_manifest(job);
}

bool SzponterWindow::drained() const {
    return !executor_.active() && !opening_ && !bookmark_edit_ && !searches_->busy() &&
           (!job_ || job_->done) && (!page_job_ || page_job_->done) && (!retired_sort_ || retired_sort_->done);
}

void SzponterWindow::stop_search(bool keep_occurrences) {
    if (!keep_occurrences) close_occurrences();
    cancel_scan();
    resort_results_ = false;
    ++query_generation_;
    search_pending_ = false;
    if (job_) job_->cancelled = true;
    if (search_timer_) Application::instance()->cancel_timer(search_timer_);
    search_timer_ = 0;
}

void SzponterWindow::show_searches() {
    if (closing_ || request_ || executor_.active() || waiting_ || editing_name() || opening_ || manifest_ ||
        pending_created_.filesystem || !pending_selection_.empty() || searches_->busy()) return;
    SavedSearches::Definition current;
    if (!unavailable_ && !protected_path(current_path_)) current.base = {current_path_, directory_};
    current.query = collection_ ? std::string{} : trim(search_->text());
    current.contents = !recursive_ || collection_ || search_contents_;
    current.exact = match_case_;
    current.hidden = show_hidden_;
    if (recursive_ && !collection_) current.filters = filters_;
    searches_->open(std::move(current));
    set_focus_scope(searches_.get());
}

void SzponterWindow::run_saved_search() {
    auto d = searches_->selected();
    if (!d || closing_ || request_ || executor_.active() || waiting_) return;
    if (protected_path(d->base.path))
        return searches_->notify(tr("Invalid base. Open a replacement and choose Use this folder.", "Błędna baza. Otwórz zamiennik i wybierz Użyj tego katalogu."));
    searches_->close->on_click();
    load_directory(d->base.path);
    request_->identity = d->base.identity;
    request_->opened = true;
    request_->saved_search = *d;
}

void SzponterWindow::toggle_search() {
    if (!recursive_) {
        if (request_ || unavailable_ || current_path_.empty() || protected_path(current_path_) ||
            executor_.active() || pending_created_.filesystem || !pending_selection_.empty() || waiting_ || editing_name()) return;
        if (scan_ || batch_timer_) dirty_ = true;
        local_files_.swap(files_);
        recursive_ = true;
        restart_search();
        search_->set_focus();
    } else {
        collection_ = false;
        relative_collection_ = false;
        position_source_.reset();
        collection_source_.reset();
        recursive_ = false;
        filters_ = {};
        if (restore_search_hidden_) {
            restore_search_hidden_ = false;
            show_hidden_ = hidden_preference_;
            sync_view_controls();
        }
        restart_search();
        local_files_.swap(files_);
        search_->set_text({});
        update_filter();
        if (dirty_) schedule_scan();
    }
    recursive_btn_->set_text(recursive_ ? tr("End search  Esc", "Zakończ wyszukiwanie  Esc") : tr("Search subfolders  Ctrl+Shift+F", "Przeszukaj podkatalogi  Ctrl+Shift+F"));
    recursive_btn_->set_style(recursive_ ? ButtonStyle::Primary : ButtonStyle::Default);
    if (!recursive_) search_->set_placeholder(tr("Filter files", "Filtruj pliki"));
    list_->set_grid(!recursive_ && grid_);
    layout_controls();
}

bool SzponterWindow::refresh_calendar() {
    if (closing_) return false;
    const bool changed = !calendar_.current();
    if (changed) {
        calendar_.refresh();
        refresh_file_rows();
        if (properties_->is_visible()) properties_->refresh(true);
        if (documents_->is_visible()) documents_->update();
        if (report_->is_visible() && report_->pending.operation == Operation::History)
            report_->arrange(report_->bounds());
    }
    if (!recursive_ || collection_ || filters_.modified.empty()) return false;
    // A failed zone load leaves no criteria. Retry that search when a new
    // account zone becomes available, even if the worker already finished.
    if (criteria_ ? criteria_->current() : !changed) return false;
    restart_search(true);
    return true;
}

bool SzponterWindow::current_result(const FileItem &item, const file_version_t &version) const {
    if (!recursive_ || collection_) return true;
    if (!same_version(item.version, version) || !DocumentManifest::current({item.full_path, version, item.parent})) return false;
    if (!filters_.active()) return true;
    struct stat st{};
    return criteria_ && criteria_->current() && !lstat(item.full_path.c_str(), &st) && S_ISREG(st.st_mode) &&
           st.st_size >= 0 && size_t(st.st_size) == item.size && st.st_mtim.tv_sec == item.modified.tv_sec &&
           st.st_mtim.tv_nsec == item.modified.tv_nsec && criteria_->matches(st.st_size, st.st_mtim.tv_sec);
}

void SzponterWindow::restart_search(bool preserve) {
    if (collection_) return;
    // Do not turn the first hit of a different calendar day into an implicit
    // replacement for the user's selection, even on a background rescan.
    const bool expired = criteria_ && !criteria_->current();
    if (!preserve || expired) {
        require_reselection_ = expired;
        criteria_.reset();
    }
    if (!(expired && preserve) && (queued_open_ || (opening_ && opening_->step != OpenJob::Step::Save))) cancel_open();
    stop_search(expired && preserve);
    if (expired && preserve) {
        // Remove obsolete hits immediately, keeping identities and the scroll
        // anchor for survivors until the new traversal finds additional rows.
        auto snapshot = std::make_shared<DocumentCriteria>();
        if (snapshot->prepare(filters_, calendar_)) criteria_ = std::move(snapshot);
        std::vector<FileItem> kept;
        for (const auto &item : files_)
            if (criteria_ && criteria_->matches(item.size, item.modified.tv_sec)) kept.push_back(item);
        auto top = replace_entries(kept, true);
        update_filter({}, true, top);
    }
    error_.clear();
    search_incomplete_ = true;
    if (recursive_) search_->set_placeholder(search_contents_ ? tr("Search document text", "Szukaj tekstu w dokumentach") : tr("Search file names", "Szukaj nazw plików"));
    auto query = trim(search_->text());
    search_pending_ = recursive_ && !query.empty();
    search_status_ = search_pending_ ? tr("Searching…", "Wyszukiwanie…") : search_contents_ ? tr("Type text to find in documents", "Podaj tekst do znalezienia w dokumentach") :
                     tr("Type a file name to search this folder and its subfolders", "Podaj nazwę pliku do wyszukania tu i w podkatalogach");
    if (search_pending_ && (query.size() > Search::max_query || !Utf8::valid(query))) {
        search_pending_ = false;
        search_status_ = tr("Enter a valid UTF-8 query up to 1024 bytes", "Podaj poprawne zapytanie UTF-8 do 1024 bajtów");
    }
    // A partial refresh cannot distinguish a removed selection from a match
    // farther down the traversal. Keep the old snapshot until the walk ends.
    refresh_results_ = preserve && search_pending_ && !files_.empty();
    if (refresh_results_) update(status_);
    else {
        files_.clear();
        update_filter();
    }
    if (job_ || search_pending_) {
        search_timer_ = Application::instance()->set_interval(60, [this, generation = query_generation_] {
            if (generation == query_generation_) poll_search();
        });
    }
}

void SzponterWindow::poll_search() {
    // Never wait for directory I/O on a keystroke or navigation. Coalesce
    // edits while the previous generation unwinds its open directories.
    if (job_ && job_->generation != query_generation_) {
        if (!job_->done) return;
        job_.reset();
    }
    // After leaving recursive mode this timer only reaps the old traversal.
    // A directory scan may already be using scan_ again.
    if (!recursive_) {
        Application::instance()->cancel_timer(search_timer_);
        search_timer_ = 0;
        return;
    }
    if (search_pending_) {
        search_pending_ = false;
        job_ = std::make_unique<Search>();
        job_->generation = query_generation_;
        job_->root = current_path_;
        job_->identity = directory_;
        job_->trash = trash_root_;
        job_->hidden = show_hidden_;
        job_->contents = search_contents_;
        if (filters_.active() && !criteria_) {
            auto snapshot = std::make_shared<DocumentCriteria>();
            if (snapshot->prepare(filters_, calendar_)) criteria_ = std::move(snapshot);
            else job_->message = tr("Cannot load the search calendar.", "Nie można wczytać kalendarza wyszukiwania.");
        }
        job_->criteria = criteria_;
        job_->exact = match_case_;
        job_->prepare(trim(search_->text()));
        if (int rc = job_->start()) {
            job_.reset();
            paste_status(tr("Cannot start search: ", "Nie można rozpocząć wyszukiwania: ") + error_text(rc));
        }
    }
    bool done = !job_ || job_->done.load();
    size_t count = job_ ? job_->published.load() : files_.size();
    // Observe the calendar even during a long walk with no matches yet.
    if (refresh_calendar()) return;
    if (!scan_ && refresh_results_ && job_ && done) {
        refresh_results_ = resort_results_ = false;
        scan_ = std::make_unique<Scan>();
        scan_->entries.reserve(count);
        for (size_t i = 0; i < count; ++i) scan_->entries.push_back(std::move(job_->hits[i]));
    } else if (!scan_ && (resort_results_ || (!refresh_results_ && count > files_.size()))) {
        resort_results_ = false;
        scan_ = std::make_unique<Scan>();
        scan_->entries.reserve(count);
        scan_->entries = files_;
        if (!refresh_results_)
            for (size_t i = files_.size(); i < count; ++i) scan_->entries.push_back(std::move(job_->hits[i]));
    }
    if (scan_) {
        if (!sort_ready(*scan_)) return;
        if (scan_->error) {
            paste_status(tr("Cannot sort results: ", "Nie można posortować wyników: ") + error_text(scan_->error));
            stop_search();
            return;
        }
        bool preserve = !files_.empty();
        auto top = replace_entries(scan_->entries, preserve);
        scan_.reset();
        update_filter({}, preserve || require_reselection_, top);
    }
    if (job_) {
        if (!done || refresh_results_ || files_.size() != count) return;
        search_incomplete_ = count == Search::limit || job_->incomplete || !job_->message.empty();
        search_status_ = count == Search::limit ? tr("Result limit reached — refine search", "Limit wyników — zawęź wyszukiwanie") :
            job_->incomplete ? tr("Incomplete search — some files or folders skipped", "Niepełne wyniki — pominięto pliki lub katalogi") : tr("Search finished", "Wyszukiwanie zakończone");
        if (!job_->message.empty()) search_status_ = job_->message;
        job_.reset();
        update(status_);
    }
    Application::instance()->cancel_timer(search_timer_);
    search_timer_ = 0;
}

void SzponterWindow::reveal_result() {
    FileItem item;
    if (!selected_item(item)) return paste_status(tr("Select one search result.", "Wybierz jeden wynik."));
    if (!OpenJob::present(item)) return paste_status(tr("The selected file changed or is unreadable.", "Wybrany plik zmieniony lub nieczytelny."));
    auto parent = normalize_path(item.full_path.substr(0, item.full_path.find_last_of('/')));
    load_directory(parent, Route::Open, -1, item.name);
    request_->reveal = std::make_unique<FileItem>(std::move(item));
    list_->set_focus();
}

void SzponterWindow::stop_monitor() {
    cancel_scan();
    request_.reset();
    stop_watch();
    pending_select_.clear();
    pending_created_ = {};
    pending_selection_.clear();
    dirty_ = false;
}

void SzponterWindow::stop_watch() {
    ++monitor_epoch_;
    auto *app = Application::instance();
    if (watch_fd_ >= 0) {
        app->unwatch_fd(watch_fd_);
        ::close(watch_fd_);
        watch_fd_ = -1;
    }
    if (poll_timer_) app->cancel_timer(poll_timer_);
    poll_timer_ = 0;
}

void SzponterWindow::cancel_scan() {
    ++scan_generation_;
    auto *app = Application::instance();
    if (batch_timer_) app->cancel_timer(batch_timer_);
    if (slice_timer_) app->cancel_timer(slice_timer_);
    batch_timer_ = slice_timer_ = 0;
    if (scan_ && scan_->sorting) {
        scan_->sorting->cancelled = true;
        retired_sort_ = std::move(scan_->sorting);
    }
    scan_.reset();
}

bool SzponterWindow::current_directory() const {
    return !unavailable_ && !current_path_.empty() && directory_matches(current_path_, directory_);
}

void SzponterWindow::start_monitor(int fd) {
    auto *app = Application::instance();
    watch_fd_ = fd;
    auto epoch = monitor_epoch_;
    if (fd >= 0) app->watch_fd(fd, [this, epoch] {
        if (epoch == monitor_epoch_) drain_events();
    });
    poll_timer_ = app->set_interval(1500, [this, epoch] {
        if (epoch != monitor_epoch_) return;
        if (refresh_calendar()) return;
        refresh_trashes();
        refresh_bookmarks();
        file_version_t now{};
        if (!unavailable_ && directory_.filesystem &&
            (!directory_version(current_path_, now) || !same_object(directory_, now))) {
            unavailable();
            return;
        }
        if (scan_ || batch_timer_) return;
        // A partial paste transfers clipboard ownership to the destination
        // window. Later retries in subfolders do not notify the root watch.
        if (recursive_ && !collection_ && !job_ && !search_pending_ && !request_ && !files_.empty()) {
            auto count = std::min<size_t>(32, files_.size());
            while (count--) {
                search_check_ %= files_.size();
                const auto &hit = files_[search_check_++];
                if (criteria_ ? !current_result(hit, hit.version) : !still_present(hit)) return restart_search(true);
            }
        }
        // Child writes need not advance the parent directory counter.
        if (watch_fd_ < 0 || unavailable_ || !directory_.filesystem ||
            !same_version(directory_, now) || ++checks_ >= 8) schedule_scan();
    });
}

void SzponterWindow::unavailable() {
    cancel_open();
    if (recursive_) toggle_search();
    // Losing the source must not cancel a move to another directory.
    auto next = std::move(request_);
    stop_monitor();
    if (!unavailable_) {
        if (!detached_ && history_index_ >= 0) {
            auto saved = location();
            if (!saved.history.empty()) {
                saved.history[saved.index].deferred = true;
                detached_ = std::move(saved);
                navigated();
            }
        }
        if (executor_.creating()) executor_.cancel();
        ++navigation_;
        unavailable_ = true;
        bookmark_state();
        set_file_drop_handler({});
        waiting_ = false;
        X11Backend::instance().cancel_pastes(this);
        paste_btn_->set_enabled(false);
        terminal_btn_->set_enabled(false);
        if (editing_name()) end_name_edit();
        if (!conflict_dialog_ && dialog_->is_visible()) dialog_->dismiss();
        if (chooser_->is_visible()) chooser_->cancel->on_click();
        files_.clear();
        update_filter();
    }
    start_monitor(-1);
    if (next && next->target != current_path_) {
        request_ = std::move(next);
        begin_navigation(1);
    } else if (next) restore_location();
}

void SzponterWindow::drain_events() {
    char buffer[4096];
    bool changed = false, lost = false;
    for (int batch = 0; batch < 8 && !lost; ++batch) {
        ssize_t n = read(watch_fd_, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n <= 0) { lost = true; break; }
        size_t left = static_cast<size_t>(n);
        while (left >= sizeof(inotify_event)) {
            inotify_event event;
            memcpy(&event, buffer + n - left, sizeof(event));
            left -= sizeof(event);
            if (event.len > left) { lost = true; break; }
            left -= event.len;
            if (event.mask & (IN_MOVE_SELF | IN_DELETE_SELF | IN_UNMOUNT | IN_IGNORED)) {
                unavailable();
                schedule_scan();
                return;
            }
            if (event.mask & IN_Q_OVERFLOW) lost = true;
            changed = true;
        }
        if (left) lost = true;
    }
    if (lost) {
        // Overflow may also have hidden IN_IGNORED. Re-arm before reading.
        stop_watch();
        start_monitor(-1);
    }
    if (changed || lost) {
        schedule_scan();
        if (recursive_) restart_search(true);
    }
}

void SzponterWindow::schedule_scan() {
    if (current_path_.empty()) return;
    // Events on the published watch belong to the old view. Replay them
    // if navigation fails; the candidate queues its own events until commit.
    if (request_ || recursive_) { dirty_ = true; return; }
    auto *app = Application::instance();
    cancel_scan();
    dirty_ = false;
    auto generation = scan_generation_;
    auto navigation = navigation_;
    auto target = current_path_;
    auto epoch = monitor_epoch_;
    batch_timer_ = app->set_timeout(140, [this, epoch, generation, navigation, target] {
        if (epoch != monitor_epoch_ || generation != scan_generation_ ||
            navigation != navigation_ || target != current_path_) return;
        batch_timer_ = 0;
        if (watch_fd_ < 0) {
            int fd = watch_directory(target);
            if (fd >= 0) {
                stop_watch();
                cancel_scan();
                start_monitor(fd);
            }
        }
        scan_ = std::make_unique<Scan>(target, trash_for(target));
        // Re-arming the watch above advances the generation in cancel_scan().
        scan_->generation = scan_generation_;
        scan_->navigation = navigation;
        scan_slice();
    });
}

void SzponterWindow::scan_slice() {
    // Yield between batches even on a directory with thousands of entries.
    for (int i = 0; i < 48; ++i) {
        if (scan_->dir && scan_->next()) continue;
        if (!sort_ready(*scan_)) break;
        auto completed = std::move(scan_);
        if (completed->generation != scan_generation_ || completed->navigation != navigation_) return;
        completed->validate();
        if (request_) {
            if (completed->target == request_->target) finish_navigation(*completed);
            return;
        }
        if (completed->target != current_path_) return;
        if (unavailable_ && !completed->error) {
            if (!same_object(directory_, completed->version)) return unavailable();
            if (detached_) {
                const auto &entry = detached_->history[detached_->index];
                if (entry.deferred && entry.path == current_path_ && entry.matches(completed->version))
                    return restore_window(*detached_);
            }
        }
        if (!unavailable_ && ((completed->error && completed->error != EAGAIN && !completed->trash.empty()) ||
            (completed->error ? !current_directory() : !same_object(directory_, completed->version)))) {
            unavailable();
            return;
        }
        if (!completed->error) apply_scan(*completed, true);
        else if (unavailable_) { unavailable(); return; }
        else if (completed->error == EAGAIN) dirty_ = true;
        else {
            pending_select_.clear();
            pending_created_ = {};
            pending_selection_.clear();
            checks_ = 8;
        }
        if (dirty_) {
            dirty_ = false;
            schedule_scan();
        }
        return;
    }
    slice_timer_ = Application::instance()->set_timeout(scan_->dir ? 1 : 10, [this, generation = scan_->generation] {
        if (generation != scan_generation_) return;
        slice_timer_ = 0;
        scan_slice();
    });
}

std::string SzponterWindow::replace_entries(std::vector<FileItem> &entries, bool preserve) {
    std::string top;
    if (preserve) {
        size_t first = list_->first_visible();
        if (first < visible_.size()) top = files_[visible_[first]].row_key();
        // Sorts and rechecks keep original record numbers. update_filter drops
        // unavailable rows; path or inode matching would merge repeated hits.
        if (position_source_) {
            files_.swap(entries);
            return top;
        }
        using Identity = std::tuple<unsigned long, unsigned long, unsigned long>;
        auto identity = [](const file_version_t &v) { return Identity{v.filesystem, v.inode, v.generation}; };
        struct Match {
            size_t old_count{}, new_count{};
            const FileItem *candidate{};
        };
        // Only index tracked identities. Hard links require an exact path unless
        // there is a single unambiguous source and destination for a rename.
        std::map<Identity, Match> tracked;
        std::map<std::string, const FileItem *> paths;
        for (const auto &old : files_) {
            if (old.full_path == top || old.full_path == cursor_ || old.full_path == anchor_ || selected_.count(old.full_path)) {
                tracked.try_emplace(identity(old.version));
                paths.emplace(old.full_path, nullptr);
            }
        }
        for (const auto &old : files_) {
            auto it = tracked.find(identity(old.version));
            if (it != tracked.end()) ++it->second.old_count;
        }
        for (const auto &entry : entries) {
            auto it = tracked.find(identity(entry.version));
            if (it == tracked.end()) continue;
            ++it->second.new_count;
            it->second.candidate = &entry;
            auto path = paths.find(entry.full_path);
            if (path != paths.end()) path->second = &entry;
        }
        std::map<std::string, file_version_t> kept;
        std::string cursor, anchor, new_top;
        for (const auto &old : files_) {
            auto path = paths.find(old.full_path);
            if (path == paths.end()) continue;
            auto match = path->second;
            if (!match || !same_object(old.version, match->version)) {
                const auto &id = tracked.at(identity(old.version));
                match = old.version.filesystem && id.old_count == 1 && id.new_count == 1 ? id.candidate : nullptr;
            }
            if (!match) continue;
            // A background refresh must not silently approve new bytes for
            // a multi-document action, even in an ordinary directory.
            if (selected_.count(old.full_path) && ((!recursive_ && selected_.size() == 1) ||
                (old.full_path == match->full_path && same_version(old.version, match->version) &&
                 (!old.target_version.filesystem || same_version(old.target_version, match->target_version)) &&
                 same_object(old.parent, match->parent))))
                kept[match->full_path] = match->version;
            if (old.full_path == cursor_) cursor = match->full_path;
            if (old.full_path == anchor_) anchor = match->full_path;
            if (old.full_path == top) new_top = match->full_path;
        }
        top = std::move(new_top);
        selected_.swap(kept);
        cursor_ = std::move(cursor);
        anchor_ = std::move(anchor);
    } else {
        selected_.clear();
        anchor_.clear();
        cursor_.clear();
    }
    files_.swap(entries);
    return top;
}

void SzponterWindow::apply_scan(Scan &scan, bool preserve_view) {
    std::string restore;
    auto top = replace_entries(scan.entries, preserve_view && same_object(directory_, scan.version));
    directory_ = scan.version;
    if (!preserve_view || unavailable_) {
        // Rebinding cancels any XDND selection conversion for the previous folder.
        if (!directory_.filesystem || protected_path(current_path_)) set_file_drop_handler({});
        else set_file_drop_handler([this](const auto &paths) { return receive_drop(paths); });
    }
    checks_ = 0;
    if (unavailable_) {
        paste_btn_->set_enabled(!executor_.active() && !waiting_);
        terminal_btn_->set_enabled(true);
    }
    unavailable_ = false;
    bookmark_state();
    if (!pending_selection_.empty()) {
        // Clearing a filter can synchronously rebuild the old selection.
        std::map<std::string, file_version_t> matches;
        std::string first;
        for (const auto &entry : files_) {
            auto expected = pending_selection_.find(entry.full_path);
            if (expected == pending_selection_.end() || !same_object(expected->second, entry.version) || !still_present(entry)) continue;
            reveal_name(entry.name);
            matches.emplace(entry.full_path, entry.version);
            if (first.empty()) first = entry.full_path;
        }
        selected_.swap(matches);
        anchor_ = cursor_ = selected_.count(pending_select_) ? pending_select_ : first;
        first_selected_ = anchor_;
        pending_select_.clear();
        pending_selection_.clear();
        // Never fall back to selecting the first row if all tracked objects disappeared.
        return update_filter({}, selected_.empty(), top);
    }
    if (!pending_select_.empty()) {
        restore = std::move(pending_select_);
        pending_select_.clear();
        if (pending_created_.filesystem) {
            auto found = std::find_if(files_.begin(), files_.end(), [&](const auto &entry) {
                return entry.name == restore && same_object(entry.version, pending_created_);
            });
            pending_created_ = {};
            if (found == files_.end() || !still_present(*found)) {
                selected_.clear();
                cursor_.clear();
                anchor_.clear();
                if (error_.empty()) error_ = tr("Created item was moved or replaced.", "Utworzony element przeniesiony lub podmieniony.");
                return update_filter({}, true);
            }
            // Filters may have changed while the worker or the scan was running.
            reveal_name(restore);
            if (created_open_id_ && created_open_id_ == open_id_ && S_ISREG(found->mode))
                begin_open({*found}, false);
        }
        preserve_view = false; // Scroll to the requested entry, even outside the old viewport.
    }
    update_filter(restore, preserve_view, top);
}

void SzponterWindow::load_directory(const std::string &path, Route route, int index, const std::string &select) {
    if (path.empty()) return;
    cancel_open();
    if (executor_.creating()) executor_.cancel();
    if (editing_name()) end_name_edit();
    if (collection_ && route == Route::Refresh) {
        if (manifest_) return;
        auto check = std::make_shared<Search>();
        check->identity = directory_;
        check->generation = navigation_;
        check->trash = trash_root_;
        check->recheck = true;
        check->position_source = position_source_;
        for (const auto &item : files_) check->paths.push_back({{item.full_path, item.version, item.parent},
            item.match_line, item.match_column, item.record, false, item.position_encoding(), item.version});
        return start_manifest(std::move(check));
    }
    if (recursive_ && route == Route::Refresh) return restart_search(true);
    if (recursive_) toggle_search();
    auto next = std::make_unique<Navigation>();
    next->target = normalize_path(path);
    next->route = route;
    next->index = index;
    next->search = search_->text();
    next->input = path_->text();
    next->select = select;
    if (route == Route::Refresh && history_index_ >= 0) {
        next->identity = directory_;
        next->opened = true;
    }
    if (!request_ && (scan_ || batch_timer_)) dirty_ = true;
    ++request_serial_;
    request_ = std::move(next);
    navigation_state();
    begin_navigation(1);
    update(status_);
}

void SzponterWindow::begin_navigation(int delay) {
    cancel_scan();
    if (request_->candidate >= 0) {
        ::close(request_->candidate);
        request_->candidate = -1;
    }
    auto generation = scan_generation_;
    auto navigation = navigation_;
    batch_timer_ = Application::instance()->set_timeout(delay, [this, generation, navigation] {
        if (generation != scan_generation_ || navigation != navigation_ || !request_) return;
        batch_timer_ = 0;
        auto &next = *request_;
        next.candidate = watch_directory(next.target);
        bool replay = next.saved_search || next.route == Route::Restore || next.route == Route::History;
        scan_ = std::make_unique<Scan>(next.target, trash_for(next.target), replay, AT_FDCWD, next.tree.get());
        if (next.saved_search && !scan_->error) {
            if (!Session::confirm(next.saved_search->base, true)) scan_->error = ENOENT;
        } else if (replay && !scan_->error && access(next.target.c_str(), R_OK | X_OK)) scan_->error = errno;
        scan_->generation = generation;
        scan_->navigation = navigation;
        if (!scan_->error) {
            if (next.opened && !same_object(next.identity, scan_->version)) scan_->error = ENOENT;
            next.identity = scan_->version;
            next.opened = true;
        }
        scan_slice();
    });
}

void SzponterWindow::finish_navigation(Scan &scan) {
    if (scan.error == EAGAIN) return begin_navigation(140);
    auto next = std::move(request_);
    const auto &target = next->target;
    bool same_dir = current_path_ == target;
    if (!scan.error && next->tree) {
        int fd = FileOperations::open_directory_tree(*next->tree);
        if (fd < 0 || ::close(fd)) scan.error = errno;
    }
    if (!scan.error && next->reveal) {
        auto &item = *next->reveal;
        if (!OpenJob::present(item) || std::none_of(scan.entries.begin(), scan.entries.end(), [&](const auto &entry) {
                return entry.full_path == item.full_path && same_version(entry.version, item.version);
            })) scan.error = ENOENT;
    }
    if (scan.error) {
        if (next->route == Route::Restore) {
            // A failed repair must not publish its proposed path or identity.
            if (next->startup) {
                detached_ = std::move(next->saved);
                detached_->history[detached_->index].deferred = true;
                navigated();
                auto home = resolve_path(home_dir_);
                return load_directory(home == target ? "/" : home, Route::Initial);
            }
        }
        if (next->route == Route::History && next->index != history_index_) {
            int direction = next->index < history_index_ ? -1 : 1;
            history_[next->index].deferred = true;
            navigated();
            int adjacent = next->index + direction;
            if (adjacent >= 0 && adjacent < static_cast<int>(history_.size())) return visit(adjacent - history_index_);
            if (unavailable_) return load_directory(resolve_path(home_dir_), Route::Initial);
        }
        if (next->route == Route::Initial && target != "/")
            return load_directory("/");
        if (next->route == Route::Parent && unavailable_ && target != "/")
            return load_directory(normalize_path(target.substr(0, target.find_last_of('/'))), Route::Parent);
        if (same_dir && !current_directory()) unavailable();
        else if (same_dir || dirty_) schedule_scan();
        if (path_->text() == next->input) path_->set_text(current_path_);
        if (next->saved_search) {
            restore_location();
            error_ = tr("Search folder unavailable or changed. Open its replacement → Saved searches → Use this folder.", "Katalog wyszukiwania niedostępny lub zmieniony. Otwórz zamiennik → Zapisane wyszukiwania → Użyj tego katalogu.");
        } else if (next->route == Route::Restore || next->route == Route::History) {
            restore_location();
            error_ = tr("Folder unavailable or changed. More → Repair places and session…", "Katalog niedostępny lub zmieniony. Więcej → Napraw miejsca i sesję…");
        } else if (next->route == Route::Bookmark) {
            navigation_state(); // Keep the failed bookmark selected for retry or removal.
            review_places(target);
            error_ = tr("Bookmark unavailable or changed. More → Repair places and session — ", "Zakładka niedostępna lub zmieniona. Więcej → Napraw miejsca i sesję — ") + target;
        } else {
            restore_location();
            error_ = (same_dir ? tr("Could not refresh \"", "Nie można odświeżyć \"") : tr("Could not open \"", "Nie można otworzyć \"")) + target + "\": " + error_text(scan.error);
        }
        update();
        return;
    }
    // Only the winning request may truncate forward history or move its cursor.
    if (history_index_ >= 0) remember_selection(history_[history_index_]);
    bool restoring = next->route == Route::Restore || next->route == Route::History;
    if (!restoring && !detached_ && history_index_ >= 0) {
        // Branching, rebinding or rolling the history limit must not evict a
        // deferred slot. Keep its complete chain while browsing the new branch.
        bool branch = history_[history_index_].path != target;
        bool reset = !branch && !history_[history_index_].matches(scan.version);
        if (reset || (branch && (history_.size() >= Session::max_history ||
            std::any_of(history_.begin() + history_index_ + 1, history_.end(), [](auto &e) { return e.deferred; })))) {
            auto saved = location();
            if (saved.pending()) {
                detached_ = std::move(saved);
                history_.clear();
                history_index_ = -1;
            }
        }
    }
    if (next->route == Route::Restore) {
        detached_.reset();
        history_ = std::move(next->saved.history);
        history_index_ = static_cast<int>(next->saved.index);
    } else if (next->route == Route::History) history_index_ = next->index;
    else if (history_index_ < 0 || history_[history_index_].path != target) {
        history_.erase(history_.begin() + history_index_ + 1, history_.end());
        history_.push_back({target, scan.version});
        history_index_ = static_cast<int>(history_.size()) - 1;
    } else if (!history_[history_index_].matches(scan.version)) {
        history_ = {{target, scan.version}};
        history_index_ = 0;
    }
    if (restoring) history_[history_index_].deferred = false;
    bool replay = next->rescan || (same_dir && dirty_ && next->candidate < 0);
    stop_monitor();
    bool preserve = same_dir && !unavailable_ && same_object(directory_, scan.version);
    if (!preserve) {
        ++navigation_;
        waiting_ = false;
        X11Backend::instance().cancel_pastes(this);
        if (editing_name()) end_name_edit();
        if (!conflict_dialog_ && dialog_->is_visible()) dialog_->dismiss();
        if (chooser_->is_visible()) chooser_->cancel->on_click();
    }
    if (!same_dir || !same_object(directory_, scan.version)) {
        auto view = view_for(scan);
        order_ = scan.order;
        grid_ = view.grid;
        hidden_preference_ = show_hidden_ = view.hidden;
        sync_view_controls();
    }
    current_path_ = target;
    layout_controls();
    error_.clear();
    start_monitor(next->candidate);
    next->candidate = -1;
    if ((preserve || next->reveal) && !next->select.empty()) {
        pending_select_ = std::move(next->select);
        reveal_name(pending_select_);
    } else if (!same_dir && search_->text() == next->search) search_->set_text({});
    if (path_->text() == next->input) path_->set_text(current_path_);
    restore_location();
    refresh_title();

    if (!next->launch_selection.empty()) {
        // Only the winning scan consumes the launch. With no preferred cursor,
        // apply_scan reveals the first surviving match in the sorted view.
        pending_select_.clear();
        pending_selection_ = std::move(next->launch_selection);
    } else if (restoring) {
        pending_selection_.clear();
        pending_select_.clear();
        for (const auto &child : history_[history_index_].selection) {
            auto path = (target == "/" ? target : target + "/") + child.path;
            if (pending_select_.empty()) pending_select_ = path;
            pending_selection_.emplace(std::move(path), child.identity);
        }
    }
    apply_scan(scan, preserve && !restoring);
    if (!preserve || restoring) navigated();
    if (next->launch_manifest) return review_manifest(*next->launch_manifest);
    if (replay) schedule_scan();
    if (next->saved_search) {
        const auto &d = *next->saved_search;
        search_contents_ = d.contents;
        filters_ = d.filters;
        match_case_ = d.exact;
        restore_search_hidden_ = true;
        show_hidden_ = d.hidden;
        sync_view_controls();
        contents_btn_->set_style(search_contents_ ? ButtonStyle::Primary : ButtonStyle::Default);
        case_btn_->set_style(match_case_ ? ButtonStyle::Primary : ButtonStyle::Default);
        search_->set_text(d.query);
        toggle_search();
    }
}

void SzponterWindow::restore_location() {
    navigation_state();
    int active_place = -1;
    for (size_t i = 0; i < shortcuts_.size(); ++i) {
        if (shortcuts_[i].path == current_path_) {
            active_place = static_cast<int>(i);
            break;
        }
    }
    auto mark = std::find(bookmarks_.begin(), bookmarks_.end(), current_path_);
    if (mark != bookmarks_.end()) active_place = static_cast<int>(shortcuts_.size() + (mark - bookmarks_.begin()));
    places_->set_selected(active_place, false);
    bookmark_state();
}

void SzponterWindow::refresh_title() {
    std::string label;
    if (current_path_ == "/") label = tr("Filesystem", "System plików");
    else if (in_trash()) {
        auto volume = FileOperations::trash_volume(trash_for(current_path_));
        label = volume.empty() ? tr("Trash", "Kosz") : tr("Trash: ", "Kosz: ") + volume;
    }
    else if (current_path_ == home_dir_) label = tr("Home", "Dom");
    else label = current_path_.substr(current_path_.find_last_of('/') + 1);
    set_title(label + " — Szponter");
}

ListEntry SzponterWindow::file_row(const FileItem &entry, bool trash) const {
    std::string icon = ":file";
    std::string detail = entry.broken_symlink ? tr("Broken or cyclic link", "Uszkodzone lub cykliczne dowiązanie") :
                         (entry.is_symlink ? tr("Link · ", "Dowiązanie · ") : "") + file_size(entry.size);
    switch (entry.type) {
        case FileType::Directory:
            icon = ":folder";
            detail = entry.is_symlink ? tr("Folder (link)", "Katalog (dowiązanie)") : tr("Folder", "Katalog");
            break;
        case FileType::Image: icon = "szpontview"; break;
        case FileType::Text: icon = "szpontedit"; break;
        case FileType::DesktopApp: icon = "szpont"; break;
        case FileType::Executable: icon = "szponterm"; break;
        default: break;
    }
    if (trash) detail = entry.restore.original.empty() ? tr("Original location unavailable", "Pierwotna lokalizacja niedostępna") : Message(entry.restore.original);
    if (collection_) detail = entry.full_path;
    else if (recursive_) detail = entry.full_path.substr(current_path_ == "/" ? 1 : current_path_.size() + 1);
    if (entry.match_line) detail = tr("Line ", "Wiersz ") + std::to_string(entry.match_line) + ":" +
        std::to_string(entry.match_column) + ": " + entry.excerpt + "  —  " + detail;
    if (!entry.match_encoding.empty()) detail = tr("Import as ", "Importuj jako ") + entry.match_encoding + " · " + detail;
    if (entry.occurrences) detail = std::to_string(entry.occurrences->hits.size()) +
        (entry.occurrences->more ? "+" : "") + (entry.occurrences->hits.size() == 1 ? tr(" match", " traf.") : tr(" matches", " traf.")) +
        " (F6) · " + detail;
    if (grid_ && !recursive_) {
        // The grid caption has room for a civil date, not the full list row.
        const auto &deleted = entry.restore.deleted;
        auto date = trash && !deleted.legacy_wall.empty() ? deleted.legacy_wall :
            calendar_.display(trash && deleted.epoch ? *deleted.epoch : entry.modified.tv_sec);
        return {entry.name, date.substr(0, 10), icon};
    }
    auto stamp = trash ? deletion_label(entry.restore.deleted, calendar_).text() : std::string{};
    if (stamp.empty()) stamp = calendar_.display(entry.modified.tv_sec);
    if (collection_ && (!Utf8::valid(detail) || detail.find_first_of("\r\n\t") != std::string::npos))
        return {FileOperations::encode_path(entry.name), stamp + " · " + FileOperations::encode_path(detail), icon};
    return {entry.name, stamp + " · " + detail, icon};
}

void SzponterWindow::refresh_file_rows() {
    // Repaint the installed snapshot, even if a different navigation or search
    // is pending. In particular do not re-filter, select, poll or resolve jobs.
    std::vector<ListEntry> rows;
    rows.reserve(visible_.size());
    bool trash = in_trash();
    for (auto index : visible_) {
        const auto &entry = files_[index];
        rows.push_back(file_row(entry, trash));
        if (selected_.count(entry.row_key())) rows.back().title = "[+] " + rows.back().title;
    }
    list_->set_entries(std::move(rows), true);
}

void SzponterWindow::refresh_language() {
    if (!current_path_.empty()) refresh_title();
    refresh_file_rows();
    for (auto &list : {places_, template_list_, searches_->rows, occurrences_->rows,
                       chooser_->programs, session_panel_->rows, locations_panel_->rows})
        list->refresh_language();
    if (name_edit_ == NameEdit::Link)
        link_preview_->set_entries(wrapped_rows({tr("Target: ", "Cel: ") + link_text_}, link_preview_->width() - ui_px(32)), true);
    if (report_->is_visible()) report_->arrange(report_->bounds());
    if (properties_->is_visible()) properties_->arrange(properties_->bounds());
    dialog_->refresh_language();
    update();
}

void SzponterWindow::update_filter(const std::string &select_name, bool preserve_view, const std::string &top) {
    std::vector<ListEntry> rows;
    visible_.clear();
    hidden_count_ = 0;
    auto query = recursive_ && !collection_ ? std::string{} : lower(trim(search_->text()));
    bool trash = in_trash();
    int target_sel = -1, first = -1;
    std::map<std::string, file_version_t> kept;
    bool anchor_visible = false;

    for (size_t i = 0; i < files_.size(); ++i) {
        const auto &entry = files_[i];
        if (!show_hidden_ && entry.is_hidden && !trash) {
            ++hidden_count_;
            continue;
        }
        if (!query.empty() && lower(entry.name).find(query) == std::string::npos &&
            lower(entry.restore.original).find(query) == std::string::npos) continue;

        auto key = entry.row_key();
        if (key == anchor_) anchor_visible = true;
        if (key == top) first = static_cast<int>(rows.size());
        auto found = selected_.find(key);
        if (select_name.empty() && found != selected_.end() && same_object(found->second, entry.version))
            kept[key] = entry.version;
        if ((!select_name.empty() && entry.name == select_name) || (select_name.empty() && key == cursor_)) {
            target_sel = static_cast<int>(rows.size());
        }
        rows.push_back(file_row(entry, trash));
        visible_.push_back(i);
    }

    if (!anchor_visible) anchor_.clear();
    if (target_sel < 0 && !kept.empty()) {
        for (size_t i = 0; i < visible_.size(); ++i)
            if (kept.count(files_[visible_[i]].row_key())) { target_sel = static_cast<int>(i); break; }
    }
    if (target_sel < 0 && !preserve_view && !rows.empty()) target_sel = 0;
    cursor_ = target_sel < 0 ? "" : files_[visible_[target_sel]].row_key();
    if (target_sel >= 0 && !preserve_view && kept.empty()) {
        anchor_ = cursor_;
        kept[cursor_] = files_[visible_[target_sel]].version;
    }
    selected_.swap(kept);
    if (!selected_.count(first_selected_)) first_selected_ = selected_.size() == 1 ? selected_.begin()->first : "";
    // A periodic rescan may rebuild every row while the menu is open. Only
    // close it if an action would address a different selection or version.
    if (menu_->is_visible() && !std::equal(selected_.begin(), selected_.end(),
            menu_selection_.begin(), menu_selection_.end(), [](const auto &a, const auto &b) {
                return a.first == b.first && same_version(a.second, b.second);
            })) menu_->dismiss();
    selection_state();
    for (size_t i = 0; i < rows.size(); ++i)
        if (selected_.count(files_[visible_[i]].row_key())) rows[i].title = "[+] " + rows[i].title;
    list_->set_entries(std::move(rows), preserve_view);
    if (preserve_view) {
        list_->restore_selection(target_sel);
        list_->restore_view(first);
    }
    else if (target_sel >= 0) list_->set_selected(target_sel, false);
    update();
}

void SzponterWindow::locate_link(const FileItem &item, bool enter) {
    if (request_ || executor_.active() || editing_name() || in_trash()) return;
    if (item.broken_symlink) return repair_link(item);
    start_operation({Operation::LocateLink, item.full_path, {}, item.version, item.parent},
        [this, item, enter](auto result, auto, bool current) {
            if (!current || result.error == ECANCELED) return;
            if (!result.ok) return paste_status(result.detail);
            if (!OpenJob::present(item)) return paste_status(tr("Link or target changed.", "Dowiązanie lub cel zmieniony."));
            const auto &target = result.selection.front();
            if (protected_path(target.path)) return paste_status(tr("Cannot follow a link into Trash.", "Nie można przejść dowiązaniem do kosza."));
            if (enter || target.path == "/") {
                load_directory(target.path);
                request_->identity = target.version;
                request_->opened = true;
            } else {
                auto slash = target.path.find_last_of('/');
                auto name = target.path.substr(slash + 1);
                load_directory(slash ? target.path.substr(0, slash) : "/", Route::Open, -1, name);
                auto reveal = std::make_unique<FileItem>();
                reveal->full_path = target.path;
                reveal->version = target.version;
                request_->reveal = std::move(reveal);
            }
            list_->set_focus();
        });
}

void SzponterWindow::repair_links(bool selected) {
    if (closing_ || waiting_ || request_ || executor_.active() || editing_name() || dialog_->is_visible() ||
        manifest_ || report_->is_visible() || (manifest_picker_ && manifest_picker_->is_visible())) return;
    cancel_open();
    FileOperations::Request scan{Operation::PreviewLinks, {}, {}};
    scan.trash_root = trash_root_;
    if (selected) {
        std::set<std::string> paths;
        for (auto row : visible_) {
            const auto &item = files_[row];
            auto it = selected_.find(item.row_key());
            if (!item.is_symlink || it == selected_.end() || !paths.insert(item.full_path).second) continue;
            if (paths.size() > 256) return paste_status(tr("Select at most 256 links per review.", "Wybierz do 256 dowiązań."));
            scan.sources.push_back({item.full_path, it->second});
            scan.source_parents.push_back(item.parent);
        }
        if (scan.sources.empty()) return paste_status(tr("Select symbolic links first.", "Najpierw zaznacz dowiązania symboliczne."));
        return map_links(std::move(scan));
    }
    manifest_picker_ = std::make_shared<LocalPicker>(tr("Search for broken links under…", "Szukaj uszkodzonych dowiązań w…"), false, current_path_, this);
    manifest_picker_->choose_directory().connect([this, scan, nav = navigation_](const std::string &root, file_version_t v) mutable {
        if (closing_ || nav != navigation_ || waiting_ || request_ || executor_.active() || report_->is_visible()) return;
        if (protected_path(root)) return paste_status(tr("Choose a folder outside Trash.", "Wybierz katalog poza koszem."));
        scan.source = root;
        scan.version = v;
        map_links(std::move(scan));
    });
    manifest_picker_->show();
}

void SzponterWindow::map_links(FileOperations::Request scan) {
    FileOperations::Result setup;
    setup.detail = tr("Repair links after moving a folder", "Napraw dowiązania po przeniesieniu katalogu");
    setup.report.push_back(scan.sources.empty() ? tr("Search under: ", "Szukaj w: ") + scan.source + tr(" (including hidden folders, without following links)", " (z ukrytymi katalogami, bez podążania za dowiązaniami)") :
        tr("Selected links: ", "Wybrane dowiązania: ") + std::to_string(scan.sources.size()));
    setup.report.push_back(tr("Enter the old absolute folder path below, then choose its new location. Only missing targets with the same path inside the folder will be proposed.", "Podaj starą ścieżkę bezwzględną i wybierz nową lokalizację. Propozycje obejmą tylko brakujące cele o tej samej ścieżce w katalogu."));
    setup.report.push_back(tr("Review up to 256 links and 32768 entries. Relative links stay relative.", "Przegląd do 256 dowiązań i 32768 wpisów. Względne pozostaną względne."));
    for (const auto &link : scan.sources) setup.report.push_back(link.path);
    show_report(std::move(setup), std::move(scan));
    report_->folder->set_focus();
}

void SzponterWindow::choose_link_destination() {
    if (closing_ || waiting_ || request_ || executor_.active() || !report_->is_visible() ||
        (manifest_picker_ && manifest_picker_->is_visible())) return;
    auto prefix = report_->folder->text();
    while (prefix.size() > 1 && prefix.back() == '/') prefix.pop_back();
    std::string checked;
    if (!FileOperations::decode_path(FileOperations::encode_path(prefix), checked) || protected_path(prefix)) {
        report_->summary = tr("Enter an absolute folder path outside Trash, without . or ..", "Podaj ścieżkę bezwzględną poza koszem, bez . lub ..");
        report_->folder->set_focus();
        return report_->update();
    }
    auto scan = std::move(report_->pending);
    scan.old_prefix = prefix;
    report_->done->on_click();
    manifest_picker_ = std::make_shared<LocalPicker>(tr("Choose the moved folder", "Wybierz przeniesiony katalog"), false, current_path_, this);
    manifest_picker_->choose_directory().connect([this, scan = std::move(scan), nav = navigation_](const std::string &path, file_version_t v) mutable {
        if (closing_ || nav != navigation_ || request_ || waiting_ || executor_.active() || report_->is_visible()) return;
        if (protected_path(path) || path == scan.old_prefix) return paste_status(tr("Choose a different folder outside Trash.", "Wybierz inny katalog poza koszem."));
        scan.destination = path;
        scan.target_version = v;
        start_operation(std::move(scan), [this](auto result, auto, bool current) {
            if (!current || result.error == ECANCELED) return;
            if (!result.ok) return paste_status(result.detail);
            FileOperations::Request apply{Operation::RepairLinks, {}, {}};
            apply.trash_root = trash_root_;
            apply.repairs = std::move(result.repairs);
            show_report(std::move(result), std::move(apply));
        });
    });
    manifest_picker_->show();
}

void SzponterWindow::publish_links() {
    if (request_ || report_->pending.repairs.empty()) return;
    auto apply = std::move(report_->pending);
    report_->done->on_click();
    start_operation(std::move(apply), [this](auto result, auto, bool current) {
        if (result.published) {
            if (request_) request_->rescan = true;
            if (recursive_) restart_search();
            else if (current) refresh_operation(result.detail);
        }
        show_report(std::move(result));
    });
}

void SzponterWindow::repair_link(const FileItem &item) {
    if (closing_ || waiting_ || executor_.active() || editing_name() || dialog_->is_visible() || manifest_ ||
        (manifest_picker_ && manifest_picker_->is_visible())) return;
    if (protected_path(item.full_path) || !item.version.filesystem || !item.parent.filesystem)
        return paste_status(tr("Cannot safely replace this link here.", "Nie można tu bezpiecznie zastąpić dowiązania."));
    cancel_open();
    char text[256];
    auto n = readlink(item.full_path.c_str(), text, sizeof(text));
    if (n < 0) return paste_status(tr("Cannot read link: ", "Nie można odczytać dowiązania: ") + error_text(errno));
    if (!n || size_t(n) == sizeof(text)) return paste_status(tr("Invalid or oversized link target.", "Błędny lub zbyt długi cel dowiązania."));
    FileOperations::Request repair{Operation::RepairLink, item.full_path, {}, item.version, item.parent};
    repair.previous_link.assign(text, n);
    repair.trash_root = trash_root_;
    auto pick = [this, repair, nav = navigation_](bool folder) {
        if (closing_ || nav != navigation_ || request_ || waiting_ || executor_.active() || manifest_ ||
            (manifest_picker_ && manifest_picker_->is_visible())) return;
        manifest_picker_ = std::make_shared<LocalPicker>(folder ? tr("Choose target folder", "Wybierz katalog docelowy") : tr("Choose one document", "Wybierz jeden dokument"),
                                                        false, current_path_, this);
        if (folder) {
            manifest_picker_->choose_directory().connect([this, repair, nav](const std::string &path, file_version_t v) mutable {
                repair.destination = path;
                repair.target_version = v;
                if (!directory_version(DocumentManifest::folder(path), repair.target_parent))
                    return paste_status(tr("Cannot inspect target folder: ", "Nie można sprawdzić katalogu docelowego: ") + error_text(errno));
                preview_link(repair, nav);
            });
        } else {
            manifest_picker_->set_multiple(true); // Keep the picker's approved versions.
            manifest_picker_->on_paths.connect([this, repair, nav](const std::vector<FilePicker::OpenFile> &files) mutable {
                if (files.size() != 1) return paste_status(tr("Choose exactly one document.", "Wybierz dokładnie jeden dokument."));
                repair.destination = files.front().path;
                repair.target_version = files.front().version;
                repair.target_parent = files.front().parent;
                preview_link(repair, nav);
            });
        }
        manifest_picker_->show();
    };
    dialog_->present(tr("Repair broken or cyclic link?", "Naprawić uszkodzone lub cykliczne dowiązanie?"), item.name + tr("\nStored: ", "\nZapisano: ") + repair.previous_link,
                     tr("Document", "Dokument"), [pick] { pick(false); }, tr("Folder", "Katalog"), [pick] { pick(true); });
}

void SzponterWindow::preview_link(FileOperations::Request repair, unsigned long nav) {
    if (closing_ || nav != navigation_ || request_ || waiting_ || executor_.active() || dialog_->is_visible()) return;
    if (protected_path(repair.destination) || repair.source == repair.destination || !repair.target_version.filesystem)
        return paste_status(tr("Choose an existing document or folder outside Trash, not the link itself.", "Wybierz istniejący dokument lub katalog poza koszem, inny niż dowiązanie."));
    auto relative = FileOperations::relative_link(repair.source, repair.destination);
    auto confirm = [this, repair, nav](std::string text) mutable {
        if (text.size() >= 256) return paste_status(tr("Target is too long. Choose a shorter path.", "Cel za długi. Wybierz krótszą ścieżkę."));
        repair.link_text = std::move(text);
        auto run = [this, repair, nav](bool open) {
            if (!closing_ && nav == navigation_ && !request_ && !waiting_ && !executor_.active()) apply_link(repair, open);
        };
        dialog_->present(tr("Replace symbolic link?", "Zastąpić dowiązanie symboliczne?"), tr("Old: ", "Stare: ") + repair.previous_link + tr("\nNew: ", "\nNowe: ") + repair.link_text,
                         tr("Repair & open", "Napraw i otwórz"), [run] { run(true); }, tr("Repair", "Napraw"), [run] { run(false); });
    };
    auto use_relative = [confirm, relative]() mutable { confirm(relative); };
    auto use_absolute = [confirm, path = repair.destination]() mutable { confirm(path); };
    auto message = tr("Relative: ", "Względne: ") + relative + tr("\nAbsolute: ", "\nBezwzględne: ") + repair.destination;
    if (repair.previous_link.front() == '/')
        dialog_->present(tr("Choose link format", "Wybierz format dowiązania"), message, tr("Absolute", "Bezwzględne"), use_absolute, tr("Relative", "Względne"), use_relative);
    else dialog_->present(tr("Choose link format", "Wybierz format dowiązania"), message, tr("Relative", "Względne"), use_relative, tr("Absolute", "Bezwzględne"), use_absolute);
}

void SzponterWindow::apply_link(FileOperations::Request repair, bool open) {
    start_operation(repair, [this, repair, open](auto result, auto, bool current) {
        if (!current) return paste_status(result.detail);
        auto name = repair.source.substr(repair.source.rfind('/') + 1);
        refresh_operation(result.detail, result.published ? name : "");
        if (!open || !result.ok || !result.published) return;
        const auto &path = repair.destination;
        struct stat direct{}, via{};
        file_version_t link{}, target{};
        auto expected = repair.target_version;
        if (same_object(expected, repair.directory)) expected.changes += 2; // Stage and publish.
        if (stat(repair.source.c_str(), &via) || lstat(path.c_str(), &direct) ||
            direct.st_dev != via.st_dev || direct.st_ino != via.st_ino ||
            szpont_lversion(repair.source.c_str(), &link) || !same_version(result.created, link) ||
            szpont_lversion(path.c_str(), &target) || !same_version(expected, target))
            return paste_status(tr("Link repaired, but the link or target changed before opening.", "Naprawiono, ale dowiązanie lub cel zmieniły się przed otwarciem."));
        if (S_ISDIR(direct.st_mode)) {
            load_directory(path);
            request_->identity = target;
            request_->opened = true;
            return;
        }
        auto leaf = path.substr(path.rfind('/') + 1);
        FileItem document{leaf, path, file_type(leaf, direct.st_mode), direct.st_mode, size_t(direct.st_size)};
        document.version = target;
        document.parent = repair.target_parent;
        if (document.type == FileType::DesktopApp || document.type == FileType::Executable)
            return paste_status(tr("Link repaired. Open the application separately to run it.", "Naprawiono. Uruchom aplikację osobno."));
        begin_open({document}, false);
    });
}

std::optional<SzponterWindow::ViewProject> SzponterWindow::inspect_project(const FileItem &item) const {
    if (item.is_symlink || !item.version.filesystem || !item.parent.filesystem) return {};
    const bool directory = S_ISDIR(item.mode);
    if (!directory && (!S_ISREG(item.mode) || item.name != project_manifest_name)) return {};

    const auto parent = DocumentManifest::folder(item.full_path);
    ViewProject project{directory ? item.full_path : parent};
    if (protected_path(project.folder)) return {};
    const auto path = (project.folder == "/" ? project.folder : project.folder + '/') + project_manifest_name;

    int dir = open(project.folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return {};
    struct stat st{};
    int fd = -1;
    if (!fversion(dir, &project.directory) && same_object(project.directory, directory ? item.version : item.parent) &&
        !fstatat(dir, project_manifest_name, &st, AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode))
        fd = openat(dir, project_manifest_name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        ::close(dir);
        return {};
    }

    // Recognize the marker only. SzpontView checks the checksum, records and images.
    char magic[4];
    size_t size = 0;
    bool valid = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 10 &&
                 !fversion(fd, &project.manifest) && project.manifest.filesystem &&
                 (directory || same_version(item.version, project.manifest));
    while (valid && size < sizeof magic) {
        auto n = read(fd, magic + size, sizeof magic - size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) valid = false;
        else size += n;
    }
    file_version_t now{};
    valid = valid && !memcmp(magic, "SVJ1", sizeof magic) &&
            !fversion(fd, &now) && same_version(project.manifest, now) &&
            !szpont_lversion(path.c_str(), &now) && same_version(project.manifest, now) &&
            !fversion(dir, &now) && same_version(project.directory, now) &&
            !szpont_lversion(project.folder.c_str(), &now) && same_version(project.directory, now) &&
            (!directory || directory_matches(parent, item.parent));
    ::close(fd);
    ::close(dir);
    if (!valid) return {};
    return project;
}

void SzponterWindow::act_on_project(ProjectAction action) {
    auto expected = std::exchange(menu_project_, std::nullopt);
    if (!expected || closing_ || request_ || editing_name() || in_trash()) return;

    FileItem item;
    auto project = selected_item(item) && current_directory() ? inspect_project(item) : std::nullopt;
    if (!project || project->folder != expected->folder ||
        !same_version(project->directory, expected->directory) || !same_version(project->manifest, expected->manifest)) {
        if (recursive_) load_directory(current_path_, Route::Refresh);
        else schedule_scan();
        return paste_status(tr("Project folder or manifest changed. Reopen the menu to check again.",
                               "Katalog projektu lub manifest się zmienił. Otwórz menu, aby sprawdzić ponownie."));
    }

    if (action == ProjectAction::Browse) {
        load_directory(project->folder, Route::Open, -1, project_manifest_name);
        if (request_) {
            request_->identity = project->directory;
            request_->opened = true;
        }
        return;
    }
    cancel_open();
    using App = SzpontDesktop::XdgApp;
    const char *option = action == ProjectAction::Import ? "--import-project" : "--open-project";
    if (App::launch_command({"/usr/bin/szpontview", option, project->folder}, {}, App::LaunchMode::Detached) < 0)
        return paste_status(tr("Could not start SzpontView: ", "Nie można uruchomić SzpontView: ") + error_text(errno));
    error_.clear();
    update(status_);
}

void SzponterWindow::pick_archive_folder(FileOperations::Request job) {
    if (closing_ || executor_.active() || waiting_) return;
    manifest_picker_ = std::make_shared<LocalPicker>(tr("Extract USTAR into…", "Rozpakuj USTAR do…"), false,
        job.destination.empty() ? current_path_ : job.destination, this);
    manifest_picker_->choose_directory().connect([this, job](const std::string &path, file_version_t version) mutable {
        if (protected_path(path) || !version.filesystem)
            return paste_status(tr("Choose an available, unprotected folder.", "Wybierz dostępny, niechroniony katalog."));
        job.destination = path;
        job.directory = version;
        job.operation = Operation::PreviewArchive;
        job.archive = std::make_shared<FileOperations::ArchiveExtraction>();
        run_archive(job);
    });
    manifest_picker_->show();
}

void SzponterWindow::run_archive(FileOperations::Request job) {
    auto worker = job;
    start_operation(std::move(worker), [this, job = std::move(job)](auto result, auto, bool) mutable {
        auto &a = *job.archive;
        if (result.recovery.id || result.comparison) return show_report(std::move(result));
        if (result.published || !a.published.empty()) {
            auto message = tr("Extracted: ", "Rozpakowano: ") + a.published;
            if (result.ok) {
                if (current_path_ == job.destination && same_object(directory_, job.directory))
                    return refresh_operation(message, a.published.substr(a.published.rfind('/') + 1), result.created);
                return paste_status(message);
            }
            result.report.push_back(message);
            if (!result.sync_failed) return show_report(std::move(result));
            if (result.created.filesystem) job.target_version = result.created;
            job.operation = Operation::RecoverArchive;
        } else if (a.stage) {
            result.report.push_back(tr("Private stage: ", "Prywatny etap: ") + a.temporary);
            job.operation = Operation::RecoverArchive;
        } else if (job.operation == Operation::RecoverArchive) {
            return paste_status(tr("Staging folder removed.", "Usunięto katalog tymczasowy."));
        }
        if (job.operation == Operation::RecoverArchive) {
            show_report(std::move(result), job);
            report_->retry->set_text(a.stage ? tr("Remove stage", "Usuń etap") : tr("Retry sync", "Ponów synchronizację"));
            report_->retry->set_visible(true);
        } else if (!a.reviewed) {
            result.report.push_back(job.source);
            show_report(std::move(result), job);
            report_->retry->set_text(tr("Retry preview", "Ponów podgląd"));
            report_->retry->set_visible(true);
        } else {
            job.operation = Operation::ExtractArchive;
            if (!result.detail.empty()) result.report.push_back(result.detail);
            result.report.push_back(tr("New project: ", "Nowy projekt: ") + (job.destination == "/" ? "" : job.destination) + "/" + job.name);
            if (a.occupied) result.report.push_back(tr("Name in use: keep both or skip. No files will be replaced.",
                "Nazwa zajęta: zachowaj oba lub pomiń. Pliki nie zostaną zastąpione."));
            result.report.push_back(tr("Space or double-click: toggle item or subtree", "Spacja lub dwuklik: przełącz element lub poddrzewo"));
            for (const auto &[key, m] : a.members) {
                auto line = std::string("[ ] ") + std::string(2 * std::count(m.path.begin(), m.path.end(), '/'), ' ') + m.path;
                if (m.directory()) line += '/';
                else if (!m.link.empty()) line += (m.type == '1' ? " = " : " → ") + m.link;
                else line += " · " + file_size(m.size);
                result.report.push_back(std::move(line));
            }
            show_report(std::move(result), job);
            const auto first = report_->lines.size() - a.members.size();
            report_->retry->set_text(tr("Extract selected", "Rozpakuj wybrane"));
            report_->discard->set_text(tr("Change folder…", "Zmień katalog…"));
            report_->discard->set_visible(true);
            report_->toggle_open = [this, first](size_t line) {
                auto &a = *report_->pending.archive;
                if (line >= first) a.toggle(line - first);
                size_t count = 0, bytes = 0, i = first;
                for (const auto &[key, m] : a.members) {
                    report_->lines[i++].set_mark(m.selected);
                    if (m.selected) { ++count; bytes += m.size; }
                }
                report_->summary = tr("Selected: ", "Wybrano: ") + std::to_string(count) + " / " + std::to_string(a.members.size()) + " · " + file_size(bytes);
                if (a.known) report_->summary += tr(" · available: ", " · dostępne: ") + file_size(a.available);
                report_->retry->set_visible(count != 0);
                report_->arrange(report_->bounds());
                report_->update();
            };
            report_->toggle_open(0);
        }
        report_->arrange(report_->bounds());
        report_->rows->set_selected(0);
        update();
    });
}

static bool tar_project(const FileItem &item) {
    return !item.is_symlink && S_ISREG(item.mode) && item.name.size() >= 4 && lower(item.name.substr(item.name.size() - 4)) == ".tar";
}

void SzponterWindow::open_item(const FileItem &item) {
    if (request_ || executor_.creating() || pending_created_.filesystem) return;
    if (in_trash()) return prompt_trash_action(false);
    if (!current_directory()) return paste_status(tr("The selected item was replaced.", "Wybrany element podmieniony."));
    if (item.match_line) return open_positions({item}, false);
    if (!still_present(item)) return paste_status(tr("The selected item was replaced.", "Wybrany element podmieniony."));
    if (DocumentManifest::positioned(item.full_path) && !item.is_symlink && S_ISREG(item.mode))
        return review_manifest({item.full_path, item.version, item.parent});
    error_.clear();
    if (item.broken_symlink) return repair_link(item);
    if (tar_project(item)) {
        FileOperations::Request job{Operation::PreviewArchive, item.full_path, {}, item.version};
        job.name = item.name.substr(0, item.name.size() - 4);
        if (job.name.empty() || job.name == "." || job.name == "..") job.name = "Project";
        return pick_archive_folder(std::move(job));
    }
    if (item.type == FileType::Directory) {
        if (collection_source_ && (!DocumentManifest::current(*collection_source_) ||
            !directory_matches(DocumentManifest::folder(item.full_path), item.parent)))
            return paste_status(tr("List or folder changed. Import again.", "Lista lub katalog zmienione. Importuj ponownie."));
        if (item.is_symlink) return locate_link(item, true);
        navigate_to(item.full_path);
        if (request_) {
            request_->identity = item.version;
            request_->opened = true;
        }
        return;
    }
    if (item.type == FileType::Executable) {
        cancel_open();
        if (SzpontDesktop::XdgApp::launch_command({item.full_path}, current_path_) < 0)
            error_ = tr("Could not start \"", "Nie można uruchomić \"") + item.name + "\": " + error_text(errno);
        return update(status_);
    }
    begin_open({item}, false);
}

void SzponterWindow::open_windows(bool selected) {
    if (!open_window || closing_ || request_ || editing_name()) return;
    if (!current_directory()) return paste_status(tr("Current folder unavailable or replaced.", "Bieżący katalog niedostępny lub podmieniony."));
    if (!selected) {
        if (int error = open_window(current_path_, &directory_))
            paste_status(tr("Cannot open ", "Nie można otworzyć ") + current_path_ + ": " + error_text(error));
        return;
    }
    if (in_trash()) return paste_status(tr("Restore folders before opening them.", "Przed otwarciem przywróć katalogi."));
    if (collection_source_ && !DocumentManifest::current(*collection_source_))
        return paste_status(tr("Document list changed. Import again.", "Lista dokumentów zmieniona. Importuj ponownie."));
    bool found = false;
    Message failure;
    for (auto row : visible_) {
        const auto &item = files_[row];
        auto it = selected_.find(item.full_path);
        if (it == selected_.end() || item.type != FileType::Directory) continue;
        found = true;
        if (!same_object(it->second, item.version) || !still_present(item) ||
            (collection_source_ && !directory_matches(DocumentManifest::folder(item.full_path), item.parent)) ||
            (item.is_symlink && !OpenJob::present(item))) {
            failure = tr("Folder unavailable or replaced: ", "Katalog niedostępny lub podmieniony: ") + item.name;
            continue;
        }
        if (int error = open_window(item.full_path, item.is_symlink ? nullptr : &item.version))
            failure = tr("Cannot open ", "Nie można otworzyć ") + item.name + ": " + error_text(error);
    }
    if (!found) return paste_status(tr("Select one or more folders first.", "Zaznacz przynajmniej jeden katalog."));
    if (!failure.empty()) paste_status(failure);
}

void SzponterWindow::open_selection(bool choose, bool compare) {
    if (request_ || executor_.creating() || pending_created_.filesystem) return;
    if (compare && (in_trash() || selected_.size() != 2))
        return paste_status(tr("Select two text documents or two images outside Trash.", "Wybierz dwa teksty lub dwa obrazy poza koszem."));
    if (in_trash()) return prompt_trash_action(false);
    std::vector<FileItem> items;
    for (auto row : visible_) {
        const auto &item = files_[row];
        auto selected = selected_.find(item.row_key());
        if (selected == selected_.end()) continue;
        items.push_back(item);
        // A recheck must not pair old coordinates with a different preview.
        if (item.match_line && !same_version(item.version, selected->second))
            return paste_status(tr("Selection changed. Select the matches again.", "Zaznaczenie zmieniło się. Wybierz trafienia ponownie."));
        items.back().version = selected->second;
    }
    if (compare && items.size() != 2) return paste_status(tr("Select two visible text documents or two images.", "Wybierz dwa widoczne teksty lub dwa obrazy."));
    if (compare && items.back().row_key() == first_selected_) std::swap(items.front(), items.back());
    if (!choose && !compare && items.size() > 1 &&
        std::all_of(items.begin(), items.end(), [](const auto &item) { return item.broken_symlink; }))
        return repair_links(true);
    if (items.empty()) return paste_status(tr("Select text documents or supported images.", "Wybierz teksty lub obsługiwane obrazy."));
    if (!compare && items.size() == 1 && !items.front().match_line &&
        (items.front().broken_symlink || (!choose && (tar_project(items.front()) ||
            DocumentManifest::positioned(items.front().full_path))))) return open_item(items.front());
    if (!compare && std::all_of(items.begin(), items.end(), [](const auto &item) { return item.match_line; }))
        return open_positions(std::move(items), choose);
    begin_open(std::move(items), choose, compare);
}

void SzponterWindow::cancel_open() {
    ++open_id_;
    created_open_id_ = 0;
    queued_open_.reset();
    if (opening_) opening_->cancelled = true;
    if (choosing_) {
        choosing_.reset();
        chooser_->set_visible(false);
        set_focus_scope(nullptr);
        list_->set_focus();
        update();
    }
}

void SzponterWindow::begin_open(std::vector<FileItem> items, bool choose, bool compare) {
    cancel_open();
    auto job = std::make_shared<OpenJob>();
    job->id = open_id_;
    job->navigation = navigation_;
    job->directory = directory_;
    job->cwd = current_path_;
    job->items = std::move(items);
    job->search_text = trim(search_->text());
    job->exact = match_case_;
    if (collection_) job->position_source = collection_source_;
    job->choose = choose;
    job->compare = compare;
    if (compare) job->step = OpenJob::Step::Launch;
    else job->prepare();
    error_.clear();
    queue_open(std::move(job));
}

bool SzponterWindow::valid_open(const OpenJob &job) const {
    return !closing_ && !request_ && job.id == open_id_ && job.navigation == navigation_ &&
           same_object(job.directory, directory_) && current_directory();
}

void SzponterWindow::queue_open(std::shared_ptr<OpenJob> job) {
    if (closing_ || job->id != open_id_) return;
    auto failed = [&](Message why) {
        if (job->compare) return paste_status(why);
        if (job->step == OpenJob::Step::Save) return report_open(job, tr("Defaults not saved: ", "Nie zapisano ustawień domyślnych: ") + why);
        job->stopped = std::move(why);
        report_open(job);
    };
    if (!valid_open(*job)) return failed(tr("The selected file or folder was replaced.", "Wybrany plik lub katalog podmieniony."));
    // At most one worker and one pending snapshot. Never wait for a stale scan on input.
    if (opening_) {
        queued_open_ = std::move(job);
        return update(status_);
    }
    if (open_event_ < 0) {
        open_event_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (open_event_ < 0) return failed(tr("Cannot watch application lookup: ", "Nie można śledzić wyszukiwania aplikacji: ") + error_text(errno));
        Application::instance()->watch_fd(open_event_, [this] { finish_open(); });
    }
    job->event = open_event_;
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (!rc) {
        rc = pthread_attr_setstacksize(&attr, 512 * 1024);
        if (!rc) rc = pthread_create(&job->thread, &attr, OpenJob::run, job.get());
        pthread_attr_destroy(&attr);
    }
    if (rc) return failed(tr("Cannot start application worker: ", "Nie można uruchomić obsługi aplikacji: ") + error_text(rc));
    opening_ = std::move(job);
    update(status_);
}

void SzponterWindow::finish_open() {
    eventfd_t count;
    if (eventfd_read(open_event_, &count) || !opening_) return;
    auto job = std::move(opening_);
    pthread_join(job->thread, nullptr);
    update(status_);
    if (queued_open_) return queue_open(std::move(queued_open_));
    if (closing_ || job->id != open_id_) return;
    if (job->cancelled || (job->step == OpenJob::Step::Resolve && !job->stopped.empty()))
        return report_open(std::move(job));
    if (job->step == OpenJob::Step::Resolve) {
        if (!valid_open(*job)) { job->stopped = tr("Folder replaced. Select again.", "Katalog podmieniony. Wybierz ponownie."); return report_open(job); }
        if (!job->prompts.empty()) {
            if (!editing_name() && !dialog_->is_visible() && !documents_->is_visible() && !report_->is_visible())
                show_apps(std::move(job));
            return;
        }
        job->step = OpenJob::Step::Launch;
        return queue_open(std::move(job));
    }
    if (job->step == OpenJob::Step::Launch && job->incompatible) {
        if (!valid_open(*job)) { job->stopped = tr("Folder replaced. Select again.", "Katalog podmieniony. Wybierz ponownie."); return report_open(job); }
        if (editing_name() || dialog_->is_visible() || documents_->is_visible() || report_->is_visible())
            return paste_status(tr("Nano positions require UTF-8. Retry with Open With.", "Pozycje nano wymagają UTF-8. Ponów przez Otwórz za pomocą."));
        return dialog_->present(tr("Nano positions require UTF-8", "Pozycje nano wymagają UTF-8"),
            std::to_string(job->incompatible) + tr(" non-UTF-8 document(s).\nOpen these in SzpontEdit or skip them?", " dok. poza UTF-8.\nOtworzyć w SzpontEdit czy pominąć?"),
            "SzpontEdit", [this, job] { job->fallback = OpenJob::Fallback::Edit; queue_open(job); },
            tr("Skip", "Pomiń"), [this, job] { job->fallback = OpenJob::Fallback::Skip; queue_open(job); });
    }
    if (job->step == OpenJob::Step::Launch && !job->choices.empty()) {
        job->step = OpenJob::Step::Save;
        return queue_open(std::move(job));
    }
    Message preference;
    if (job->step == OpenJob::Step::Save) {
        using Status = OpenJob::Registry::UpdateStatus;
        auto &result = job->result;
        switch (result.status) {
        case Status::Conflict:
            preference = tr("Default changed elsewhere. Your choice was not saved.", "Domyślna aplikacja zmieniona gdzie indziej. Nie zapisano wyboru.");
            if (result.current.valid()) {
                job->versions[result.mime] = result.current;
                preference += tr(" Replace the new default for ", " Zastąpić nową aplikację dla ") + result.mime + tr(" with ", " przez ") + job->handlers.at(result.mime).app.name + "?";
            }
            break;
        case Status::Failed:
            preference = tr("Cannot save defaults: ", "Nie można zapisać ustawień domyślnych: ") + error_text(result.error);
            break;
        case Status::PublishedUnsynced:
            preference = tr("Defaults changed but sync failed: ", "Zmieniono ustawienia, błąd synchronizacji: ") + error_text(result.error);
            break;
        case Status::Indeterminate:
            preference = tr("Could not verify the saved defaults. Reopen settings to check.", "Nie można potwierdzić zapisu. Sprawdź ponownie ustawienia.");
            break;
        case Status::Published:
        case Status::Unchanged:
            break;
        }
    }
    report_open(std::move(job), std::move(preference));
}

// The worker owns the outcomes until join. The report retains the whole set,
// including unchecked failures, across successive selective retries.
void SzponterWindow::report_open(std::shared_ptr<OpenJob> job, Message preference) {
    using State = OpenJob::State;
    FileOperations::Result report;
    if (job->compare) {
        report.detail = job->opened ? tr("Comparison requested", "Zlecono porównanie") : tr("Cannot compare the selected files", "Nie można porównać wybranych plików");
    } else {
        size_t delivered = 0, rejected = 0, cancelled = 0;
        job->report_rows.clear();
        for (size_t i = 0; i < job->outcomes.size(); ++i) {
            auto &row = job->outcomes[i];
            if (row.state == State::Delivered) { ++delivered; continue; }
            if (row.state == State::Pending) {
                if (job->cancelled) row.state = State::Cancelled;
                else row.reject(job->stopped.empty() ? tr("Not launched", "Nie uruchomiono") : job->stopped);
            }
            if (row.state == State::Cancelled) ++cancelled;
            else ++rejected;
            job->report_rows.push_back(i);
        }
        // Grouped execution can append hits out of order. Equal source indices
        // stay in decoder order, including identical imported coordinates.
        auto &rows = job->report_rows;
        std::stable_sort(rows.begin(), rows.end(), [&](size_t a, size_t b) {
            return job->outcomes[a].original < job->outcomes[b].original;
        });
        report.detail = tr("Opened: ", "Otwarto: ") + std::to_string(delivered) + tr(" · failed: ", " · błędy: ") + std::to_string(rejected) +
                        tr(" · cancelled: ", " · anulowano: ") + std::to_string(cancelled);
        if (job->step == OpenJob::Step::Save && preference.empty()) report.detail += tr(" · defaults saved", " · zapisano domyślne");
        if (rows.size() == 1) job->outcomes[rows.front()].marked = true;
        for (auto index : rows) report.report.push_back(job->outcomes[index].label());
    }
    report.report.insert(report.report.end(), job->failures.begin(), job->failures.end());
    if (!preference.empty()) report.report.push_back(tr("Preferences: ", "Preferencje: ") + preference);
    paste_status(report.detail + (preference.empty() ? "" : ". " + preference));
    if (report.report.empty() || editing_name() || dialog_->is_visible() || documents_->is_visible() ||
        report_->is_visible() || closing_) return;
    show_report(std::move(report));
    if (job->compare) return;
    open_report_ = job;
    if (job->step == OpenJob::Step::Save && job->result.status == OpenJob::Registry::UpdateStatus::Conflict &&
        job->result.current.valid()) {
        report_->undo_confirmed->set_text(tr("Replace default", "Zastąp domyślną"));
        report_->undo_confirmed->set_visible(true);
    }
    if (!job->report_rows.empty()) {
        report_->toggle_open = [this](size_t line) {
            if (!open_report_ || line >= open_report_->report_rows.size()) return;
            auto &row = open_report_->outcomes[open_report_->report_rows[line]];
            row.marked = !row.marked;
            report_->lines[line].set_mark(row.marked);
            report_->arrange(report_->bounds());
            report_->update();
        };
        report_->retry->set_text(tr("Retry selected", "Ponów wybrane"));
        report_->retry->set_visible(true);
        report_->discard->set_text(tr("Open selected with…", "Otwórz wybrane w…"));
        report_->discard->set_visible(true);
        report_->redirect->set_text(tr("Locate current file…", "Znajdź bieżący plik…"));
        report_->redirect->set_visible(true);
        report_->summary += tr(" · Enter to mark", " · Enter zaznacza");
    }
    report_->arrange(report_->bounds());
    report_->rows->set_selected(0);
    update();
}

void SzponterWindow::retry_open(bool choose) {
    auto previous = open_report_;
    if (!previous || closing_ || opening_ || waiting_ || executor_.active() ||
        (manifest_picker_ && manifest_picker_->is_visible())) return;
    if (!valid_open(*previous)) {
        report_->summary = tr("Folder changed. Refresh and select again.", "Katalog zmieniony. Odśwież i wybierz ponownie.");
        return update();
    }
    // Revisit stale coordinates through the same context review as imports.
    // Leave the ordinary retry path in charge of mixed document selections.
    std::vector<FileItem> points;
    bool refresh_points = false, all_points = true;
    for (auto index : previous->report_rows) {
        const auto &row = previous->outcomes[index];
        if (!row.marked || row.state == OpenJob::State::Delivered) continue;
        if (!row.line || row.relocated || row.source->is_symlink || row.encoding.empty()) { all_points = false; break; }
        auto point = *row.source;
        point.occurrences.reset();
        point.match_line = row.line;
        point.match_column = row.column;
        point.nano_column = row.nano;
        point.match_encoding = row.encoding;
        refresh_points |= !DocumentManifest::current({point.full_path, point.version, point.parent});
        points.push_back(std::move(point));
    }
    if (all_points && refresh_points) {
        if (previous->position_source && !DocumentManifest::current(*previous->position_source)) {
            report_->summary = tr("Document list changed. Import it again.", "Lista dokumentów zmieniła się. Importuj ponownie.");
            return update();
        }
        report_->done->on_click();
        return open_positions(std::move(points), choose);
    }
    auto job = std::make_shared<OpenJob>();
    for (auto index : previous->report_rows) {
        auto &row = previous->outcomes[index];
        if (!row.marked || row.state == OpenJob::State::Delivered) continue;
        row.item = job->items.size();
        job->active.push_back(index);
        job->items.push_back(*row.source);
        auto &item = job->items.back();
        item.occurrences.reset(); // Never expand a single failed point back to the whole search.
        item.match_line = row.line;
        item.match_column = row.column;
        item.nano_column = row.nano;
        item.match_encoding = row.encoding;
        row.state = OpenJob::State::Pending;
        row.reason.clear();
        row.application.clear();
    }
    if (job->items.empty()) {
        report_->summary = tr("Press Enter or double-click to mark records first.", "Najpierw zaznacz wpisy klawiszem Enter lub dwuklikiem.");
        return update();
    }
    job->outcomes = std::move(previous->outcomes);
    job->position_source = previous->position_source;
    job->directory = previous->directory;
    job->cwd = previous->cwd;
    job->navigation = previous->navigation;
    job->retrying = true;
    job->choose = choose;
    report_->done->on_click();
    cancel_open();
    job->id = open_id_;
    queue_open(std::move(job));
}

void SzponterWindow::locate_open() {
    int selected = report_->rows->selected();
    if (!open_report_ || closing_ || selected < 0 || size_t(selected) >= report_->line_numbers.size() ||
        (manifest_picker_ && manifest_picker_->is_visible())) return;
    auto line = report_->line_numbers[selected];
    if (line >= open_report_->report_rows.size()) return;
    manifest_picker_ = std::make_shared<LocalPicker>(tr("Locate moved document", "Znajdź przeniesiony dokument"), false, "", this);
    manifest_picker_->set_multiple(true); // on_paths includes both approved versions.
    std::weak_ptr<OpenJob> owner = open_report_;
    manifest_picker_->on_paths.connect([this, owner, line](const std::vector<FilePicker::OpenFile> &files) {
        auto job = owner.lock();
        if (!job || job != open_report_ || !valid_open(*job)) return;
        auto reject = [this] {
            report_->summary = tr("Choose one readable, unlinked document outside Trash.", "Wybierz jeden czytelny dokument bez dowiązań poza koszem.");
            update();
        };
        if (files.size() != 1) return reject();
        const auto &file = files.front();
        struct stat st{};
        char resolved[PATH_MAX];
        if (!DocumentManifest::valid(file.path) || protected_path(file.path) || !realpath(file.path.c_str(), resolved) ||
            file.path != resolved || lstat(resolved, &st) || !S_ISREG(st.st_mode) || access(resolved, R_OK) ||
            !DocumentManifest::current(file)) return reject();
        auto &row = job->outcomes[job->report_rows[line]];
        auto name = file.path.substr(file.path.rfind('/') + 1);
        auto type = file_type(name, st.st_mode);
        if (type == FileType::DesktopApp || type == FileType::Executable) return reject();
        FileItem item{name, file.path, type, st.st_mode, size_t(st.st_size)};
        item.version = file.version;
        item.parent = file.parent;
        item.modified = st.st_mtim;
        item.record = row.source->record;
        row.source = std::make_shared<FileItem>(std::move(item));
        row.target.reset();
        row.relocated = row.marked = true;
        row.nano = 0;
        row.application.clear();
        row.reason = tr("Verify on retry", "Sprawdź przy ponowieniu");
        report_->lines[line] = row.label();
        report_->summary = tr("Location selected. Retry to verify and open marked records.", "Wybrano lokalizację. Ponów, aby sprawdzić i otworzyć zaznaczone wpisy.");
        report_->arrange(report_->bounds());
        update();
    });
    manifest_picker_->show();
}

void SzponterWindow::show_apps(std::shared_ptr<OpenJob> job) {
    auto &choice = *chooser_;
    const auto &mime = job->prompts.back();
    const auto &handler = job->handlers.at(mime);
    choice.filename = job->items.size() == 1 ? job->items.front().name : std::to_string(handler.count) + " × " + mime;
    std::vector<LocalRow> entries;
    int selected = 0;
    for (const auto &app : handler.apps) {
        if (app.id == handler.app.id) selected = static_cast<int>(entries.size());
        entries.push_back({app.name, app.id == handler.app.id ? tr("Default", "Domyślna") : Message(app.id), app.icon});
    }
    choice.programs->set_entries(std::move(entries));
    choice.programs->set_selected(selected);
    choice.remember->set_checked(false);
    choice.remember->set_text(tr("Remember for ", "Zapamiętaj dla ") + mime);
    choosing_ = std::move(job);
    choice.set_visible(true);
    set_focus_scope(&choice);
    choice.programs->set_focus();
    update();
}

// Keep the reviewed paths independent of
// the live list: a refresh can reorder or remove rows while the report is open.
struct SzponterWindow::TerminalPlan {
    // XdgApp accepts 128 arguments, including argv[0] and --no-restore.
    static constexpr size_t max_tabs = 126;
    struct Location {
        std::string path;
        file_version_t identity{};
        file_version_t link{};
        dev_t device{};
        ino_t inode{};
    };

    std::string program = SzpontDesktop::DesktopConfig::load().terminal;
    bool native = program == "/usr/bin/szponterm" || program == "/bin/szponterm";
    std::vector<Location> locations; // Include aliases in the final availability check.
    std::vector<std::string> tabs;

    static std::string display(const std::string &path) {
        return Utf8::valid(path) && path.find_first_of("\r\n\t%") == path.npos
            ? path : FileOperations::encode_path(path);
    }

    Message check(const SzponterWindow &window, Location &location) const {
        const char *path = location.path.c_str();
        char resolved[PATH_MAX];
        if (!realpath(path, resolved)) return error_text(errno);
        if (window.protected_path(resolved)) return tr("Location in Trash", "Lokalizacja w Koszu");
        // Szponterm stores the resolved cwd in a 256-byte buffer.
        if (native && std::strlen(resolved) > 255) return tr("Path too long for Szponterm", "Zbyt długa ścieżka dla Szponterm");
        if (access(path, X_OK)) return error_text(errno);
        file_version_t now{};
        if (!directory_version(location.path, now)) return error_text(errno);
        if (!now.filesystem || !now.generation) return tr("Cannot confirm folder identity", "Nie można potwierdzić tożsamości katalogu");
        file_version_t entry{};
        if (szpont_lversion(path, &entry)) return error_text(errno);
        if (location.link.filesystem) {
            struct stat target{};
            if (stat(path, &target)) return error_text(errno);
            if (!same_object(entry, location.link) || target.st_dev != location.device ||
                target.st_ino != location.inode) return tr("Link or target changed", "Zmienione dowiązanie lub cel");
            // The scan records the link itself. Pin the followed directory at preview time.
            if (!location.identity.filesystem) location.identity = now;
        } else if (!same_object(entry, now)) return tr("Folder replaced by link", "Katalog zastąpiono dowiązaniem");
        if (!same_object(location.identity, now)) return tr("Folder replaced", "Podmieniony katalog");
        return {};
    }
};

void SzponterWindow::open_terminal(bool selection) {
    if (!current_directory()) return unavailable();
    error_.clear();
    auto plan = std::make_shared<TerminalPlan>();
    if (!selection) {
        plan->tabs.push_back(current_path_);
        return launch_terminal(std::move(plan));
    }
    if (closing_ || request_ || editing_name() || executor_.active() || waiting_ || report_->is_visible()) return;
    if (in_trash()) return paste_status(tr("Restore items from Trash first.", "Najpierw przywróć elementy z Kosza."));
    if (selected_.empty()) return paste_status(tr("Select folders or documents.", "Zaznacz katalogi lub dokumenty."));

    FileOperations::Result preview;
    std::map<std::string, file_version_t> parents;
    std::set<std::tuple<uint64_t, uint64_t, uint64_t>> identities;
    bool failed = false;
    auto fail = [&](const std::string &path, const Message &reason) {
        failed = true;
        preview.report.push_back(reason + ": " + TerminalPlan::display(path));
    };
    size_t found = 0;
    for (auto row : visible_) {
        const auto &item = files_[row];
        auto it = selected_.find(item.row_key());
        if (it == selected_.end()) continue;
        ++found;
        if (!same_object(it->second, item.version) || !still_present(item) || item.broken_symlink ||
            (item.type != FileType::Directory && !S_ISREG(item.mode))) {
            fail(item.full_path, tr("Unavailable, replaced or unsupported item", "Niedostępny, podmieniony lub nieobsługiwany element"));
            continue;
        }
        TerminalPlan::Location location;
        if (item.type == FileType::Directory) {
            location.path = item.full_path;
            if (item.is_symlink) {
                location.link = item.version;
                location.device = item.target_device;
                location.inode = item.target_inode;
            } else location.identity = item.version;
        } else {
            location.path = DocumentManifest::folder(item.full_path);
            location.identity = item.parent;
            auto [parent, inserted] = parents.emplace(location.path, item.parent);
            if (!inserted) {
                if (!same_object(parent->second, item.parent)) fail(location.path, tr("Folder replaced", "Podmieniony katalog"));
                continue;
            }
        }
        auto problem = plan->check(*this, location);
        if (!problem.empty()) {
            fail(location.path, problem);
            continue;
        }
        const auto &id = location.identity;
        if (identities.emplace(id.filesystem, id.inode, id.generation).second) {
            if (plan->tabs.size() == TerminalPlan::max_tabs)
                return paste_status(tr("Too many locations — select up to ", "Za dużo lokalizacji — wybierz maksymalnie ") + std::to_string(TerminalPlan::max_tabs));
            plan->tabs.push_back(location.path);
            preview.report.push_back(std::to_string(plan->tabs.size()) + ". " + TerminalPlan::display(location.path));
        }
        plan->locations.push_back(std::move(location));
    }
    if (found != selected_.size()) return paste_status(tr("Selection changed. Select items again.", "Zaznaczenie uległo zmianie. Zaznacz elementy ponownie."));
    const bool unsupported = !plan->native && plan->tabs.size() > 1;
    if (failed) preview.detail = tr("Cannot open set — check locations", "Nie można otworzyć zestawu — sprawdź lokalizacje");
    else if (unsupported)
        preview.detail = tr("Multiple tabs require Szponterm. Select one location.", "Wiele kart wymaga Szponterm. Wybierz jedną lokalizację.");
    else preview.detail = plan->native ? tr("Szponterm — tabs: ", "Szponterm — liczba kart: ") + std::to_string(plan->tabs.size())
                                       : Message("Terminal: ") + TerminalPlan::display(plan->program);
    show_report(std::move(preview), {});
    if (failed || unsupported) return;
    terminal_plan_ = std::move(plan);
    report_->done->set_text(tr("Cancel", "Anuluj"));
    report_->retry->set_text(tr("Open", "Otwórz"));
    report_->retry->set_visible(true);
}

void SzponterWindow::launch_terminal(std::shared_ptr<TerminalPlan> plan) {
    if (closing_ || plan->tabs.empty()) return;
    FileOperations::Result failures;
    for (auto &location : plan->locations) {
        auto problem = plan->check(*this, location);
        if (!problem.empty()) failures.report.push_back(problem + ": " + TerminalPlan::display(location.path));
    }
    if (!failures.report.empty()) {
        failures.detail = tr("Terminal not launched — locations changed after preview", "Nie uruchomiono terminala — lokalizacje zmieniły się po podglądzie");
        return show_report(std::move(failures), {});
    }
    std::vector<std::string> args{plan->program};
    if (plan->native) {
        args.push_back("--no-restore");
        for (const auto &path : plan->tabs) args.push_back("--working-directory=" + path);
    }
    if (SzpontDesktop::XdgApp::launch_command(std::move(args), plan->tabs.front()) < 0) {
        error_ = tr("Could not launch terminal: ", "Nie można uruchomić terminala: ") + error_text(errno);
        update();
    }
}

void SzponterWindow::toggle_hidden() {
    if (collection_) return;
    show_hidden_ = !show_hidden_;
    hidden_preference_ = show_hidden_;
    remember_view(Session::Hidden);
    hidden_btn_->set_style(show_hidden_ ? ButtonStyle::Primary : ButtonStyle::Default);
    if (recursive_) return restart_search();
    update_filter();
}

void SzponterWindow::find_hard_links() {
    if (closing_ || waiting_ || executor_.active() || properties_->entries.size() != 1 ||
        (manifest_picker_ && manifest_picker_->is_visible())) return;
    auto entry = properties_->entries.front();
    dismiss_properties();
    if (protected_path(entry.item.source.path)) return paste_status(tr("Choose a file outside Trash.", "Wybierz plik poza Koszem."));
    manifest_picker_ = std::make_shared<LocalPicker>(tr("Find links in folder…", "Szukaj dowiązań w katalogu…"), false, current_path_, this);
    manifest_picker_->choose_directory().connect([this, entry, nav = navigation_](const std::string &root, file_version_t version) {
        if (closing_ || waiting_ || executor_.active() || nav != navigation_ || report_->is_visible()) return;
        if (protected_path(root)) return paste_status(tr("Choose a folder outside Trash.", "Wybierz katalog poza Koszem."));
        const auto &file = entry.item.source;
        FileOperations::Request scan{Operation::FindLinks, file.path, root, file.version, version};
        scan.compared_parent = entry.parent;
        scan.trash_root = trash_root_;
        start_operation(std::move(scan), [this](auto result, auto, bool current) {
            if (!current || result.error == ECANCELED) return;
            if (!result.ok) return paste_status(result.detail);
            FileOperations::Request list{Operation::FindLinks, {}, {}};
            list.sources = std::move(result.selection);
            list.source_parents = std::move(result.selection_parents);
            for (const auto &source : list.sources) {
                const auto &path = source.path;
                result.report.push_back((result.report.empty() ? tr("Selected: ", "Wybrany: ") : tr("Name: ", "Nazwa: ")) +
                    (Utf8::valid(path) && path.find_first_of("\r\n\t%") == path.npos ? path : FileOperations::encode_path(path)));
            }
            show_report(std::move(result), std::move(list));
        });
    });
    manifest_picker_->show();
}

void SzponterWindow::hard_link_action(bool split) {
    if (closing_ || waiting_ || executor_.active() || !report_->is_visible()) return;
    const auto &list = report_->pending;
    size_t row = report_->rows->selected();
    if (row >= report_->line_numbers.size()) return;
    size_t i = report_->line_numbers[row];
    if (i >= list.sources.size() || (split && list.sources.size() < 2)) return;
    auto file = list.sources[i];
    auto parent = list.source_parents[i];
    if (!split) {
        report_->done->on_click();
        load_directory(DocumentManifest::folder(file.path), Route::Open, -1, file.path.substr(file.path.rfind('/') + 1));
        request_->identity = parent;
        request_->opened = true;
        request_->reveal = std::make_unique<FileItem>();
        request_->reveal->full_path = file.path;
        request_->reveal->version = file.version;
        return;
    }
    FileOperations::Request job{Operation::SplitLink, file.path, {}, file.version, parent};
    job.keeper = list.sources[i ? 0 : 1];
    job.target_parent = list.source_parents[i ? 0 : 1];
    report_->done->on_click();
    if (protected_path(file.path) || protected_path(job.keeper.path)) return paste_status(tr("Choose files outside Trash.", "Wybierz pliki poza Koszem."));
    dialog_->present(tr("Separate selected name?", "Rozdzielić wybraną nazwę?"), FileOperations::encode_path(file.path) +
        tr("\nA private copy will be created. Other names keep the original. Editing disables undo.", "\nPowstanie prywatna kopia. Pozostałe nazwy zachowają oryginał. Po edycji cofnięcie będzie niedostępne."),
        tr("Separate", "Rozdziel"), [this, job, nav = navigation_] {
            if (closing_ || waiting_ || executor_.active() || navigation_ != nav) return;
            start_operation(job, [this](auto result, auto, bool current) {
                if (current) refresh_operation(result.detail);
                if (!result.ok && (result.cleanup_failed || result.error != ECANCELED)) show_report(std::move(result));
            });
        });
}

void SzponterWindow::dismiss_properties() {
    ++properties_->generation;
    if (properties_->scanning) executor_.cancel();
    properties_->scanning = false;
    properties_->set_visible(false);
    properties_->entries.clear();
    properties_->lines.clear();
    properties_->rows->set_entries({});
    set_focus_scope(nullptr);
    list_->set_focus();
    update();
}

static Message measurement_text(const FileOperations::Progress &p) {
    return std::to_string(p.total_entries.load()) + tr(" entries · file data: ", " wpisów · dane plików: ") + std::to_string(p.total_bytes.load()) + " B";
}

void SzponterWindow::show_properties() {
    if (closing_ || request_ || unavailable_ || waiting_ || editing_name() || executor_.active() ||
        opening_ || queued_open_ || pending_created_.filesystem || dialog_->is_visible() || chooser_->is_visible() || documents_->is_visible() ||
        report_->is_visible()) return;
    auto &panel = *properties_;
    if (panel.is_visible()) return;
    if (selected_.empty()) return paste_status(tr("Select at least one entry.", "Zaznacz co najmniej jeden wpis."));
    if (selected_.count("/")) return paste_status(tr("Cannot select root folder.", "Nie można wybrać katalogu głównego."));
    panel.directory = {current_path_, directory_};
    panel.edit = {};
    panel.first = 0;
    panel.set_visible(true);
    set_focus_scope(&panel);
    run_properties(false);
    panel.rows->set_focus();
    update();
}

void SzponterWindow::run_properties(bool apply) {
    auto &panel = *properties_;
    auto generation = ++panel.generation;
    FileOperations::Request job{apply ? Operation::Permissions : Operation::Inspect, panel.directory.path, {}};
    job.directory = panel.directory.version;
    job.trash_root = trash_root_;
    if (apply) {
        panel.edit.freeze(job);
        job.properties = panel.entries;
    } else {
        job.properties.reserve(selected_.size());
        std::set<std::string> seen;
        for (auto index : visible_) {
            const auto &item = files_[index];
            auto it = selected_.find(item.row_key());
            if (it != selected_.end() && seen.insert(item.full_path).second) {
                auto &entry = job.properties.emplace_back();
                entry.item.source = {item.full_path, it->second};
                entry.deleted = item.restore.deleted;
            }
        }
    }
    panel.issue.clear();
    panel.notice.clear();
    start_operation(std::move(job), [this, generation, apply](auto result, auto, bool) {
        auto &view = *properties_;
        if (apply && result.published && operation_navigation_ == navigation_) {
            schedule_scan();
            if (recursive_) restart_search(true);
        }
        if (!view.is_visible() || generation != view.generation) return;
        view.scanning = false;
        view.progress.clear();
        view.entries = std::move(result.properties);
        view.edit.reset(view.entries);
        view.notice = std::move(result.detail);
        if (!apply && result.error != ECANCELED && !executor_.progress().stop && !view.entries.empty() &&
            (view.entries.size() > 1 || S_ISDIR(view.entries.front().item.metadata.st_mode)))
            measure_properties(generation);
        view.refresh();
        view.rows->set_focus();
    });
    panel.scanning = executor_.active();
    panel.stop->set_enabled(panel.scanning);
    panel.progress = panel.scanning ? progress_text_ : "";
    if (!panel.scanning) panel.issue = error_;
    panel.refresh();
}

void SzponterWindow::measure_properties(unsigned long generation) {
    auto &panel = *properties_;
    const auto &first = panel.entries.front().item.source;
    FileOperations::Request measurement{Operation::Measure, first.path, {}, first.version};
    if (panel.entries.size() > 1) {
        measurement.sources.reserve(panel.entries.size());
        for (const auto &entry : panel.entries) measurement.sources.push_back(entry.item.source);
    }
    start_operation(std::move(measurement), [this, generation](auto result, auto, bool) {
        auto &view = *properties_;
        if (!view.is_visible() || generation != view.generation) return;
        view.scanning = false;
        view.progress = Message(result.ok ? tr("Total: ", "Razem: ") : result.error == ECANCELED ? tr("Cancelled: ", "Anulowano: ") : tr("Partial result: ", "Niepełny wynik: ")) +
                        measurement_text(executor_.progress());
        if (!result.ok && result.error != ECANCELED) view.issue = result.detail;
        view.refresh();
        view.rows->set_focus();
    });
    panel.scanning = executor_.active();
    panel.stop->set_enabled(panel.scanning);
    if (panel.scanning) panel.progress = tr("Measuring…", "Pomiar…");
    else panel.issue = error_;
}

bool SzponterWindow::selected_item(FileItem &item) const {
    if (selected_.size() != 1) return false;
    const auto &[path, version] = *selected_.begin();
    for (auto index : visible_) {
        const auto &entry = files_[index];
        if (entry.row_key() == path && same_object(entry.version, version)) {
            item = entry;
            return path != "/";
        }
    }
    return false;
}

void SzponterWindow::reveal_name(const std::string &name) {
    if (name.front() == '.' && !show_hidden_) {
        show_hidden_ = true;
        hidden_btn_->set_style(ButtonStyle::Primary);
    }
    if (lower(name).find(lower(trim(search_->text()))) == std::string::npos) search_->set_text({});
}

void SzponterWindow::refresh_operation(Message message, const std::string &select, file_version_t created) {
    if (request_) { dirty_ = true; return; }
    pending_select_ = select;
    pending_created_ = created;
    pending_selection_.clear();
    if (!select.empty() && !created.filesystem) reveal_name(select);
    schedule_scan();
    error_ = std::move(message);
    update(status_);
}

bool SzponterWindow::capture_selection(const FileItem &item, Selection &target) {
    if (editing_name()) end_name_edit();
    target = {item.full_path, navigation_};
    if (!directory_version(current_path_, target.directory) ||
        szpont_lversion(item.full_path.c_str(), &target.source)) {
        refresh_operation(tr("Cannot inspect selection: ", "Nie można sprawdzić zaznaczenia: ") + error_text(errno));
        return false;
    }
    if (!same_object(directory_, target.directory) || !same_object(item.version, target.source)) {
        refresh_operation(tr("Selection cancelled: the folder or item was replaced.", "Anulowano: katalog lub element podmieniony."));
        return false;
    }
    if (!target.source.filesystem || target.source.filesystem != target.directory.filesystem) {
        refresh_operation(tr("Cannot modify a mount point or unsupported filesystem.", "Nie można zmieniać punktu montowania ani nieobsługiwanego systemu plików."));
        return false;
    }
    return true;
}

void SzponterWindow::update_link_preview() {
    link_mode_->set_text(absolute_link_ ? tr("Absolute", "Bezwzględne") : tr("Relative", "Względne"));
    link_text_ = absolute_link_ ? edit_target_.path : edit_target_.path.substr(edit_target_.path.find_last_of('/') + 1);
    link_preview_->set_entries(wrapped_rows({tr("Target: ", "Cel: ") + link_text_}, link_preview_->bounds().width - ui_px(32)));
    link_preview_->restore_selection(0);
}

void SzponterWindow::begin_document() {
    if (name_edit_ == NameEdit::Document) return template_list_->set_focus();
    if (recursive_ || request_ || unavailable_ || pending_created_.filesystem || current_path_.empty() ||
        protected_path(current_path_) || dialog_->is_visible() || chooser_->is_visible() || executor_.active() || waiting_) return;
    if (editing_name()) end_name_edit();
    if (templates_path_.empty() || protected_path(templates_path_)) return show_templates({});
    FileOperations::Request scan{Operation::ScanTemplates, templates_path_, current_path_, {}, directory_};
    start_operation(std::move(scan), [this, path = templates_path_, destination = directory_](auto result, auto, bool current) {
        if (!current || result.error == ECANCELED || !same_object(destination, directory_)) return;
        if (path != templates_path_) return paste_status(tr("Templates folder changed. Retry Ctrl+N.", "Katalog szablonów zmienił się. Ponów Ctrl+N."));
        show_templates(std::move(result));
    });
}

void SzponterWindow::run_template_save(FileOperations::Request request) {
    if (request_ || recursive_ || unavailable_ || current_path_ != request.source ||
        !same_object(directory_, request.directory) || templates_path_ != request.destination ||
        request.trash_root != trash_root_ || protected_path(request.destination))
        return paste_status(tr("Location changed. Save template again.", "Lokalizacja zmieniła się. Ponów zapis szablonu."));
    auto job = request;
    start_operation(std::move(job), [this, request = std::move(request)](auto result, auto, bool current) mutable {
        if (result.published) {
            templates_.clear();
            auto message = result.ok ? tr("Saved template: ", "Zapisano szablon: ") + request.name + tr(" · Ctrl+N: use template", " · Ctrl+N: użyj szablonu") :
                                       tr("Template published, save unconfirmed: ", "Opublikowano szablon, nie potwierdzono zapisu: ") + result.detail;
            if (current && current_path_ == request.destination) refresh_operation(message, request.name);
            if (templates_path_ != request.destination) return paste_status(message);
            return start_operation({Operation::ScanTemplates, templates_path_, {}},
                [this, path = templates_path_, message](auto scan, auto, bool) {
                    if (scan.ok && path == templates_path_) show_templates(std::move(scan), false);
                    paste_status(message);
                });
        }
        if (result.error == ECANCELED && !result.cleanup_failed) return;
        if (!current || result.cleanup_failed) return paste_status(result.detail);
        if (!result.ok) result.report.push_back(tr("Target: ", "Cel: ") + request.destination + "/" + request.name);
        request.template_plan = std::move(result.template_plan);
        show_report(std::move(result), std::move(request));
    });
}

void SzponterWindow::show_templates(FileOperations::Result result, bool activate) {
    templates_.clear();
    std::vector<LocalRow> rows{{tr("Empty document", "Pusty dokument"), "text/plain · 0 B", ":file"}};
    if (!result.ok) result.templates.clear();
    for (auto &doc : result.templates) {
        const auto &path = doc.file.path;
        auto name = path.substr(path.find_last_of('/') + 1);
        if (doc.project) {
            rows.push_back({name, tr("Project · ", "Projekt · ") + std::to_string(doc.files) + tr(" files · ", " plików · ") + file_size(doc.size), ":folder"});
            templates_.push_back(std::move(doc));
            continue;
        }
        if (name.size() >= 8 && lower(name.substr(name.size() - 8)) == ".desktop") continue;
        auto mime = SzpontDesktop::XdgRegistry::document_type(name);
        if (mime.empty()) mime = "application/octet-stream";
        rows.push_back({name, mime + " · " + file_size(doc.size), ":file"});
        templates_.push_back(std::move(doc));
    }
    template_list_->set_entries(std::move(rows));
    template_list_->set_selected(0, false);
    if (activate) begin_name_edit(NameEdit::Document);
    if (result.error) paste_status(result.detail);
}

void SzponterWindow::run_project(FileOperations::Request request) {
    if (request_ || recursive_ || unavailable_ || current_path_ != DocumentManifest::folder(request.destination) ||
        !same_object(directory_, request.directory) || templates_path_ != DocumentManifest::folder(request.source) ||
        request.trash_root != trash_root_ || protected_path(request.destination) || protected_path(request.source))
        return paste_status(tr("Location changed. Retry Ctrl+N.", "Lokalizacja zmieniła się. Ponów Ctrl+N."));
    cancel_open();
    if (request.operation == Operation::PreviewProject) {
        auto job = request;
        start_operation(std::move(job), [this, request = std::move(request)](auto result, auto, bool current) mutable {
            if (!current || result.error == ECANCELED) return;
            show_report(std::move(result), std::move(request));
        });
        if (executor_.active()) end_name_edit();
    } else {
        start_operation(std::move(request), [this](auto result, auto, bool current) {
            if (result.recovery.id) return show_report(std::move(result));
            finish_transfer(std::move(result), current);
        });
    }
}

void SzponterWindow::begin_name_edit(NameEdit mode, const std::string &initial) {
    if (recursive_ || request_ || unavailable_ || pending_created_.filesystem || current_path_.empty() || protected_path(current_path_) ||
        dialog_->is_visible() || chooser_->is_visible() || executor_.active() || waiting_) return;
    if (mode == NameEdit::Rename && selected_.size() > 1) mode = NameEdit::BatchRename;
    if (mode == name_edit_) { new_folder_name_->set_focus(); return; }
    std::string text = initial;
    if (mode == NameEdit::BatchRename || mode == NameEdit::SaveTemplate) {
        const bool saving = mode == NameEdit::SaveTemplate;
        if (saving && (templates_path_.empty() || protected_path(templates_path_)))
            return paste_status(tr("Account templates folder unavailable.", "Brak dostępnego katalogu szablonów konta."));
        if (selected_.empty()) return;
        FileOperations::Request batch{Operation::PreviewRename, {}, current_path_, {}, directory_};
        if (saving) {
            batch.operation = Operation::SaveTemplate;
            batch.source = current_path_;
            batch.destination = templates_path_;
        }
        batch.trash_root = trash_root_;
        for (auto index : visible_) {
            const auto &item = files_[index];
            auto selected = selected_.find(item.full_path);
            if (selected == selected_.end()) continue;
            if (protected_path(item.full_path)) return paste_status(tr("Cannot use Trash.", "Nie można użyć Kosza."));
            if (saving && selected_.size() == 1 && text.empty()) text = item.name;
            batch.sources.push_back({item.full_path, selected->second});
        }
        if (batch.sources.size() != selected_.size()) return refresh_operation(tr("Selection changed.", "Zaznaczenie uległo zmianie."));
        selection_edit_ = std::move(batch);
        edit_target_ = {current_path_, navigation_, {}, directory_};
        if (text.empty()) text = saving ? "Projekt" : "Dokument {001}{ext}";
    } else if (mode == NameEdit::Rename || mode == NameEdit::Link) {
        FileItem item;
        if (!selected_item(item) || protected_path(item.full_path) || !capture_selection(item, edit_target_)) return;
        if (mode == NameEdit::Link) {
            if (item.is_symlink || (!S_ISDIR(item.mode) && !S_ISREG(item.mode))) return;
            absolute_link_ = false;
            text = "Link to " + item.name;
        } else text = item.name;
    } else {
        if (!directory_.filesystem) return paste_status(tr("Cannot verify this folder on this filesystem.", "Nie można sprawdzić katalogu na tym systemie plików."));
        edit_target_ = {current_path_, navigation_, {}, directory_};
        if (mode == NameEdit::Paste) text = conflict_.path.substr(conflict_.path.find_last_of('/') + 1);
    }
    name_edit_ = mode;
    error_.clear();
    new_folder_name_->set_placeholder(mode == NameEdit::Document ? tr("Document name, e.g. Notes.txt", "Nazwa dokumentu, np. Notatki.txt") :
                                      mode == NameEdit::DirectoryTree ? tr("Projects/London/Documents", "Projekty/Łódź/Dokumenty") :
                                      mode == NameEdit::Folder ? tr("New folder name", "Nazwa nowego katalogu") : tr("New name", "Nowa nazwa"));
    new_folder_name_->set_text(text);
    create_folder_btn_->set_text(mode == NameEdit::BatchRename || mode == NameEdit::SaveTemplate || mode == NameEdit::DirectoryTree ? tr("Preview", "Podgląd") : mode == NameEdit::Rename ? tr("Rename", "Zmień nazwę") :
                                 mode == NameEdit::Paste ? tr("Paste", "Wklej") : tr("Create", "Utwórz"));
    int selected = template_list_->selected();
    if (mode == NameEdit::Document && selected > 0 && size_t(selected) <= templates_.size() && templates_[selected - 1].project)
        create_folder_btn_->set_text(tr("Preview", "Podgląd"));
    new_folder_name_->set_visible(true);
    create_folder_btn_->set_visible(true);
    cancel_folder_btn_->set_visible(true);
    layout_controls();
    new_folder_name_->set_focus();
    update();
}

void SzponterWindow::end_name_edit() {
    selection_edit_ = {};
    name_edit_ = NameEdit::Inactive;
    new_folder_name_->set_visible(false);
    create_folder_btn_->set_visible(false);
    cancel_folder_btn_->set_visible(false);
    layout_controls();
    list_->set_focus();
    update();
}

void SzponterWindow::finish_name_edit() {
    if (!editing_name() || request_ || executor_.active() || waiting_ || recursive_ || unavailable_ ||
        protected_path(current_path_)) return;
    if (edit_target_.navigation != navigation_ || !same_object(edit_target_.directory, directory_)) {
        end_name_edit();
        return paste_status(tr("Operation cancelled: active folder changed.", "Anulowano: aktywny katalog zmieniony."));
    }
    std::string name = trim(new_folder_name_->text());
    if (name_edit_ == NameEdit::DirectoryTree) {
        if (name.empty() || !Utf8::valid(name)) return paste_status(tr("Enter a relative UTF-8 path.", "Podaj względną ścieżkę w UTF-8."));
        FileOperations::Request tree{Operation::DirectoryTree, {}, current_path_, {}, edit_target_.directory};
        tree.name = std::move(name);
        tree.trash_root = trash_root_;
        run_directory_tree(std::move(tree));
        if (executor_.active()) end_name_edit();
        return;
    }
    if (name_edit_ == NameEdit::BatchRename) {
        auto batch = std::move(selection_edit_);
        batch.name = std::move(name);
        end_name_edit();
        return run_rename_batch(std::move(batch));
    }
    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
        name.find('\0') != std::string::npos) return paste_status(tr("Invalid name.", "Błędna nazwa."));
    if (name_edit_ == NameEdit::SaveTemplate) {
        if (!Utf8::valid(name) || name.front() == '.' || (name.size() >= 8 && lower(name.substr(name.size() - 8)) == ".desktop"))
            return paste_status(tr("Enter a visible template name without the .desktop extension.", "Podaj widoczną nazwę szablonu bez rozszerzenia .desktop."));
        auto batch = std::move(selection_edit_);
        batch.name = std::move(name);
        end_name_edit();
        return run_template_save(std::move(batch));
    }
    auto full = current_path_ == "/" ? "/" + name : current_path_ + "/" + name;
    if (protected_path(full)) return paste_status(tr("This name is reserved for Trash.", "Nazwa zastrzeżona dla kosza."));
    if (name_edit_ == NameEdit::Rename) {
        end_name_edit();
        return start_operation({Operation::Rename, edit_target_.path, full, edit_target_.source, edit_target_.directory},
            [this, name](auto result, auto, bool current) {
                Message message;
                if (result.published && !result.ok) message = tr("Renamed; durability uncertain: ", "Nazwa zmieniona, trwałość niepewna: ") + result.detail;
                else if (!result.ok) message = (result.conflict ? tr("Rename conflict: ", "Konflikt nazw: ") : tr("Rename failed: ", "Nie zmieniono nazwy: ")) + result.detail;
                if (current) refresh_operation(message, result.published ? name : "");
                else paste_status(message.empty() ? tr("Renamed to ", "Zmieniono nazwę na ") + name : message);
            });
    }
    if (name_edit_ == NameEdit::Paste) {
        end_name_edit();
        return paste_clipboard(name);
    }
    auto mode = name_edit_;
    FileOperations::DocumentTemplate doc;
    if (mode == NameEdit::Document) {
        auto index = template_list_->selected();
        if (index < 0 || size_t(index) > templates_.size()) return paste_status(tr("Select a document or template.", "Wybierz dokument lub szablon."));
        if (index) {
            doc = templates_[index - 1];
            if (doc.file.path.substr(0, doc.file.path.find_last_of('/')) != templates_path_)
                return paste_status(tr("Templates folder changed. Cancel and retry Ctrl+N.", "Katalog szablonów zmienił się. Anuluj i ponów Ctrl+N."));
            if (doc.project) {
                if (!Utf8::valid(name) || std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; }))
                    return paste_status(tr("Enter a valid project name.", "Podaj poprawną nazwę projektu."));
                FileOperations::Request project{Operation::PreviewProject, doc.file.path, full, doc.file.version, edit_target_.directory};
                project.name = name;
                project.trash_root = trash_root_;
                project.document_template = std::move(doc);
                return run_project(std::move(project));
            }
        }
        auto type = file_type(name, S_IFREG);
        if (type == FileType::DesktopApp || (!index && type == FileType::Image))
            return paste_status(tr("Choose a document name, e.g. Notes.txt.", "Wybierz nazwę dokumentu, np. Notatki.txt."));
    }
    auto operation = mode == NameEdit::Link ? Operation::CreateLink :
                     mode == NameEdit::Folder ? Operation::CreateDirectory : Operation::CreateDocument;
    cancel_open();
    FileOperations::Request request{operation, {}, current_path_, {}, edit_target_.directory};
    request.document_template = std::move(doc);
    if (mode == NameEdit::Link) {
        request.source = edit_target_.path;
        request.version = edit_target_.source;
        request.link_text = link_text_;
    }
    request.name = name;
    start_operation(std::move(request), [this, mode, name, target = edit_target_, folder = current_path_, id = open_id_](auto result, auto, bool current) {
        const bool same_view = !request_ && target.navigation == navigation_ && folder == current_path_ &&
                               same_object(target.directory, directory_);
        if (!result.published) {
            if (!same_view || operation_request_ != request_serial_) return;
            if (mode == NameEdit::Link) {
                if (result.skipped && !result.cleanup_failed) return paste_status(tr("Link creation skipped.", "Pominięto tworzenie dowiązania."));
                return paste_status(result.detail);
            }
            if (current && result.error != ECANCELED) begin_name_edit(mode, name);
            return paste_status(result.error == EEXIST && !result.cleanup_failed ? tr("Name already exists. Choose another name.", "Nazwa już istnieje. Wybierz inną.") : result.detail);
        }
        Message message;
        if (result.sync_failed) message = tr("Created; durability uncertain: ", "Utworzono, trwałość niepewna: ") + result.detail;
        else if (!result.ok) message = tr("Created; cannot verify new item: ", "Utworzono, nie można sprawdzić nowego elementu: ") + result.detail;
        if (!current || !same_view) {
            if (!message.empty()) paste_status(message + " (" + folder + ")");
            return;
        }
        refresh_operation(message, result.created.filesystem ? result.published_name : "", result.created);
        if (mode == NameEdit::Document && result.ok && id == open_id_) created_open_id_ = id;
    });
    if (executor_.active()) end_name_edit();
}

void SzponterWindow::run_directory_tree(FileOperations::Request request) {
    cancel_open();
    auto job = request;
    start_operation(std::move(job), [this, request = std::move(request)](auto result, auto, bool current) mutable {
        const bool preview = request.levels.empty();
        current = current && !recursive_ && current_path_ == request.destination && same_object(directory_, request.directory);
        if (preview && !current) return;
        if (!preview && result.ok && current) {
            load_directory((request.destination == "/" ? "" : request.destination) + "/" + request.name);
            request_->identity = result.created;
            request_->opened = true;
            request.levels = std::move(result.levels);
            request_->tree = std::make_unique<FileOperations::Request>(std::move(request));
            return;
        }
        if (result.report.empty()) result.report.push_back(request.name);
        if (!current) return show_report(std::move(result));
        request.levels = std::move(result.levels);
        show_report(std::move(result), std::move(request));
    });
}

SzponterWindow::~SzponterWindow() {
    ThemeManager::instance().region_changed.disconnect(search_region_);
    if (page_timer_) Application::instance()->cancel_timer(page_timer_);
    if (manifest_timer_) Application::instance()->cancel_timer(manifest_timer_);
    if (user_dirs_->fd() >= 0) Application::instance()->unwatch_fd(user_dirs_->fd());
    user_dirs_.reset();
    if (bookmark_timer_) Application::instance()->cancel_timer(bookmark_timer_);
    if (bookmark_edit_) pthread_join(bookmark_edit_->thread, nullptr);
    cancel_open();
    if (open_event_ >= 0) {
        Application::instance()->unwatch_fd(open_event_);
        if (opening_) pthread_join(opening_->thread, nullptr);
        ::close(open_event_);
    }
    stop_search();
    if (operation_timer_) Application::instance()->cancel_timer(operation_timer_);
    if (executor_.active()) {
        executor_.cancel();
        FileOperations::RemovePlan plan;
        release_cut(executor_.join(plan));
    }
    if (report_->reviewing) release_cut({});
    stop_monitor();
    waiting_ = false;
    X11Backend::instance().cancel_pastes(this);
}

void SzponterWindow::paste_status(const Message &message) {
    error_ = message;
    update(status_);
}

void SzponterWindow::release_cut(const FileOperations::Result &result) {
    if (!cut_owner_) return;
    X11Backend::FileFormats remaining;
    std::set<std::string> consumed(result.published_paths.begin(), result.published_paths.end());
    for (const auto &item : result.transfers)
        if (!item.source_retained && (item.state == FileOperations::TransferState::Published ||
            item.state == FileOperations::TransferState::PartialMerge)) consumed.insert(item.source.path);
    const bool update_offer = !consumed.empty() || !result.retained_folders.empty() || (!cut_parents_.empty() && result.pending_move);
    if (update_offer) {
        auto &files = cut_offer_.files;
        size_t kept = 0;
        for (size_t i = 0; i < files.size(); ++i) {
            if (consumed.count(files[i].path)) continue;
            for (const auto &folder : result.retained_folders)
                if (folder.path == files[i].path && same_object(files[i].version, folder.version))
                    files[i].version = folder.version;
            if (kept != i) {
                files[kept] = std::move(files[i]);
                if (!cut_parents_.empty()) cut_parents_[kept] = cut_parents_[i];
            }
            ++kept;
        }
        files.resize(kept);
        if (!cut_parents_.empty()) cut_parents_.resize(kept);
        if (!cut_offer_.transaction) cut_offer_.transaction = cut_owner_;
        if (!files.empty()) remaining = encode_selection(cut_offer_, cut_parents_, result.pending_move);
    }
    X11Backend::instance().end_cut(backend_handle(), cut_owner_, update_offer, remaining);
    cut_offer_ = {};
    cut_parents_.clear();
    cut_owner_ = 0;
}

void SzponterWindow::start_operation(FileOperations::Request request, Completion completion) {
    if (closing_) return;
    // Retry is authorized by the journal alone. Only reacquire the clipboard
    // if it still carries the remainder of this exact move, even across windows.
    if (request.operation != Operation::Resume && (request.operation != Operation::Move || request.resume.empty()))
        return launch_operation(std::move(request), std::move(completion));
    waiting_ = true;
    X11Backend::instance().paste_data(backend_handle(), {search_cut},
        [this, request = std::move(request), completion = std::move(completion)](auto data) mutable {
            if (!waiting_ || closing_) return;
            waiting_ = false;
            X11Backend::FileOffer group;
            std::vector<file_version_t> parents;
            unsigned long journal{};
            if (data && decode_search_cut(data->bytes, group, parents, journal) && journal &&
                journal == request.history_entry.id && X11Backend::instance().begin_cut(backend_handle(), data->owner)) {
                cut_owner_ = data->owner;
                cut_offer_ = std::move(group);
                cut_parents_ = std::move(parents);
            }
            launch_operation(std::move(request), std::move(completion));
        }, this);
}

void SzponterWindow::launch_operation(FileOperations::Request request, Completion completion) {
    auto operation = request.operation;
    if (int error = executor_.start(std::move(request))) {
        release_cut({});
        return paste_status(tr("Cannot start file operation: ", "Nie można rozpocząć operacji na plikach: ") + error_text(error));
    }
    active_operation_ = operation;
    operation_navigation_ = navigation_;
    operation_request_ = request_serial_;
    completion_ = std::move(completion);
    operation_label_ = operation == Operation::Copy ? tr("Copy", "Kopiuj") : operation == Operation::Move ? tr("Move", "Przenieś") :
                       operation == Operation::ClipboardDocument ? tr("Document from clipboard", "Dokument ze schowka") :
                       operation == Operation::PreviewArchive ? tr("Verify USTAR", "Sprawdź USTAR") :
                       operation == Operation::ExtractArchive ? tr("Extract USTAR", "Rozpakuj USTAR") :
                       operation == Operation::RecoverArchive ? tr("Recover USTAR", "Odzyskiwanie USTAR") :
                       operation == Operation::Resume ? tr("Resume transfer", "Wznów transfer") : operation == Operation::Rollback ? tr("Undo transfer", "Cofnij transfer") :
                       operation == Operation::Discard ? tr("Discard recovery record", "Odrzuć zapis odzyskiwania") :
                       operation == Operation::History || operation == Operation::Forget ? tr("Undo history", "Historia cofania") :
                       operation == Operation::Measure ? tr("Measuring", "Pomiar") :
                       operation == Operation::Usage ? tr("Disk usage", "Zajętość") :
                       operation == Operation::PreparePurge ? tr("Checking Trash", "Sprawdzanie Kosza") :
                       operation == Operation::Purge ? tr("Removing from Trash", "Usuwanie z Kosza") :
                       operation == Operation::Inspect ? tr("Reading properties", "Odczyt właściwości") :
                       operation == Operation::Permissions ? tr("Changing permissions", "Zmiana praw") :
                       operation == Operation::Duplicate ? tr("Duplicate", "Duplikuj") :
                       operation == Operation::FindDuplicates ? tr("Duplicates", "Duplikaty") :
                       operation == Operation::FindLinks ? tr("Finding links", "Wyszukiwanie dowiązań") :
                       operation == Operation::SplitLink ? tr("Separating link", "Rozdzielanie dowiązania") :
                       operation == Operation::Compare || operation == Operation::Recompare ? tr("Comparison", "Porównanie") :
                       operation == Operation::DiscardComparison ? tr("Discarding plan", "Porzucanie planu") :
                       operation == Operation::Synchronize ? tr("Synchronization", "Synchronizacja") :
                       operation == Operation::CreateDirectory ? tr("New folder", "Nowy katalog") :
                       operation == Operation::DirectoryTree ? tr("Folder hierarchy", "Hierarchia katalogów") :
                       operation == Operation::ScanTemplates ? tr("Templates", "Szablony") :
                       operation == Operation::PreviewProject ? tr("Project preview", "Podgląd projektu") :
                       operation == Operation::SaveTemplate ? tr("Saving template", "Zapis szablonu") :
                       operation == Operation::CreateDocument ? tr("New document", "Nowy dokument") :
                       operation == Operation::CreateLink ? tr("Create link", "Utwórz dowiązanie") :
                       operation == Operation::RepairLink ? tr("Repair link", "Napraw dowiązanie") :
                       operation == Operation::PreviewLinks ? tr("Scan broken links", "Szukaj uszkodzonych dowiązań") :
                       operation == Operation::RepairLinks ? tr("Repair links", "Napraw dowiązania") :
                       operation == Operation::LocateLink ? tr("Locate target", "Znajdź cel") :
                       operation == Operation::PreviewRename ? tr("Name preview", "Podgląd nazw") :
                       operation == Operation::BatchRename ? tr("Renaming", "Zmiana nazw") :
                       operation == Operation::ResumeRename ? tr("Resuming rename", "Wznawianie zmiany nazw") :
                       operation == Operation::RollbackRename ? tr("Restoring names", "Przywracanie nazw") :
                       operation == Operation::Rename ? tr("Rename", "Zmień nazwę") :
                       operation == Operation::Undo ? tr("Undo", "Cofnij") :
                       operation == Operation::ResumeTrash || operation == Operation::StopTrash ? tr("Trash recovery", "Odzyskiwanie kosza") :
                       operation == Operation::Restore ? tr("Restore", "Przywróć") :
                       operation == Operation::PrepareEmpty || operation == Operation::Empty ? tr("Empty Trash", "Opróżnij kosz") : tr("Trash", "Kosz");
    progress_text_ = operation_label_ + "…";
    error_.clear();
    paste_btn_->set_enabled(false);
    cancel_operation_->set_enabled(true);
    cancel_operation_->set_visible(true);
    layout_controls();
    update(status_);
    operation_timer_ = Application::instance()->set_interval(80, [this] { poll_operation(); });
}

void SzponterWindow::poll_operation() {
    const auto &p = executor_.progress();
    auto phase = p.phase.load();
    if (phase != Phase::Finished) {
        if (closing_) executor_.cancel();
        if (properties_->scanning) {
            properties_->progress = (p.stop ? tr("Cancelling… ", "Anulowanie… ") : operation_label_ + "… ") +
                (active_operation_ == Operation::Measure ? measurement_text(p) :
                 Message(std::to_string(p.item.load())) + " / " + std::to_string(p.count));
            properties_->update();
            return;
        }
        if (conflict_dialog_ && !dialog_->is_visible()) {
            conflict_dialog_ = false;
            if (p.decision == FileOperations::Decision::Waiting) executor_.cancel();
        }
        if (!p.stop && p.decision == Decision::Waiting && !dialog_->is_visible() && !documents_->is_visible() &&
            !chooser_->is_visible() && !report_->is_visible()) {
            if (auto item = p.conflict_item.load()) {
                const auto &conflict = p.conflict;
                if (conflict.existing.file.version.filesystem) documents_->present(conflict);
                else {
                    conflict_dialog_ = true;
                    auto path = conflict.existing.file.path.empty() ? executor_.conflict_name(item) : conflict.existing.file.path;
                    auto message = (conflict.changed ? tr("Destination disappeared:\n", "Cel zniknął:\n") : tr("Already exists:\n", "Już istnieje:\n")) + path;
                    dialog_->present(tr("Name conflict", "Konflikt nazw"), message, conflict.changed ? tr("Create", "Utwórz") : tr("Keep both", "Zachowaj oba"),
                        [this] { conflict_dialog_ = false; executor_.resolve(Decision::KeepBoth); },
                        tr("Skip", "Pomiń"), [this] { conflict_dialog_ = false; executor_.resolve(Decision::Skip); });
                }
            }
        }
        cancel_operation_->set_enabled(!p.stop && (p.count || (p.gate == FileOperations::Gate::Open && phase != Phase::Cleanup)));
        Message action = phase == Phase::Cleanup ? tr("cleaning up", "porządkowanie") : p.cancelled() ? tr("cancelling", "anulowanie") :
            phase == Phase::Scanning ? tr("scanning", "skanowanie") : phase == Phase::Copying ? tr("copying", "kopiowanie") :
            phase == Phase::ComparingConflict ? tr("comparing conflicting files", "porównywanie kolidujących plików") :
            phase == Phase::ComparingStage ? tr("checking temporary copy", "sprawdzanie kopii tymczasowej") :
            phase == Phase::ComparingPublished ? tr("checking published copy", "sprawdzanie opublikowanej kopii") :
            phase == Phase::Verifying ? tr("verifying", "weryfikacja") : phase == Phase::Publishing ? tr("publishing", "publikowanie") :
            phase == Phase::Syncing ? tr("syncing", "synchronizacja") : tr("removing", "usuwanie");
        auto entries = std::to_string(p.total_entries.load());
        auto bytes = file_size(p.total_bytes.load());
        if (phase == Phase::ComparingStage || phase == Phase::ComparingPublished) {
            entries = std::to_string(p.verified_entries.load()) + "/" + std::to_string(p.verify_entries.load());
            bytes = file_size(p.verified_bytes.load()) + " / " + file_size(p.verify_bytes.load());
        } else if (phase == Phase::Copying || phase == Phase::Removing) {
            entries = std::to_string(p.entries.load()) + "/" + entries;
            bytes = file_size(p.bytes.load()) + " / " + bytes;
        }
        auto group = p.count ? " " + std::to_string(p.item.load()) + "/" + std::to_string(p.count) : "";
        progress_text_ = operation_label_ + group + ": " + (p.stop ? tr("cancelling", "anulowanie") : action);
        auto space = space_text(p.space.load(), p.blocks_known.load(), p.required.load(), p.available.load());
        if (!space.empty()) progress_text_ += " · " + space;
        if (p.nodes_known) progress_text_ += tr(" · inodes ", " · i-węzły ") + std::to_string(p.nodes.load()) + "/" +
                                             std::to_string(p.free_nodes.load());
        if (phase == Phase::ComparingConflict)
            progress_text_ += " · " + file_size(p.verified_bytes.load()) + " / " + file_size(p.verify_bytes.load());
        else if ((!executor_.creating() || active_operation_ == Operation::CreateDocument ||
                  active_operation_ == Operation::ClipboardDocument) && (!p.count || p.total_entries))
            progress_text_ += " · " + entries + tr(" items · ", " elem. · ") + bytes;
        update(status_);
        return;
    }

    Application::instance()->cancel_timer(operation_timer_);
    operation_timer_ = 0;
    FileOperations::RemovePlan plan;
    if (conflict_dialog_) { dialog_->dismiss(); conflict_dialog_ = false; }
    if (documents_->is_visible()) documents_->buttons[0]->on_click();
    auto result = executor_.join(plan);
    if (!result.review || closing_) release_cut(result);
    if (result.history_loaded) undo_history_ = std::move(result.history);
    auto completion = std::move(completion_);
    progress_text_.clear();
    cancel_operation_->set_visible(false);
    paste_btn_->set_enabled(!unavailable_);
    layout_controls();
    update(status_);
    bool property_job = active_operation_ == Operation::Measure || active_operation_ == Operation::Inspect ||
                        active_operation_ == Operation::Permissions;
    if (closing_) {
        if (property_job || result.ok || (result.error == ECANCELED && !result.published && !result.cleanup_failed))
            return;
        session_close(CloseAction::Resume);
    }
    if (property_job) return completion(std::move(result), {}, false);
    closing_ = false;
    bool current = !request_ && operation_request_ == request_serial_ &&
                   operation_navigation_ == navigation_ && current_directory();
    // Batch reports belong to their snapshot, independent of the active view.
    // Suppress stale confirmations for single operations after navigation.
    if (!current && result.ok && result.report.empty() && !result.positions && !result.emptied.filesystem && !result.comparison &&
        active_operation_ != Operation::PreviewArchive && active_operation_ != Operation::ExtractArchive && active_operation_ != Operation::RecoverArchive &&
        active_operation_ != Operation::SaveTemplate && active_operation_ != Operation::ScanTemplates &&
        active_operation_ != Operation::DiscardComparison && active_operation_ != Operation::SplitLink &&
        active_operation_ != Operation::Restore && active_operation_ != Operation::Trash && !result.usage &&
        active_operation_ != Operation::Undo && active_operation_ != Operation::History &&
        active_operation_ != Operation::Resume && active_operation_ != Operation::Rollback &&
        active_operation_ != Operation::ResumeRename && active_operation_ != Operation::RollbackRename &&
        active_operation_ != Operation::Discard && active_operation_ != Operation::Forget) return;
    completion(std::move(result), std::move(plan), current);
}

void SzponterWindow::run_rename_batch(FileOperations::Request batch) {
    if (batch.operation == Operation::PreviewRename) {
        auto preview = batch;
        return start_operation(std::move(preview), [this, batch = std::move(batch)](auto result, auto, bool current) mutable {
            if (!current || recursive_ || result.error == ECANCELED) return;
            if (result.report.empty()) return refresh_operation(result.detail);
            if (result.ok) batch.rename_targets = std::move(result.rename_targets);
            show_report(std::move(result), std::move(batch));
        });
    }
    start_transfer_group(std::move(batch));
}

void SzponterWindow::duplicate_selected() {
    if (recursive_ || request_ || unavailable_ || waiting_ || executor_.active() || editing_name() ||
        dialog_->is_visible() || chooser_->is_visible() || protected_path(current_path_)) return;
    if (selected_.empty()) return paste_status(tr("Select a file or folder first.", "Najpierw wybierz plik lub katalog."));
    FileOperations::Request batch{Operation::Duplicate, {}, current_path_, {}, directory_};
    for (auto index : visible_) {
        const auto &item = files_[index];
        auto selected = selected_.find(item.full_path);
        if (selected == selected_.end()) continue;
        if (protected_path(item.full_path)) return paste_status(tr("Cannot duplicate Trash.", "Nie można powielić kosza."));
        batch.sources.push_back({item.full_path, selected->second});
    }
    if (batch.sources.size() != selected_.size()) return refresh_operation(tr("Selection changed. Please select again.", "Zaznaczenie zmienione. Wybierz ponownie."));
    start_transfer_group(std::move(batch));
}

void SzponterWindow::copy_selected(bool cut) {
    if (refresh_calendar()) return;
    if (collection_ && cut) return;
    if (cut && (request_ || unavailable_ || waiting_ || executor_.active() || editing_name() ||
                protected_path(current_path_) || !current_directory())) return;
    if (cut_owner_) return;
    if (selected_.empty()) return paste_status(tr("Select a file or folder first.", "Najpierw wybierz plik lub katalog."));
    static unsigned long serial = static_cast<unsigned long>(getpid()) << 32;
    X11Backend::FileOffer offer{++serial, cut, {}};
    std::vector<file_version_t> parents;
    std::set<std::string> copied;
    size_t rows = 0;
    for (auto index : visible_) {
        const auto &item = files_[index];
        auto selected = selected_.find(item.row_key());
        if (selected == selected_.end()) continue;
        ++rows;
        if (!copied.insert(item.full_path).second) continue;
        if (!current_result(item, selected->second)) return restart_search();
        if (cut && protected_path(item.full_path)) return paste_status(tr("Use Restore to move items out of Trash.", "Użyj Przywróć, aby przenieść elementy z kosza."));
        file_version_t v{};
        if (szpont_lversion(item.full_path.c_str(), &v)) {
            if (recursive_ || selected_.size() < 2 || !selected->second.filesystem ||
                (errno != EACCES && errno != EPERM && errno != ENOENT && errno != ENOTDIR))
                return paste_status(tr("Selection unavailable: ", "Zaznaczenie niedostępne: ") + item.name);
            v = selected->second; // Let preflight defer this exact object, never a later namesake.
        }
        if (!same_object(selected->second, v) || (recursive_ && !same_version(selected->second, v)))
            return paste_status(tr("Selection unavailable or replaced: ", "Zaznaczenie niedostępne lub podmienione: ") + item.name);
        if (cut && recursive_) {
            auto parent = item.full_path.substr(0, std::max<size_t>(1, item.full_path.rfind('/')));
            if (!S_ISREG(item.mode) || item.is_symlink || !same_version(selected->second, v) ||
                !item.parent.filesystem || !directory_matches(parent, item.parent))
                return paste_status(tr("Search result or parent folder changed: ", "Wynik lub katalog nadrzędny zmieniony: ") + item.full_path);
            parents.push_back(item.parent);
        }
        offer.files.push_back({item.full_path, v});
    }
    if (rows != selected_.size()) return paste_status(tr("Selection changed. Please select again.", "Zaznaczenie zmienione. Wybierz ponownie."));
    if (refresh_calendar()) return;
    auto formats = encode_selection(offer, parents);
    if (formats.empty()) return paste_status(tr("Invalid, duplicate, nested or oversized file selection.", "Błędne, powtórzone, zagnieżdżone lub zbyt duże zaznaczenie."));
    auto status = message_text(cut ? tr("Items cut: %1", "Wycięto: %1 elem.")
                                   : tr("Items copied: %1", "Skopiowano: %1 elem."),
                               std::to_string(offer.files.size()));
    auto cleared = [this, weak = weak_from_this(), cut, status, navigation = navigation_] {
        auto window = weak.lock();
        if (!window || closing_ || navigation != navigation_) return;
        if (cut) schedule_scan();
        if (cut && recursive_ && !request_) restart_search(true);
        if (error_ == status) error_.clear();
        update(status_);
    };
    if (!X11Backend::instance().copy_data(backend_handle(), formats, cleared))
        return paste_status(tr("Could not acquire the X11 clipboard.", "Nie można przejąć schowka X11."));
    paste_status(status);
}

bool SzponterWindow::receive_drop(const std::vector<std::string> &paths) {
    if (paths.empty() || closing_ || request_ || recursive_ || unavailable_ || current_path_.empty() ||
        waiting_ || cut_owner_ || executor_.active() || editing_name() || pending_created_.filesystem ||
        dialog_->is_visible() || documents_->is_visible() || chooser_->is_visible() || report_->is_visible() || properties_->is_visible())
        return false;

    auto reject = [this](const Message &message) {
        paste_status(message);
        return false;
    };
    if (protected_path(current_path_)) return reject(tr("Cannot copy into Trash.", "Nie można kopiować do kosza."));
    FileOperations::Request batch{Operation::Copy, {}, current_path_};
    if (!directory_version(batch.destination, batch.directory))
        return reject(tr("Cannot inspect destination: ", "Nie można sprawdzić celu: ") + error_text(errno));
    if (!same_object(directory_, batch.directory)) return reject(tr("Copy cancelled: destination folder was replaced.", "Kopiowanie anulowane: podmieniony katalog docelowy."));

    // Freeze available URI identities. An unidentified batch member must
    // pass the worker's review before it can participate in publication.
    const auto prefix = current_path_ == "/" ? "/" : current_path_ + "/";
    batch.snapshot_sources = true;
    batch.sources.reserve(paths.size());
    std::set<std::tuple<unsigned long, unsigned long, unsigned long>> identities;
    for (const auto &path : paths) {
        if (path == current_path_ || current_path_.rfind(path + "/", 0) == 0)
            return reject(tr("Cannot copy a folder into itself.", "Nie można kopiować katalogu do siebie."));
        const auto name = path.substr(path.find_last_of('/') + 1);
        if (protected_path(path) || protected_path(prefix + name))
            return reject(tr("This name is reserved for Trash.", "Nazwa zastrzeżona dla kosza."));
        struct stat st{};
        if (lstat(path.c_str(), &st)) {
            if (paths.size() < 2 || (errno != EACCES && errno != EPERM && errno != ENOENT && errno != ENOTDIR))
                return reject(tr("Cannot inspect selection: ", "Nie można sprawdzić zaznaczenia: ") + name);
            batch.sources.push_back({path, {}});
            continue;
        }
        if (S_ISLNK(st.st_mode) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)))
            return reject(tr("Select available files and folders to copy.", "Wybierz dostępne pliki i katalogi do skopiowania."));
        file_version_t version{};
        if (szpont_lversion(path.c_str(), &version))
            return reject(tr("Selection unavailable or replaced: ", "Zaznaczenie niedostępne lub podmienione: ") + name);
        if (!identities.emplace(version.filesystem, version.inode, version.generation).second)
            return reject(tr("Invalid or repeated copy source.", "Błędne lub powtórzone źródło kopiowania."));
        batch.sources.push_back({path, version});
    }
    for (size_t i = 0; i < batch.sources.size(); ++i) {
        for (size_t j = i + 1; j < batch.sources.size(); ++j) {
            const auto &a = batch.sources[i].path;
            const auto &b = batch.sources[j].path;
            if ((b.size() > a.size() && b.rfind(a + "/", 0) == 0) ||
                (a.size() > b.size() && a.rfind(b + "/", 0) == 0))
                return reject(tr("Cannot copy nested sources.", "Nie można kopiować zagnieżdżonych źródeł."));
        }
    }
    start_transfer_group(std::move(batch));
    // XdndFinished acknowledges admission only. poll_operation reports publication.
    return executor_.active();
}

void SzponterWindow::start_transfer_group(FileOperations::Request request) {
    const auto directory = request.directory;
    start_operation(std::move(request), [this, directory](auto result, auto, bool current) {
        if (result.review) return show_report(std::move(result));
        if (result.ok && result.detail.empty()) result.detail = result.skipped ? tr("Skipped", "Pominięto") : tr("Transfer complete: ", "Transfer zakończony: ") + result.published_name;
        finish_transfer(std::move(result), current && same_object(directory_, directory));
    });
}

void SzponterWindow::redirect_transfer() {
    auto &request = report_->pending;
    if (!request.can_redirect || executor_.active() || closing_) return;
    auto folder = report_->folder->text();
    auto reject = [this](const Message &message) {
        report_->summary = message;
        report_->folder->set_focus();
        update();
    };
    if (!valid_bookmark(folder)) return reject(tr("Enter an absolute folder path.", "Podaj ścieżkę bezwzględną katalogu."));
    folder = normalize_path(folder);
    file_version_t version{};
    if (protected_path(folder) || !directory_version(folder, version))
        return reject(tr("Choose an accessible folder outside Trash.", "Wybierz dostępny katalog poza koszem."));
    if (!request.pending_transfers.empty()) {
        bool any = false;
        for (const auto &row : request.pending_transfers) {
            if (!row.selected) continue;
            if (!row.redirectable) return reject(tr("Deselect items bound to their destination first.", "Najpierw odznacz elementy przypisane do celu."));
            any = true;
        }
        if (!any) return reject(tr("Select pending documents first.", "Najpierw wybierz oczekujące dokumenty."));
        if (access(folder.c_str(), W_OK | X_OK)) return reject(tr("Choose a writable destination folder.", "Wybierz katalog docelowy z prawem zapisu."));
        request.destination = folder;
        request.directory = version;
        request.redirected = true;
        return recover_operation(Operation::Resume);
    }
    if (same_object(version, request.directory)) return reject(report_->reviewing ? tr("Same folder. Use Recalculate.", "Ten sam katalog. Użyj Przelicz.") : tr("Same folder. Use Retry remaining.", "Ten sam katalog. Użyj Ponów pozostałe."));
    auto original = request.sources.empty() ? request.destination.substr(0, std::max<size_t>(1, request.destination.find_last_of('/')))
                                            : request.destination;
    if (folder == original) return reject(tr("Conflict: the destination folder was replaced.", "Konflikt: podmieniony katalog docelowy."));
    const auto prefix = folder == "/" ? folder : folder + "/";
    auto target = [&](const std::string &path) { return prefix + path.substr(path.find_last_of('/') + 1); };
    auto valid = [&](const std::string &source, const std::string &dst) {
        return dst.size() < 256 && !protected_path(dst) && folder != source && folder.rfind(source + "/", 0) != 0;
    };
    for (const auto &item : request.sources)
        if (!valid(item.path, target(item.path))) return reject(tr("Invalid destination for the selection.", "Błędny cel dla zaznaczenia."));
    if (request.sources.empty()) {
        auto dst = target(request.destination);
        if (!valid(request.source, dst)) return reject(tr("Invalid destination for this item.", "Błędny cel dla tego elementu."));
        request.destination = std::move(dst);
    } else request.destination = folder;
    if (request.operation == Operation::Duplicate) request.operation = Operation::Copy;
    request.directory = version;
    request.redirected = true;
    request.planned.clear();
    report_->retry->on_click();
}

void SzponterWindow::resume_transfer(FileOperations::Request request) {
    report_->done->on_click();
    // The locked account journal authenticates the transaction and revision.
    // A newer clipboard selection belongs to a different operation.
    start_transfer_group(std::move(request));
}

void SzponterWindow::finish_transfer(FileOperations::Result result, bool current) {
    if (result.conflict && !result.transfers.empty()) result.detail = tr("Conflict: ", "Konflikt: ") + result.detail;
    if (recursive_ && !request_) {
        if (result.published || !result.published_paths.empty()) restart_search(true);
        paste_status(result.detail);
    } else if (current) {
        refresh_operation(result.detail, result.selection.empty() ? result.published_name : std::string{});
        for (auto &entry : result.selection) pending_selection_.emplace(std::move(entry.path), entry.version);
    } else {
        if (request_ && result.published) request_->rescan = true;
        paste_status(result.detail);
    }
    if (result.positions) return export_transfer(std::move(result.positions));
    if (!result.ok && (result.remaining || result.error == ENOSPC || !result.report.empty() ||
        (!result.transfers.empty() && result.published))) show_report(std::move(result));
}

void SzponterWindow::choose_clipboard_document(Paste request, X11Backend::SelectionData data) {
    if (closing_ || request_ || request.navigation != navigation_ || !current_directory() ||
        !same_object(request.directory, directory_) || editing_name() || executor_.active() || manifest_ ||
        (manifest_picker_ && manifest_picker_->is_visible()) || !X11Backend::instance().selection_current(data.owner))
        return paste_status(tr("Clipboard or folder changed. Paste again.", "Schowek lub katalog zmienił się. Ponów wklejanie."));
    if (data.bytes.empty() || data.bytes.size() > X11Backend::clipboard_limit)
        return paste_status(tr("Empty or oversized clipboard document.", "Pusty lub zbyt duży dokument w schowku."));
    bool png = data.format == X11Backend::png_format;
    auto initial = (current_path_ == "/" ? "" : current_path_) + std::string(png ? "/Obraz.png" : "/Notatka.txt");
    pick_clipboard_target(std::make_shared<const X11Backend::SelectionData>(std::move(data)), initial);
}

void SzponterWindow::pick_clipboard_target(ClipboardSnapshot snapshot, std::string initial) {
    bool png = snapshot->format == X11Backend::png_format;
    Message title = png ? tr("PNG image", "Obraz PNG") : tr("UTF-8 text", "Tekst UTF-8");
    title += " · " + std::to_string(snapshot->bytes.size()) + tr(" B · Save from clipboard", " B · Zapisz ze schowka");
    manifest_picker_ = std::make_shared<LocalPicker>(title, true, initial, this);
    manifest_picker_->set_save_extension(png ? ".png" : ".txt");
    manifest_picker_->set_save_requirements({snapshot->bytes.size()});
    manifest_picker_->on_save().connect([this, snapshot](const FilePicker::SaveTarget &target) {
        save_clipboard_document(snapshot, target);
    });
    manifest_picker_->show();
}

void SzponterWindow::save_clipboard_document(ClipboardSnapshot snapshot, FilePicker::SaveTarget target) {
    if (closing_ || request_ || executor_.active() || manifest_) return;
    if (protected_path(target.path) || !target.parent.filesystem || (target.version && !target.version->filesystem))
        return dialog_->present(tr("Cannot safely save a document here.", "Nie można bezpiecznie zapisać dokumentu w tym miejscu."), target.path,
            tr("Save as…", "Zapisz jako…"), [this, snapshot, target] { pick_clipboard_target(snapshot, target.path.substr(target.path.rfind('/') + 1)); });
    FileOperations::Request job{Operation::ClipboardDocument, {}, target.path, {}, target.parent};
    if (target.version) job.target_version = *target.version;
    job.clipboard_owner = snapshot->owner;
    job.clipboard_png = snapshot->format == X11Backend::png_format;
    job.clipboard_bytes = std::shared_ptr<const std::string>(snapshot, &snapshot->bytes);
    cancel_open();
    start_operation(std::move(job), [this, snapshot, target](auto result, auto, bool current) {
        if (manifest_picker_ && !manifest_picker_->is_visible()) manifest_picker_.reset();
        if (result.skipped) return paste_status(tr("Document save skipped.", "Pominięto zapis dokumentu."));
        if (!result.published) {
            if (result.error == ECANCELED || result.error == EINVAL) return paste_status(result.detail);
            return dialog_->present(tr("Document not saved", "Dokument niezapisany"), result.detail + "\n" + target.path,
                tr("Retry", "Ponów"), [this, snapshot, target] { save_clipboard_document(snapshot, target); },
                tr("Save as…", "Zapisz jako…"), [this, snapshot, target] {
                    pick_clipboard_target(snapshot, target.path.substr(target.path.rfind('/') + 1));
                });
        }
        auto message = result.sync_failed ? tr("Document saved but sync failed: ", "Zapisano dokument, ale synchronizacja nie powiodła się: ") + result.detail :
                       !result.ok ? tr("Document saved with warning: ", "Zapisano dokument z ostrzeżeniem: ") + result.detail :
                                    tr("Saved: ", "Zapisano: ") + result.published_name;
        if (current && same_object(target.parent, directory_))
            refresh_operation(message, result.published_name, result.created);
        else paste_status(message);
    });
}

void SzponterWindow::paste_clipboard(const std::string &requested_name, bool document_only) {
    if (recursive_) return;
    if (protected_path(current_path_)) return paste_status(tr("Use Trash to move items here.", "Użyj kosza, aby przenieść tu elementy."));
    if (unavailable_ || waiting_ || executor_.active() || editing_name() || dialog_->is_visible() || chooser_->is_visible()) return;
    Paste request;
    if (!requested_name.empty()) request = conflict_;
    else {
        request.navigation = navigation_;
        if (!directory_version(current_path_, request.directory))
            return paste_status(tr("Cannot inspect destination: ", "Nie można sprawdzić celu: ") + error_text(errno));
        if (!same_object(directory_, request.directory)) return unavailable();
    }
    waiting_ = true;
    paste_btn_->set_enabled(false);
    paste_status(tr("Reading clipboard…", "Odczyt schowka…"));
    std::vector<std::string> formats;
    if (!document_only) formats = {search_cut, private_files, gnome_files, uri_list};
    if (requested_name.empty()) formats.insert(formats.end(), {X11Backend::png_format, "UTF8_STRING", "text/plain;charset=utf-8", "text/plain"});
    X11Backend::instance().paste_data(backend_handle(), formats,
        [this, request, requested_name](std::optional<X11Backend::SelectionData> data) {
            if (!waiting_) return;
            waiting_ = false;
            paste_btn_->set_enabled(true);
            if (!data) return paste_status(tr("Unsupported content or clipboard unavailable.", "Brak obsługiwanej zawartości lub schowek jest niedostępny."));
            if (data->format == X11Backend::png_format || data->format == "UTF8_STRING" ||
                data->format == "text/plain;charset=utf-8" || data->format == "text/plain")
                return choose_clipboard_document(request, std::move(*data));
            receive_paste(request, requested_name, *data);
        }, this);
}

void SzponterWindow::receive_paste(Paste request, const std::string &requested_name,
                                   const X11Backend::SelectionData &data) {
    if (request.navigation != navigation_ || editing_name() || dialog_->is_visible() || chooser_->is_visible())
        return paste_status(tr("Paste cancelled: the active folder or dialog changed.", "Wklejanie anulowane: zmiana katalogu lub okna dialogowego."));
    X11Backend::FileOffer group;
    std::vector<file_version_t> parents;
    unsigned long journal{};
    if (data.format == search_cut ? !decode_search_cut(data.bytes, group, parents, journal) :
        !X11Backend::decode_files(data.format, data.bytes, group))
        return paste_status(tr("Invalid, repeated or nested file clipboard sources.", "Błędne, powtórzone lub zagnieżdżone źródła w schowku."));
    if (request.owner && (group.files.size() != 1 || request.owner != data.owner ||
        request.transaction != group.transaction || request.path != group.files.front().path || request.cut != group.cut))
        return paste_status(tr("Paste cancelled: clipboard changed while choosing a name.", "Wklejanie anulowane: schowek zmienił się podczas wyboru nazwy."));
    file_version_t directory{};
    if (!directory_version(current_path_, directory) || !same_object(request.directory, directory))
        return paste_status(tr("Paste cancelled: destination folder was replaced.", "Wklejanie anulowane: katalog docelowy podmieniony."));
    for (auto &file : group.files) {
        if (group.cut && protected_path(file.path)) return paste_status(tr("Use Restore to move items out of Trash.", "Użyj Przywróć, aby przenieść elementy z kosza."));
        if (!group.transaction && szpont_lversion(file.path.c_str(), &file.version) &&
            (group.cut || group.files.size() == 1))
            return paste_status(tr("Cannot identify source: ", "Nie można rozpoznać źródła: ") + file.path);
    }
    struct stat incoming{}, existing{};
    const auto &first = group.files.front();
    const auto target = (current_path_ == "/" ? "" : current_path_) + first.path.substr(first.path.find_last_of('/'));
    const bool merge_move = group.cut && requested_name.empty() && first.version.filesystem == directory.filesystem &&
        first.path != target && !lstat(first.path.c_str(), &incoming) && S_ISDIR(incoming.st_mode) &&
        !lstat(target.c_str(), &existing) && S_ISDIR(existing.st_mode);
    if (merge_move && parents.empty() && group.files.size() == 1) {
        auto parent = first.path.substr(0, std::max<size_t>(1, first.path.rfind('/')));
        file_version_t version{};
        if (!directory_version(parent, version)) return paste_status(tr("Cannot identify move source folder.", "Nie można rozpoznać katalogu źródłowego."));
        parents.push_back(version);
    }
    const bool folder_review = !group.cut && requested_name.empty() && !lstat(first.path.c_str(), &incoming) && S_ISDIR(incoming.st_mode);
    if (group.files.size() > 1 || !parents.empty() || merge_move || folder_review) {
        FileOperations::Request batch{group.cut ? Operation::Move : Operation::Copy, {}, current_path_, {}, directory};
        batch.source_parents = parents;
        batch.snapshot_sources = !group.transaction && !group.cut;
        batch.trash_root = trash_root_;
        for (const auto &file : group.files) batch.sources.push_back({file.path, file.version});
        auto &backend = X11Backend::instance();
        if (group.cut ? !backend.begin_cut(backend_handle(), data.owner) : !backend.selection_current(data.owner))
            return paste_status(tr("Clipboard changed or another move is in progress.", "Schowek zmieniony lub trwa inne przenoszenie."));
        if (group.cut) {
            cut_owner_ = data.owner;
            cut_offer_ = std::move(group);
            cut_parents_ = std::move(parents);
        }
        return start_transfer_group(std::move(batch));
    }
    const auto &source = group.files.front();
    Paste offer{request.navigation, data.owner, group.transaction, directory, source.version, source.path, group.cut};
    file_version_t actual{};
    if (szpont_lversion(offer.path.c_str(), &actual) || !same_version(offer.source, actual) ||
        (request.owner && !same_version(request.source, actual)))
        return paste_status(tr("Conflict: the selected source changed or was replaced.", "Konflikt: wybrane źródło zmienione lub podmienione."));
    auto name = requested_name.empty() ? offer.path.substr(offer.path.find_last_of('/') + 1) : requested_name;
    std::string destination = current_path_ == "/" ? "/" + name : current_path_ + "/" + name;
    if (name.size() >= 128 || destination.size() >= 256)
        return paste_status(tr("Destination name or path is too long.", "Nazwa lub ścieżka docelowa jest za długa."));
    auto &backend = X11Backend::instance();
    if (offer.cut ? !backend.begin_cut(backend_handle(), offer.owner) : !backend.selection_current(offer.owner)) {
        return paste_status(tr("Clipboard changed or another move is in progress.", "Schowek zmieniony lub trwa inne przenoszenie."));
    }
    if (offer.cut) {
        cut_owner_ = offer.owner;
        cut_offer_ = std::move(group);
    }
    start_operation({offer.cut ? Operation::Move : Operation::Copy, offer.path, destination, offer.source, offer.directory},
        [this, offer, name, destination](auto result, auto, bool current) {
            if (result.merged || result.remaining || result.error == ENOSPC || !result.report.empty())
                return finish_transfer(std::move(result), current);
            struct stat existing{};
            if (current && !result.published && !result.cleanup_failed && result.error == EEXIST && !chooser_->is_visible() &&
                !lstat(destination.c_str(), &existing)) return show_conflict(offer, name);
            Message message;
            if (result.skipped) message = tr("Skipped: ", "Pominięto: ") + name;
            else if (result.ok) message = (offer.cut ? tr("Moved: ", "Przeniesiono: ") : tr("Copied: ", "Skopiowano: ")) + result.published_name;
            else if (result.sync_failed && result.source_retained) message = tr("Published; sync failed, source retained: ", "Opublikowano, błąd synchronizacji, zachowano źródło: ") + result.detail;
            else if (result.partial) message = tr("Destination published; source partially deleted: ", "Cel opublikowany, źródło częściowo usunięte: ") + result.detail;
            else if (result.source_retained) message = tr("Destination published and synced; source retained: ", "Cel opublikowany i zsynchronizowany, zachowano źródło: ") + result.detail;
            else if (result.published) message = tr("Destination published; durability uncertain: ", "Cel opublikowany, trwałość niepewna: ") + result.detail;
            else if (offer.cut) message = tr("Source retained; destination not published: ", "Zachowano źródło, cel nieopublikowany: ") + result.detail;
            else if (result.error == ECANCELED) message = result.detail;
            else if (result.conflict) message = tr("Conflict; destination not published: ", "Konflikt, cel nieopublikowany: ") + result.detail;
            else message = (offer.cut ? tr("Move failed: ", "Nie przeniesiono: ") : tr("Copy failed: ", "Nie skopiowano: ")) + result.detail;
            if (current) refresh_operation(message, result.published_name);
            else paste_status(message);
        });
}

void SzponterWindow::show_conflict(const Paste &offer, const std::string &name) {
    conflict_ = offer;
    schedule_scan();
    dialog_->present(tr("Name conflict", "Konflikt nazw"), tr("Choose a new name for ", "Wybierz nową nazwę dla ") + name, tr("Choose name", "Wybierz nazwę"), [this] {
        if (conflict_.navigation == navigation_) begin_name_edit(NameEdit::Paste);
    });
}

void SzponterWindow::prompt_delete_selected() {
    if (recursive_ || unavailable_) return;
    if (dialog_->is_visible() || executor_.active() || waiting_ || request_) return;
    if (protected_path(current_path_)) return paste_status(tr("Use Restore or Empty Trash.", "Użyj Przywróć lub Opróżnij kosz."));
    confirm_trash_selection(false);
}

void SzponterWindow::choose_directory() {
    if (request_ || closing_ || waiting_ || executor_.active() || editing_name() || recursive_ || manifest_ ||
        (manifest_picker_ && manifest_picker_->is_visible()) || protected_path(current_path_) || !current_directory()) return;
    manifest_picker_ = std::make_shared<LocalPicker>(tr("Compare with folder…", "Porównaj z katalogiem…"), false, current_path_, this);
    manifest_picker_->choose_directory().connect([this, base = current_path_, version = directory_]
                                                 (const std::string &path, file_version_t other) {
        if (closing_ || waiting_ || executor_.active() || report_->is_visible() || base != current_path_ ||
            !same_object(version, directory_)) return;
        if (protected_path(path)) return paste_status(tr("Cannot compare Trash.", "Nie można porównywać Kosza."));
        run_comparison({Operation::Compare, base, path, version, other});
    });
    manifest_picker_->show();
}

void SzponterWindow::run_comparison(FileOperations::Request request) {
    request.trash_root = trash_root_;
    bool copying = request.operation == Operation::Synchronize;
    FileOperations::Request scan{Operation::Compare, request.source, request.destination, request.version, request.directory};
    auto action = request.operation;
    start_operation(std::move(request), [this, copying, action, scan = std::move(scan)](auto result, auto, bool current) mutable {
        if (copying && result.comparison) {
            scan.comparison = std::move(result.comparison);
            return show_report(std::move(result), std::move(scan));
        }
        if (copying && current) refresh_operation(result.detail);
        if (action == Operation::DiscardComparison) return paste_status(result.detail);
        if (copying || (action == Operation::Recompare && !result.comparison)) {
            if (result.report.empty()) result.report.push_back(result.detail);
            return show_report(std::move(result), {Operation::Synchronize, {}, {}});
        }
        if (!copying && !result.comparison) {
            if (result.error == ECANCELED) return paste_status(result.detail);
            result.report.push_back(result.detail);
        }
        scan.comparison = std::move(result.comparison);
        show_report(std::move(result), std::move(scan));
    });
}

void SzponterWindow::scan_usage(bool selection) {
    if (request_ || closing_ || waiting_ || executor_.active() || editing_name() || recursive_ || manifest_ ||
        report_->is_visible() || dialog_->is_visible() || protected_path(current_path_) || !current_directory()) return;
    FileOperations::Request scan{Operation::Usage, current_path_, {}, {}, directory_};
    scan.trash_root = trash_root_;
    if (selection) {
        if (selected_.empty() || selected_.size() > FileOperations::DiskUsage::selection_limit)
            return paste_status(tr("Choose 1 to 4096 items.", "Wybierz od 1 do 4096 elementów."));
        for (auto &[path, version] : selected_) scan.sources.push_back({path, version});
    }
    start_operation(std::move(scan), [this, path = current_path_, parent = directory_](auto result, auto, bool current) {
        if (!current || closing_) return;
        if (!result.usage) return paste_status(result.detail);
        auto &usage = *result.usage;
        result.detail = usage.errors ? tr("Disk usage · partial results", "Zajętość · wyniki częściowe") : tr("Disk usage · ", "Zajętość · ") + file_size(usage.allocated);
        result.report.insert(result.report.begin(), {
            FileOperations::encode_path(path) + tr(" · on disk: ", " · na dysku: ") + file_size(usage.allocated) + tr(" · logical: ", " · logicznie: ") + file_size(usage.logical),
            tr("Errors: ", "Błędy: ") + std::to_string(usage.errors) + tr(" · skipped mounts: ", " · pominięte montowania: ") + std::to_string(usage.mounts) +
            tr(" · repeated names without blocks: ", " · powtórne nazwy bez bloków: ") + std::to_string(usage.aliases)});
        show_report(std::move(result), {Operation::Usage, path, {}, {}, parent});
    });
}

void SzponterWindow::usage_action(UsageAction action) {
    if (closing_ || request_ || waiting_ || executor_.active() || dialog_->is_visible()) return;
    auto &job = report_->pending;
    auto &usage = *job.usage;
    size_t row = report_->rows->selected();
    size_t line = row < report_->line_numbers.size() ? report_->line_numbers[row] : size_t(-1);
    size_t index = line - report_->usage_first;
    auto &entries = report_->usage_rows();
    if (action == UsageAction::Locate) {
        size_t bin = line - report_->trash_first;
        bool trash = bin < usage.trashes.size();
        if (!trash && index >= entries.size()) return;
        auto source = trash ? usage.trashes[bin] : entries[index].source;
        bool enter = trash || entries[index].folder;
        auto parent = trash ? job.directory : entries[index].parent;
        if (!trash && protected_path(source.path)) return paste_status(tr("Use the Trash row for this volume.", "Użyj wiersza Kosza dla tego woluminu."));
        report_->done->on_click();
        if (enter) {
            load_directory(source.path);
            request_->identity = source.version;
        } else {
            load_directory(DocumentManifest::folder(source.path), Route::Open, -1, source.path.substr(source.path.rfind('/') + 1));
            request_->identity = parent;
            request_->reveal = std::make_unique<FileItem>();
            request_->reveal->full_path = source.path;
            request_->reveal->version = source.version;
        }
        request_->opened = true;
        return;
    }
    std::vector<FileOperations::DiskUsage::Branch> files;
    for (auto &entry : entries) if (entry.marked) files.push_back(entry);
    if (files.empty() && index < entries.size()) files.push_back(entries[index]);
    if (files.empty()) return;
    FileOperations::Source root{job.source, job.directory};
    auto message = files.size() == 1 ? Message(FileOperations::encode_path(files.front().source.path)) :
                   tr("Selected items: ", "Zaznaczone elementy: ") + std::to_string(files.size());
    if (usage.errors) message += tr(" · partial scan", " · skan częściowy");
    report_->done->on_click();
    if (action == UsageAction::Move) {
        manifest_picker_ = std::make_shared<LocalPicker>(tr("Move to folder…", "Przenieś do katalogu…"), false, root.path, this);
        manifest_picker_->choose_directory().connect([this, files = std::move(files), root, nav = navigation_]
                                                     (const std::string &path, file_version_t version) {
            if (path.empty() || protected_path(path)) return paste_status(tr("Choose a folder outside Trash.", "Wybierz katalog poza Koszem."));
            check_usage_files(files, root, nav, {path, version});
        });
        return manifest_picker_->show();
    }
    dialog_->present(tr("Move to Trash?", "Przenieść do Kosza?"), message + tr("\nSpace will only be freed after removal from Trash.", "\nMiejsce zwolni się dopiero po usunięciu z Kosza."), tr("Move", "Przenieś"),
        [this, files = std::move(files), root, nav = navigation_]() mutable {
            check_usage_files(std::move(files), root, nav);
        });
}

void SzponterWindow::check_usage_files(std::vector<FileOperations::DiskUsage::Branch> files, FileOperations::Source root,
                                       unsigned long nav, FileOperations::Source destination) {
    if (closing_ || waiting_ || executor_.active() || report_->is_visible()) return;
    if (request_ || nav != navigation_ || current_path_ != root.path || !same_object(directory_, root.version) ||
        !current_directory()) return paste_status(tr("Folder changed. Scan again.", "Katalog zmienił się. Ponów analizę."));
    const bool moving = !destination.path.empty();
    FileOperations::Request batch{Operation::Trash, root.path, trash_root_, {}, directory_};
    if (moving) {
        batch = {Operation::Move, {}, destination.path, {}, destination.version};
        batch.trash_root = trash_root_;
    }
    // Restart validation after each approval. No item reaches either journal
    // until the entire selection has passed in one uninterrupted pass.
    for (auto &entry : files) {
        auto &source = entry.source;
        file_version_t now{};
        if (protected_path(source.path) || !directory_matches(DocumentManifest::folder(source.path), entry.parent) ||
            szpont_lversion(source.path.c_str(), &now) || now.filesystem != root.version.filesystem)
            return paste_status(tr("Location unavailable. Scan again: ", "Niedostępna lokalizacja. Ponów analizę: ") + FileOperations::encode_path(source.path));
        if (!same_version(now, source.version)) {
            struct stat st{};
            if (entry.folder || lstat(source.path.c_str(), &st) || !S_ISREG(st.st_mode) || st.st_ino != now.inode)
                return paste_status(tr("Item changed. Scan again: ", "Element zmienił się. Ponów analizę: ") + FileOperations::encode_path(source.path));
            auto message = FileOperations::encode_path(source.path) + "\n" + file_size(entry.logical) + " → " +
                           file_size(st.st_size) + (moving ? tr(" · move new version?", " · przenieść nową wersję?") : tr(" · trash new version?", " · do Kosza z nową wersją?"));
            source.version = now;
            entry.logical = st.st_size;
            return dialog_->present(tr("File changed after scan", "Plik zmienił się po analizie"), message, tr("Approve version", "Zatwierdź wersję"),
                [this, files = std::move(files), root, nav, destination]() mutable {
                    check_usage_files(std::move(files), root, nav, destination);
                });
        }
        if (moving) {
            batch.sources.push_back(source);
            batch.source_parents.push_back(entry.parent);
        } else batch.items.push_back({source, {}, {}, {}, entry.parent});
    }
    if (moving) start_transfer_group(std::move(batch));
    else run_trash_action(std::move(batch));
}

void SzponterWindow::prepare_purge() {
    if (!in_trash() || unavailable_ || request_ || closing_ || executor_.active() || waiting_ || dialog_->is_visible() ||
        selected_.empty()) return;
    auto root = trash_for(current_path_);
    FileOperations::Request preview{Operation::PreparePurge, {}, root, {}, directory_};
    for (auto index : visible_) {
        const auto &entry = files_[index];
        auto it = selected_.find(entry.full_path);
        if (it != selected_.end()) preview.items.push_back({{entry.full_path, it->second}, entry.restore});
    }
    if (preview.items.size() != selected_.size()) return refresh_operation(tr("Selection changed.", "Zaznaczenie zmieniło się."));
    auto count = preview.items.size();
    start_operation(std::move(preview), [this, root, count, nav = navigation_, dir = directory_](auto result, auto plan, bool current) {
        if (!current || closing_ || dialog_->is_visible()) return;
        if (!result.ok || !plan) return paste_status(result.detail);
        auto message = FileOperations::encode_path(root) + tr(" · selected: ", " · zaznaczono: ") + std::to_string(count) +
                       tr("\nIncluding contents: ", "\nŁącznie z zawartością: ") + std::to_string(result.removal_objects) +
                       tr(" · estimate: ", " · szacunek: ") + file_size(result.reclaimable_bytes) + tr(". Cannot be undone.", ". Nie można cofnąć.");
        dialog_->present(tr("Permanently delete from Trash?", "Usunąć trwale z Kosza?"), message, tr("Delete permanently", "Usuń trwale"), [this, root, nav, dir, plan] {
            if (nav != navigation_ || request_ || !same_version(directory_, dir) || trash_for(current_path_) != root)
                return paste_status(tr("Trash changed. Select again.", "Kosz zmienił się. Ponów wybór."));
            run_trash_action({Operation::Purge, {}, root, {}, dir, plan});
        });
    });
}

void SzponterWindow::find_duplicates(bool selection) {
    if (request_ || closing_ || waiting_ || executor_.active() || editing_name() || recursive_ ||
        report_->is_visible() || dialog_->is_visible() || protected_path(current_path_) || !current_directory()) return;
    FileOperations::Request scan{Operation::FindDuplicates, {}, {}};
    scan.trash_root = trash_root_;
    if (selection) {
        if (selected_.size() > FileOperations::DuplicateSearch::index_limit)
            return paste_status(tr("Too many selections. Select fewer folders.", "Zbyt wiele zaznaczeń. Wybierz mniej katalogów."));
        for (auto index : visible_) {
            const auto &item = files_[index];
            auto it = selected_.find(item.full_path);
            if (it == selected_.end() || item.is_symlink || (!S_ISREG(item.mode) && !S_ISDIR(item.mode)) ||
                protected_path(item.full_path)) continue;
            scan.sources.push_back({it->first, it->second});
        }
        if (scan.sources.empty()) return paste_status(tr("Select folders or regular files.", "Zaznacz katalogi lub zwykłe pliki."));
    } else scan.sources.push_back({current_path_, directory_});
    start_operation(std::move(scan), [this](auto result, auto, bool current) {
        if (!current || closing_) return;
        if (result.duplicates.empty()) return paste_status(result.detail);
        show_report(std::move(result));
    });
}

void SzponterWindow::confirm_duplicates() {
    if (closing_ || request_ || waiting_ || executor_.active() || !report_->is_visible() || dialog_->is_visible()) return;
    FileOperations::Request batch{Operation::Trash, {}, trash_root_, {}, directory_};
    size_t chosen = 0;
    for (size_t g = 0; g < report_->groups.size(); ++g) {
        const auto &group = report_->groups[g];
        auto keepers = std::make_shared<std::vector<FileOperations::Source>>();
        for (const auto &doc : group) if (doc.keep) keepers->push_back(doc.file);
        if (keepers->empty() || keepers->size() == group.size()) continue;
        ++chosen;
        for (const auto &doc : group) if (!doc.keep)
            batch.items.push_back({doc.file, {}, {}, {}, doc.parent, keepers});
    }
    if (batch.items.empty()) return;
    auto message = tr("Move to Trash: ", "Do Kosza: ") + std::to_string(batch.items.size()) + tr(" · groups: ", " · grupy: ") + std::to_string(chosen) +
                   tr("\nAfter emptying Trash: ~", "\nPo opróżnieniu Kosza: ~") + file_size(report_->reclaimable);
    report_->confirming_duplicates = true;
    report_->set_visible(false);
    set_focus_scope(nullptr);
    dialog_->present(tr("Organize duplicates", "Porządkowanie duplikatów"), message, tr("Move", "Przenieś"), [this, nav = navigation_, batch = std::move(batch)]() mutable {
        if (request_ || nav != navigation_ || !current_directory()) return paste_status(tr("Folder changed. Search again.", "Katalog zmienił się. Ponów wyszukiwanie."));
        report_->confirming_duplicates = false;
        report_->deferred_groups = std::move(report_->groups);
        report_->duplicate_recovery = 0;
        report_->done->on_click();
        run_trash_action(std::move(batch));
        if (!executor_.active() && !report_->deferred_groups.empty()) {
            FileOperations::Result retry;
            retry.detail = tr("Cannot start moving to Trash", "Nie udało się rozpocząć przenoszenia do Kosza");
            retry.duplicates = std::move(report_->deferred_groups);
            show_report(std::move(retry));
        }
    });
}

void SzponterWindow::confirm_trash_selection(bool restore, bool choose_base) {
    if (recursive_) return;
    if (selected_.empty()) return paste_status(tr("Select files or folders first.", "Najpierw wybierz pliki lub katalogi."));
    if (editing_name()) end_name_edit();
    FileOperations::Request batch{restore ? Operation::Restore : Operation::Trash, {},
                                  restore ? trash_for(current_path_) : trash_root_, {}, directory_};
    for (auto index : visible_) {
        const auto &item = files_[index];
        auto selected = selected_.find(item.full_path);
        if (selected != selected_.end()) batch.items.push_back({{item.full_path, selected->second}, item.restore});
    }
    if (batch.items.size() != selected_.size()) return refresh_operation(tr("Selection changed. Please select again.", "Zaznaczenie zmienione. Wybierz ponownie."));
    if (choose_base) {
        auto prefix = FileOperations::restore_prefix(batch.items);
        if (prefix.empty()) return paste_status(tr("Missing or invalid Trash metadata.", "Brak lub błędne metadane Kosza."));
        auto choose = [this, batch = std::move(batch), nav = navigation_]() mutable {
            manifest_picker_ = std::make_shared<LocalPicker>(tr("Restore under…", "Przywróć w…"), false, home_dir_, this);
            manifest_picker_->choose_directory().connect([this, batch = std::move(batch), nav](const std::string &path, file_version_t version) mutable {
                if (closing_ || request_ || nav != navigation_ || executor_.active() || !in_trash()) return;
                if (path.empty() || protected_path(path)) return paste_status(tr("Choose a folder outside Trash.", "Wybierz katalog poza Koszem."));
                batch.restore_base = {path, version};
                batch.preview_restore = true;
                start_operation(std::move(batch), [this](auto result, auto, bool current) {
                    if (!current || closing_) return;
                    if (!result.review) return paste_status(result.detail);
                    auto request = std::move(*result.review);
                    result.review.reset();
                    show_report(std::move(result), std::move(request));
                });
            });
            manifest_picker_->show();
        };
        if (prefix == "/") return dialog_->present(tr("Use / as the common base?", "Użyć / jako wspólnej bazy?"),
            tr("Keep all top-level folders under the new destination, or cancel and select one project.",
               "Zachowaj katalogi najwyższego poziomu w nowym miejscu albo anuluj i wybierz jeden projekt."),
            tr("Keep full paths", "Zachowaj pełne ścieżki"), std::move(choose));
        return choose();
    }
    auto count = std::to_string(batch.items.size());
    auto message = message_text(restore
        ? tr("Restore %1 selected items to original locations?\nMissing folders will be created.",
             "Przywrócić zaznaczone elementy (%1) do pierwotnych lokalizacji?\nBrakujące katalogi zostaną utworzone.")
        : tr("Move %1 selected items to Trash?", "Przenieść zaznaczone elementy (%1) do kosza?"), count);
    if (batch.items.size() == 1) {
        auto &item = batch.items.front();
        message = restore ? tr("Restore to the original location?\n", "Przywrócić do pierwotnej lokalizacji?\n") + item.target.original
                          : tr("Move to Trash?\n", "Przenieść do kosza?\n") + item.source.path;
    }
    dialog_->present(restore ? tr("Restore selection?", "Przywrócić zaznaczone?") : tr("Move to Trash?", "Przenieść do kosza?"), message, restore ? tr("Restore", "Przywróć") : tr("Move", "Przenieś"),
        [this, navigation = navigation_, batch = std::move(batch)]() mutable {
            if (navigation != navigation_ || request_) return paste_status(tr("Folder changed. Operation cancelled.", "Katalog zmieniony. Anulowano."));
            run_trash_action(std::move(batch));
        });
}

void SzponterWindow::prompt_trash_action(bool empty) {
    if (!in_trash() || unavailable_ || dialog_->is_visible() || executor_.active() || waiting_ || request_) return;
    if (!empty) return confirm_trash_selection(true);
    if (files_.empty()) return paste_status(tr("Trash is empty.", "Kosz jest pusty."));
    Selection target{{}, navigation_, {}, directory_};
    auto root = trash_for(current_path_);
    start_operation({Operation::PrepareEmpty, {}, root, {}, target.directory},
        [this, target, root](auto result, auto plan, bool current) {
            if (!result.ok) {
                if (current && result.conflict) schedule_scan();
                return paste_status(tr("Cannot empty Trash: ", "Nie można opróżnić kosza: ") + result.detail);
            }
            if (!current || chooser_->is_visible() || dialog_->is_visible()) return;
            auto message = message_text(tr("Permanently delete all %1 items from %2, including hidden files?",
                                           "Trwale usunąć wszystkie elementy (%1) z %2, w tym ukryte pliki?"),
                                        result.detail, root);
            dialog_->present(tr("Empty Trash?", "Opróżnić kosz?"), message, tr("Empty", "Opróżnij"), [this, target, plan, root] {
                if (target.navigation != navigation_ || request_) return paste_status(tr("Trash view changed. Operation cancelled.", "Widok kosza zmieniony. Anulowano."));
                run_trash_action({Operation::Empty, {}, root, {}, target.directory, plan});
            });
        });
}

void SzponterWindow::show_report(FileOperations::Result result, FileOperations::Request retry) {
    open_report_.reset();
    report_->toggle_open = {};
    report_->recheck_positions = {};
    report_->undo_confirmed->set_text(tr("Undo confirmed", "Cofnij potwierdzone"));
    terminal_plan_.reset();
    bool recovery = result.recovery.id != 0;
    if (result.usage) {
        auto &u = *result.usage;
        Message space = u.known ? tr("Available: ", "Dostępne: ") + file_size(u.available) + " / " + file_size(u.total) : tr("Free space unknown", "Wolne miejsce nieznane");
        if (u.known && u.measured_before) {
            bool gain = u.available >= u.before;
            space += tr(" · change: ", " · zmiana: ") + (gain ? "+" : "−") +
                     std::to_string(gain ? u.available - u.before : u.before - u.available) + " B";
        }
        result.report.insert(result.report.begin(), space);
        if (!recovery) retry.usage = std::move(result.usage);
    }
    report_->recheck = recovery && !result.ok && (!result.trash_recovery || !result.recovery.revision);
    if (recovery) {
        retry.operation = result.trash_recovery ? Operation::ResumeTrash : result.rename_recovery ? Operation::ResumeRename : Operation::Resume;
        retry.history_entry = result.recovery;
        retry.pending_transfers = std::move(result.pending_transfers);
    }
    bool transfer = bool(result.remaining);
    report_->reviewing = bool(result.review);
    if (result.review) retry = std::move(*result.review);
    if (transfer) retry = std::move(*result.remaining);
    if (!report_->reviewing && (transfer || result.error == ENOSPC || result.capacity.state != FileOperations::SpaceState::None)) {
        const auto &c = result.capacity;
        std::vector<Message> lines;
        auto space = space_text(c.state, c.blocks_known, c.required, c.available);
        if (!space.empty()) lines.push_back(tr("At planning time: ", "Podczas planowania: ") + space);
        if (c.blocks_known) lines.push_back(tr("Blocks (", "Bloki (") + std::to_string(c.unit) + tr(" B) estimated: ", " B) oszacowano: ") +
            std::to_string(c.blocks) + tr(", available: ", ", dostępne: ") + std::to_string(c.free_blocks));
        if (c.nodes_known) lines.push_back(Message(c.node_shortage ? tr("Insufficient inodes. ", "Za mało i-węzłów. ") : "") +
            tr("Inodes needed: ", "Potrzebne i-węzły: ") + std::to_string(c.nodes) + tr(", available: ", ", dostępne: ") + std::to_string(c.free_nodes));
        else if (c.blocks_known) lines.push_back(tr("Inodes needed: ", "Potrzebne i-węzły: ") + std::to_string(c.nodes) + tr(", available: unknown", ", dostępne: nieznane"));
        if (transfer) lines.push_back(message_text(result.error == ENOSPC
            ? tr("Free space, then retry only unfinished items (%1): %2", "Zwolnij miejsce i ponów tylko niedokończone elementy (%1): %2")
            : tr("Retry only unfinished items (%1): %2", "Ponów tylko niedokończone elementy (%1): %2"),
            std::to_string(retry.resume.size()), retry.destination));
        if (transfer && retry.can_redirect) lines.push_back(tr("Or enter another destination folder below. Conflicts will be checked again.", "Możesz też podać inny katalog poniżej. Konflikty zostaną sprawdzone ponownie."));
        else if (transfer) lines.push_back(tr("Open Undo history to review publication and recovery options.", "Otwórz historię cofania, aby sprawdzić publikację i odzyskiwanie."));
        if (result.published && result.sync_failed)
            lines.push_back(tr("Published, but durability could not be confirmed. Check the destination before retrying.", "Opublikowano, ale nie potwierdzono trwałości. Sprawdź cel przed ponowieniem."));
        if (result.source_retained && result.transfers.empty()) lines.push_back(tr("Source retained.", "Zachowano źródło."));
        if (result.error == ENOSPC) {
            lines.push_back(result.detail);
            result.detail = c.state == FileOperations::SpaceState::Shortage ? tr("Insufficient space before copying", "Za mało miejsca przed kopiowaniem") : tr("Out of space", "Brak miejsca");
        }
        result.report.insert(result.report.begin(), lines.begin(), lines.end());
    }
    for (const auto &item : result.transfers) {
        using FileOperations::TransferState;
        if (item.state == TransferState::Unprocessed) result.report.push_back(tr("Not processed: ", "Nie przetworzono: ") + item.source.path);
        if (item.state == TransferState::PartialMerge && item.pending)
            result.report.push_back(tr("Only unfinished branches will be retried: ", "Ponowione zostaną tylko niedokończone gałęzie: ") + item.destination);
        if (item.state != TransferState::Published && item.state != TransferState::PartialMerge) continue;
        if (item.source_retained) result.report.push_back(tr("Source retained; no automatic removal: ", "Zachowano źródło, bez automatycznego usuwania: ") + item.source.path);
        if (item.sync_failed) result.report.push_back(tr("Sync unconfirmed; publication will not be repeated: ", "Synchronizacja niepotwierdzona, publikacja nie zostanie powtórzona: ") + item.destination);
    }
    if (chooser_->is_visible()) cancel_open();
    report_->summary = std::move(result.detail);
    report_->groups = std::move(result.duplicates);
    report_->lines = std::move(result.report);
    report_->pending = std::move(retry);
    bool undo = report_->pending.operation == Operation::Undo;
    bool history = report_->pending.operation == Operation::History;
    bool preview = report_->pending.operation == Operation::PreviewRename;
    bool tree = report_->pending.operation == Operation::DirectoryTree;
    bool project = report_->pending.operation == Operation::PreviewProject;
    report_->done->set_text(preview || tree || project ? tr("Edit", "Edytuj") : tr("Close", "Zamknij"));
    Message resume = !result.ok ? tr("Recheck", "Sprawdź ponownie") : result.recovery_review ? tr("Review conflicts", "Przejrzyj konflikty") : tr("Resume", "Wznów");
    if (result.rename_recovery) resume = result.ok ? tr("Finish", "Dokończ") : tr("Recheck", "Sprawdź ponownie");
    if (result.trash_recovery && !report_->recheck) resume = tr("Retry pending", "Ponów oczekujące");
    report_->retry->set_text(recovery ? resume : history ? tr("Undo selected", "Cofnij zaznaczone") : preview ? tr("Rename", "Zmień nazwy") : transfer || undo ? tr("Retry remaining", "Ponów pozostałe") : tr("Retry failed", "Ponów nieudane"));
    report_->retry->set_visible(recovery || history || transfer || undo || !report_->pending.items.empty() || (preview && !report_->pending.rename_targets.empty()));
    if (report_->pending.operation == Operation::Restore && !report_->pending.restore_base.path.empty())
        report_->retry->set_text(tr("Restore here", "Przywróć tutaj"));
    if (tree) {
        report_->retry->set_text(result.ok ? tr("Create and open", "Utwórz i otwórz") : tr("Resume", "Wznów"));
        report_->retry->set_visible(!report_->pending.levels.empty());
    }
    if (project) {
        report_->retry->set_text(tr("Create project", "Utwórz projekt"));
        report_->retry->set_visible(result.ok);
    }
    if (report_->pending.operation == Operation::SaveTemplate) {
        report_->done->set_text(tr("Edit", "Edytuj"));
        report_->retry->set_text(tr("Save template", "Zapisz szablon"));
        report_->retry->set_visible(result.ok && bool(report_->pending.template_plan));
    }
    report_->discard->set_text(result.trash_recovery ? tr("Stop pending", "Zatrzymaj oczekujące") : recovery ? tr("Discard record", "Odrzuć wpis") : tr("Forget undo", "Usuń z historii"));
    report_->discard->set_visible((recovery && !result.rename_recovery && (!result.trash_recovery || !report_->recheck)) || undo || history);
    report_->folder->set_text("");
    report_->folder->set_visible(transfer && report_->pending.can_redirect);
    report_->redirect->set_text(result.rename_recovery ? tr("Restore names", "Przywróć nazwy") : recovery ? tr("Undo confirmed", "Cofnij potwierdzone") : tr("Change destination", "Zmień cel"));
    report_->redirect->set_visible((recovery && !result.trash_recovery && result.ok && result.recovery.count) || (transfer && report_->pending.can_redirect));
    bool mapping = report_->pending.operation == Operation::PreviewLinks;
    report_->folder->set_placeholder(mapping ? tr("Old folder path, e.g. /home/me/Documents", "Stara ścieżka, np. /home/me/Documents") : tr("New destination folder (absolute path)", "Nowy katalog docelowy (ścieżka bezwzględna)"));
    if (mapping) {
        report_->folder->set_visible(true);
        report_->redirect->set_text(tr("New folder…", "Nowy katalog…"));
        report_->redirect->set_visible(true);
    }
    if (report_->pending.operation == Operation::RepairLinks) {
        report_->retry->set_text(tr("Repair proposed", "Napraw proponowane"));
        report_->retry->set_visible(!report_->pending.repairs.empty());
        report_->done->set_text(tr("Cancel", "Anuluj"));
    }
    if (result.project_recovery) {
        report_->redirect->set_text(tr("Roll back project", "Wycofaj projekt"));
        report_->redirect->set_visible(true);
    }
    bool comparing = bool(report_->pending.comparison);
    report_->page = 0;
    report_->earlier->set_visible(false);
    report_->later->set_visible(false);
    report_->direction->set_visible(comparing);
    const Message directions[] = {"A → B", "B → A", tr("Skip", "Pomiń")};
    const Message choices[] = {tr("K: Keep folder", "K: Zachowaj katalog"), tr("J: One per folder", "J: Po jednej z katalogu"), tr("P: Skip group", "P: Pomiń grupę")};
    for (unsigned i = 0; i < 3; ++i) {
        report_->decision[i]->set_text(report_->groups.empty() ? directions[i] : choices[i]);
        report_->decision[i]->set_visible(comparing || !report_->groups.empty());
    }
    report_->rescan->set_visible(comparing);
    report_->recalculate->set_visible(comparing);
    report_->recalculate->set_text(tr("Recalculate", "Przelicz"));
    report_->undo_confirmed->set_visible(false);
    report_->session_retry->set_visible(!result.session_pending.empty());
    report_->sync_selected->set_visible(false);
    report_->clean_selected->set_visible(false);
    report_->keep_selected->set_visible(false);
    if (!report_->pending.pending_transfers.empty()) {
        auto &job = report_->pending;
        report_->recheck = false;
        bool split = false;
        std::vector<Message> choices{tr("Double-click or press Enter to toggle. Recheck after fixing permissions.", "Dwuklik lub Enter zmienia zaznaczenie. Po naprawie uprawnień sprawdź ponownie.")};
        for (const auto &row : job.pending_transfers) {
            if (!row.blocked && row.sync) report_->sync_selected->set_visible(true);
            if (!row.blocked && row.clean) report_->clean_selected->set_visible(true);
            if (!row.blocked && row.conflict) report_->keep_selected->set_visible(true);
            choices.push_back(std::string(row.selected ? "[x] " : "[ ] ") + FileOperations::encode_path(row.source.path) +
                " → " + FileOperations::encode_path(row.target) + (row.issue.empty() ? "" : " · " + row.issue) +
                (row.blocked ? tr(" · blocked", " · zablokowano") : row.split_merge ? tr(" · redirect pending branches", " · przekieruj oczekujące gałęzie") : row.redirectable ? "" : tr(" · current folder only", " · tylko bieżący katalog")));
            split |= row.split_merge;
            job.can_redirect |= row.redirectable;
        }
        if (split) choices.push_back(tr("Select one merge and enter a folder to review missing branches. Verified temporary data will be restaged.", "Wybierz jedno scalanie i podaj katalog, aby przejrzeć brakujące gałęzie. Sprawdzone dane tymczasowe zostaną przygotowane ponownie."));
        report_->lines.insert(report_->lines.begin(), choices.begin(), choices.end());
        report_->retry->set_text(tr("Resume selected", "Wznów wybrane"));
        report_->recalculate->set_text(tr("Recheck", "Sprawdź ponownie"));
        report_->recalculate->set_enabled(true);
        report_->recalculate->set_visible(true);
        report_->undo_confirmed->set_visible(result.ok && result.recovery.count);
        report_->folder->set_visible(job.can_redirect);
        report_->redirect->set_text(split ? tr("Review destination", "Sprawdź cel") : tr("Resume here", "Wznów tutaj"));
        report_->redirect->set_visible(job.can_redirect);
    }
    if (report_->reviewing) {
        report_->done->set_text(tr("Cancel", "Anuluj"));
        report_->retry->set_text(!result.ok ? tr("Recalculate", "Przelicz") : result.deferred ? tr("Confirm subset", "Potwierdź część") : tr("Confirm transfer", "Potwierdź transfer"));
        report_->recalculate->set_enabled(true);
        report_->retry->set_visible(true);
        report_->recalculate->set_visible(result.ok);
        if (result.position_conflict && report_->pending.manifest) {
            report_->recalculate->set_text(tr("Recheck", "Sprawdź ponownie"));
            report_->recalculate->set_visible(true);
            report_->recheck_positions = [this] {
                const auto &request = report_->pending;
                const auto &m = *request.manifest;
                auto next = std::make_shared<Search>();
                next->generation = navigation_;
                next->source = DocumentManifest::File{m.list.path, m.list.version, m.list_parent};
                next->trash = trash_root_;
                next->transfer = std::make_shared<FileOperations::ManifestTransfer>(m);
                next->move_manifest = request.operation == Operation::Move;
                next->reviewing_positions = true;
                report_->done->on_click();
                start_manifest(next);
            };
        }
        auto branches = !report_->pending.branch_rows.empty();
        report_->discard->set_text(branches ? tr("Toggle row", "Przełącz wiersz") : tr("Toggle root", "Przełącz korzeń"));
        report_->discard->set_visible(branches || !report_->pending.held.empty());
        report_->folder->set_visible(report_->pending.can_redirect);
        report_->redirect->set_visible(report_->pending.can_redirect);
    }
    if (report_->pending.history_entry.positions || (history && std::any_of(undo_history_.begin(), undo_history_.end(),
        [](const auto &entry) { return bool(entry.positions); }))) {
        report_->redirect->set_text(tr("Save .positions0…", "Zapisz .positions0…"));
        report_->redirect->set_visible(true);
    }
    if (report_->pending.operation == Operation::FindLinks) {
        report_->retry->set_text(tr("Open location", "Otwórz lokalizację"));
        report_->retry->set_visible(true);
        report_->discard->set_text(tr("Separate…", "Rozdziel…"));
        report_->discard->set_visible(report_->pending.sources.size() > 1);
    }
    if (report_->pending.operation == Operation::Synchronize) {
        report_->retry->set_visible(true);
        report_->retry->set_text(tr("Open history", "Otwórz historię"));
    }
    if (report_->pending.operation == Operation::Compare) {
        report_->retry->set_visible(true);
        report_->retry->set_text(comparing ? tr("Toggle selection", "Zaznacz / odznacz") : tr("Compare again", "Porównaj ponownie"));
        if (comparing) {
            report_->discard->set_visible(true);
            report_->preview_comparison();
            report_->request_balance();
        }
    }
    if (!report_->groups.empty()) {
        report_->duplicate_log = std::move(report_->lines);
        report_->preview_duplicates();
        report_->done->set_text(tr("Close", "Zamknij"));
        report_->retry->set_text(tr("Keep / unmark", "Zachowaj / odznacz"));
        report_->retry->set_visible(true);
        report_->discard->set_visible(true);
    }
    if (report_->pending.usage) {
        const auto &usage = *report_->pending.usage;
        auto &lines = report_->lines;
        report_->trash_first = lines.size();
        for (auto &trash : usage.trashes)
            lines.push_back(tr("Trash · ", "Kosz · ") + FileOperations::encode_path(trash.path) + tr(" · open to permanently delete selected items", " · otwórz, aby usunąć wybrane trwale"));
        report_->usage_files = report_->usage_logical = false;
        if (report_->pending.operation == Operation::Usage) lines.emplace_back();
        report_->usage_first = lines.size();
        report_->retry->set_text(tr("Open location", "Otwórz lokalizację"));
        report_->retry->set_visible(!usage.trashes.empty());
        report_->discard->set_text(tr("Move to Trash…", "Do Kosza…"));
        report_->discard->set_visible(false);
        report_->preview_usage();
    }
    report_->arrange({0, 0, width(), height()});
    if (report_->reviewing) {
        auto &numbers = report_->line_numbers;
        auto count = report_->pending.branch_rows.size();
        auto first = report_->lines.size() - (count ? count : report_->pending.sources.size()) + report_->pending.review_focus;
        report_->rows->set_selected(int(std::lower_bound(numbers.begin(), numbers.end(), first) - numbers.begin()));
    }
    if (history || !report_->groups.empty() || report_->pending.operation == Operation::FindLinks) report_->rows->set_selected(0);
    report_->set_visible(true);
    set_focus_scope(report_.get());
    report_->rows->set_focus();
    update();
}

void SzponterWindow::load_history(bool present) {
    if (executor_.active() || waiting_ || closing_ || report_->is_visible()) return;
    start_operation({Operation::History, {}, {}}, [this, present](auto result, auto, bool) {
        if (!result.session_pending.empty()) result.report.insert(result.report.begin(), result.session_pending);
        if (result.comparison) {
            auto &roots = result.comparison->roots;
            FileOperations::Request view{Operation::Compare, roots[0].path, roots[1].path, roots[0].version, roots[1].version};
            view.comparison = std::move(result.comparison);
            return show_report(std::move(result), std::move(view));
        }
        if (result.recovery.id) return show_report(std::move(result));
        if (!result.session_pending.empty()) {
            if (result.ok) result.detail = tr("Pending publications", "Oczekujące publikacje");
            return show_report(std::move(result));
        }
        if (!result.ok) return paste_status(result.detail);
        if (!present) return;
        if (undo_history_.empty()) return paste_status(tr("Nothing to undo.", "Nie ma czego cofnąć."));
        result.detail = tr("Undo history · newest first", "Historia cofania · od najnowszych");
        report_->history_times.clear();
        for (auto it = undo_history_.rbegin(); it != undo_history_.rend(); ++it) {
            report_->history_times.push_back(it->recorded);
            result.report.push_back(std::to_string(it->count) + tr(" remaining · ", " pozostało · ") + it->label);
        }
        show_report(std::move(result), {Operation::History, {}, {}});
    });
}

void SzponterWindow::recover_operation(Operation action) {
    if (executor_.active() || waiting_ || closing_ || !report_->is_visible()) return;
    FileOperations::Request request{action, {}, {}};
    request.history_entry = report_->pending.history_entry;
    bool changed = false;
    if (action == Operation::Resume && !report_->pending.pending_transfers.empty()) {
        request = report_->pending;
        bool any = false;
        using Action = FileOperations::RecoveryAction;
        for (auto &row : request.pending_transfers) if (row.selected) {
            if ((request.recovery_action == Action::Sync && !row.sync) ||
                (request.recovery_action == Action::Clean && !row.clean) ||
                (request.recovery_action == Action::KeepBoth && !row.conflict)) {
                row.selected = false;
                continue;
            }
            any = true;
            changed |= row.changed;
        }
        if (!any) {
            report_->summary = tr("Select documents or recheck availability", "Wybierz dokumenty lub sprawdź dostępność");
            return update();
        }
    }
    report_->done->on_click();
    auto run = [this, request]() mutable {
        if (executor_.active() || waiting_ || closing_) return;
        if (request.operation == Operation::ResumeTrash || request.operation == Operation::StopTrash)
            return run_trash_action(std::move(request));
        bool rename = request.operation == Operation::ResumeRename || request.operation == Operation::RollbackRename;
        bool here = !rename || current_path_ == request.history_entry.rename_directory;
        start_operation(std::move(request), [this, here](auto result, auto, bool current) {
            if (result.recovery.id && !result.rename_recovery) {
                if (current && result.published) refresh_operation(result.detail);
                return show_report(std::move(result));
            }
            if (result.remaining) result.remaining.reset(); // Reopen the durable record, independent of X11.
            finish_transfer(std::move(result), current && here);
        });
    };
    if (changed) return dialog_->present(tr("Accept changed sources?", "Zaakceptować zmienione źródła?"),
        tr("Use the current contents of the selected changed documents and check name conflicts again.", "Użyj bieżącej zawartości wybranych zmienionych dokumentów i sprawdź konflikty nazw ponownie."), tr("Accept", "Akceptuj"), run);
    if (request.recovery_action == FileOperations::RecoveryAction::Clean)
        return dialog_->present(tr("Remove temporary copies?", "Usunąć kopie tymczasowe?"),
            tr("Verify the originals and remove only staged data. The transfers will remain pending.", "Sprawdź oryginały i usuń tylko dane tymczasowe. Transfery nadal będą oczekiwać."),
            tr("Clean staging", "Usuń tymczasowe"), run);
    if (action == Operation::StopTrash)
        return dialog_->present(tr("Stop pending Trash operations?", "Zatrzymać oczekujące operacje kosza?"), tr("Forget pending steps. Keep files and confirmed undo entries.", "Zapomnij oczekujące kroki. Zachowaj pliki i potwierdzone wpisy cofania."), tr("Stop pending", "Zatrzymaj oczekujące"), run);
    if (action == Operation::RollbackRename)
        return dialog_->present(tr("Restore original names?", "Przywrócić pierwotne nazwy?"), request.history_entry.label,
                                tr("Restore", "Przywróć"), run);
    if (action == Operation::Discard)
        return dialog_->present(tr("Discard interrupted transfer?", "Odrzucić przerwany transfer?"), tr("Keep all files but forget transfer progress and undo steps.", "Zachowaj pliki, ale zapomnij postęp i kroki cofania."),
                                tr("Discard record", "Odrzuć wpis"), run);
    if (action == Operation::Rollback)
        return dialog_->present(tr("Undo confirmed steps?", "Cofnąć potwierdzone kroki?"), tr("Undo verified steps and restore protected documents. Permanent replacements remain.", "Cofnij sprawdzone kroki i przywróć chronione dokumenty. Trwałe zastąpienia pozostaną."),
                                tr("Undo", "Cofnij"), run);
    run();
}

void SzponterWindow::history_action(bool forget) {
    if (!report_->is_visible() || executor_.active() || waiting_ || closing_) return;
    auto entry = report_->pending.history_entry;
    if (report_->pending.operation == Operation::History) {
        int index = report_->rows->selected();
        if (index < 0 || size_t(index) >= undo_history_.size()) return;
        entry = undo_history_[undo_history_.size() - 1 - index];
    } else if (report_->pending.operation != Operation::Undo) return;
    report_->done->on_click();
    apply_history(std::move(entry), forget);
}

void SzponterWindow::undo_last() {
    if (executor_.active() || waiting_ || closing_ || editing_name() || dialog_->is_visible() ||
        report_->is_visible() || documents_->is_visible() || chooser_->is_visible()) return;
    if (undo_history_.empty()) return load_history(true);
    apply_history(undo_history_.back(), false);
}

void SzponterWindow::apply_history(FileOperations::HistoryEntry entry, bool forget) {
    FileOperations::Request request{forget ? Operation::Forget : Operation::Undo, {}, {}};
    request.history_entry = entry;
    start_operation(std::move(request), [this, id = entry.id, forget](auto result, auto, bool current) {
        if (request_ && result.published) request_->rescan = true;
        if (recursive_ && result.published) restart_search();
        if (current && result.published) refresh_operation(result.detail);
        else paste_status(result.detail);
        if (result.trash_recovery) return show_report(std::move(result));
        if (forget || result.ok || !result.history_loaded) return;
        FileOperations::Request retry{};
        for (auto &item : undo_history_) if (item.id == id) {
            retry.operation = Operation::Undo;
            retry.history_entry = item;
        }
        if (!result.report.empty()) show_report(std::move(result), std::move(retry));
    });
}

void SzponterWindow::run_trash_action(FileOperations::Request request) {
    auto operation = request.operation;
    auto root = request.destination;
    auto directory = request.directory;
    bool duplicates = (operation == Operation::Trash && !request.items.empty() && request.items.front().keepers) ||
        ((operation == Operation::ResumeTrash || operation == Operation::StopTrash) && report_->duplicate_recovery &&
         report_->duplicate_recovery == request.history_entry.id);
    start_operation(std::move(request), [this, operation, root, directory, duplicates](auto result, auto, bool current) {
        Message message;
        if (operation == Operation::Trash || operation == Operation::ResumeTrash || operation == Operation::StopTrash) refresh_trashes();
        undo_btn_->set_enabled(!undo_history_.empty() && !editing_name());
        if (duplicates) {
            auto &groups = report_->deferred_groups;
            std::set<std::string> completed;
            for (const auto &source : result.completed_duplicates) completed.insert(source.path);
            for (auto &group : groups) {
                group.erase(std::remove_if(group.begin(), group.end(), [&](const auto &doc) {
                    return completed.count(doc.file.path);
                }), group.end());
            }
            groups.erase(std::remove_if(groups.begin(), groups.end(), [](const auto &group) {
                return std::all_of(group.begin(), group.end(), [](const auto &doc) { return doc.keep; });
            }), groups.end());
            report_->duplicate_recovery = result.recovery.id;
            if (!result.recovery.id && !groups.empty()) {
                result.duplicates = std::move(groups);
                if (result.published) schedule_scan();
                return show_report(std::move(result));
            }
        }
        if (result.usage) {
            if (request_) request_->rescan = true;
            schedule_scan();
            if (operation == Operation::Empty && result.ok) result.detail = tr("Trash emptied", "Kosz opróżniony");
            if (result.detail.empty()) result.detail = tr("Free space", "Wolne miejsce");
            return show_report(std::move(result), {operation, {}, root, {}, directory});
        }
        if (!result.report.empty()) {
            if (request_) request_->rescan = true;
            schedule_scan();
            if (recursive_) restart_search();
            paste_status(result.detail);
            if (result.ok && result.report.size() == 1) return paste_status(result.report.front());
            return show_report(std::move(result), {operation, {}, root, {}, directory});
        }
        if (result.ok) message = operation == Operation::Empty ? tr("Trash emptied.", "Opróżniono kosz.") : result.detail;
        else if (result.partial) message = tr("Trash partially emptied: ", "Częściowo opróżniono kosz: ") + result.detail;
        else if (result.published) message = tr("Item moved with errors: ", "Przeniesiono z błędami: ") + result.detail;
        else if (result.conflict) message = tr("Conflict: ", "Konflikt: ") + result.detail;
        else message = result.detail;
        if (current) refresh_operation(message);
        else paste_status(message);
    });
}

void SzponterWindow::selection_state() {
    bool ready = !unavailable_ && !current_path_.empty() && !editing_name();
    bool selected = ready && !selected_.empty();
    bool idle = !executor_.active();
    for (auto &button : {rename_btn_, trash_btn_, restore_btn_, restore_to_btn_}) button->set_enabled(selected && idle);
    for (auto &button : {new_folder_btn_, new_document_btn_}) button->set_enabled(ready && idle);
    empty_btn_->set_enabled(ready && idle && !files_.empty());
    copy_btn_->set_enabled(selected);
    bool can_cut = selected && !collection_ && idle && !waiting_ && !request_ && !protected_path(current_path_);
    if (can_cut) for (const auto &[path, version] : selected_) {
        if (!version.filesystem || protected_path(path)) { can_cut = false; break; }
    }
    cut_btn_->set_enabled(can_cut);
    reveal_btn_->set_enabled(selected && selected_.size() == 1);
    duplicate_btn_->set_enabled(selected && idle);
    open_with_btn_->set_enabled(selected);
    open_folders_->set_enabled(selected);
    terminal_tabs_.set_enabled(selected && idle && !waiting_);
    open_action_.set_enabled(selected);
    inspect_.set_enabled(selected && idle);
    undo_btn_->set_enabled(!undo_history_.empty() && idle && !editing_name());
}

void SzponterWindow::show_actions(Point at, bool context, bool item) {
    if (editing_name() || request_ || menu_->is_visible()) return;
    hint_->hide();
    selection_state();
    menu_project_.reset();
    open_action_.set_text(tr("Open  Enter", "Otwórz  Enter"));
    bool trash = in_trash(), writable_view = !recursive_ && !protected_path(current_path_);
    std::vector<Button *> actions;
    auto add = [&](Button *button) {
        if (std::find(actions.begin(), actions.end(), button) == actions.end()) actions.push_back(button);
    };
    if (!context) for (auto *button : overflow_) add(button);
    if (item) {
        if (!trash) {
            add(&open_action_);
            FileItem entry;
            if (selected_item(entry)) {
                if (entry.type == FileType::Directory)
                    open_action_.set_text(tr("Browse folder  Enter", "Przeglądaj katalog  Enter"));
                else if (tar_project(entry)) {
                    open_action_.set_text(tr("Extract USTAR…  Enter", "Rozpakuj USTAR…  Enter"));
                    open_action_.set_enabled(!executor_.active() && !waiting_);
                }
                if (current_directory() && (menu_project_ = inspect_project(entry))) {
                    if (entry.type != FileType::Directory) add(&browse_project_);
                    add(&open_project_);
                    add(&import_project_);
                }
                if (entry.occurrences) add(&occurrences_action_);
                create_link_.set_enabled(!executor_.active());
                locate_target_.set_enabled(!executor_.active());
                locate_target_.set_text(entry.broken_symlink ? tr("Repair link…", "Napraw dowiązanie…") : tr("Show link target in folder", "Pokaż cel w katalogu"));
                if (entry.is_symlink) add(&locate_target_);
                else if (writable_view && (S_ISDIR(entry.mode) || S_ISREG(entry.mode))) add(&create_link_);
            }
            add(open_with_btn_.get());
            add(&terminal_tabs_);
            if (selected_.size() == 2) add(&compare_action_);
        } else if (context) { add(restore_btn_.get()); add(restore_to_btn_.get()); }
        if (context) {
            add(copy_btn_.get());
            if (writable_view || (recursive_ && !collection_)) add(cut_btn_.get());
            if (writable_view) {
                add(rename_btn_.get());
                add(trash_btn_.get());
            }
            if (recursive_) add(reveal_btn_.get());
        }
        if (writable_view) add(duplicate_btn_.get());
        add(&inspect_);
        if (!trash) add(open_folders_.get());
    }
    if (context && writable_view) {
        add(paste_btn_.get());
        add(new_folder_btn_.get());
        add(new_document_btn_.get());
    }
    if (context && trash) add(empty_btn_.get());
    if (trash && !selected_.empty()) {
        purge_selected_.set_enabled(!executor_.active() && !waiting_ && !unavailable_);
        add(&purge_selected_);
    }
    if (writable_view) {
        if (!selected_.empty() && !manifest_) {
            save_template_.set_enabled(!executor_.active() && !waiting_ && !unavailable_);
            add(&save_template_);
        }
        clipboard_document_.set_enabled(!executor_.active() && !waiting_ && !unavailable_ && !manifest_);
        add(&clipboard_document_);
        find_copies_.set_enabled(!executor_.active() && !waiting_ && !unavailable_);
        usage_folder_.set_enabled(find_copies_.is_enabled() && !manifest_);
        usage_selection_.set_enabled(usage_folder_.is_enabled());
        add(&usage_folder_);
        if (!selected_.empty()) add(&usage_selection_);
        compare_.set_enabled(find_copies_.is_enabled() && !manifest_);
        add(&compare_);
        find_selected_.set_enabled(find_copies_.is_enabled() && !selected_.empty());
        add(&find_copies_);
        if (item && !selected_.empty()) add(&find_selected_);
    }
    if (!context) add(&searches_action_);
    if (!protected_path(current_path_) && !manifest_) {
        repair_tree_.set_enabled(!executor_.active() && !waiting_);
        repair_selected_.set_enabled(repair_tree_.is_enabled());
        if (item && std::any_of(visible_.begin(), visible_.end(), [this](auto row) {
            return files_[row].is_symlink && selected_.count(files_[row].row_key());
        })) add(&repair_selected_);
        add(&repair_tree_);
        add(&import_list_);
        if (relative_collection_) add(&rebase_list_);
        add(&transfer_list_);
        add(&collect_files_);
        if (!selected_.empty()) add(&export_selection_);
        if (recursive_ && !visible_.empty()) {
            export_results_.set_text(collection_ ? tr("Export visible collection (NUL)…", "Eksportuj widoczną kolekcję (NUL)…") : tr("Export all results (NUL)…", "Eksportuj wszystkie wyniki (NUL)…"));
            add(&export_results_);
            if (files_[visible_.front()].match_line) {
                if (!selected_.empty()) add(&export_positions_);
                add(&export_all_positions_);
            }
        }
    }
    if (!trash && !collection_) add(hidden_btn_.get());
    add(terminal_btn_.get());
    if (!context) {
        if (!manifest_) add(&recover_list_);
        history_action_.set_enabled(!executor_.active() && !waiting_);
        add(&history_action_);
        add(new_window_.get());
        add(home_btn_.get());
        restore_windows_.set_text(profile_.restore ? tr("Restore windows: On", "Przywracanie okien: tak") : tr("Restore windows: Off", "Przywracanie okien: nie"));
        add(&restore_windows_);
        if (review_paused && review_paused()) add(&retry_review_);
        add(&repair_action_);
        if (location().pending()) add(&locations_action_);
    }
    menu_selection_ = selected_;
    menu_->present(at, context ? static_cast<Widget *>(list_.get()) : more_.get(), std::move(actions));
}

void SzponterWindow::layout_controls() {
    menu_->dismiss();
    hint_->hide();
    overflow_.clear();
    dividers_.clear();
    selection_state();
    const int pad = ui_px(8), gap = ui_px(4), row = ui_px(32), step = row + gap;
    const int w = std::max(1, width() - 2*pad), right = pad + w;
    const bool trash = in_trash(), normal = !recursive_ && !protected_path(current_path_);
    int x = pad, y = pad;
    auto place = [&](const std::shared_ptr<ToolButton> &button, bool applicable, bool fits, int left) {
        bool show = applicable && fits;
        button->set_visible(show);
        if (show) button->set_bounds({left, y, row, row});
        else {
            if (applicable) overflow_.push_back(button.get());
            if (focused_widget() == button.get()) list_->set_focus();
        }
    };
    // Reserve the fields first. Navigation moves to More on very narrow screens.
    bool search_toggle = !protected_path(current_path_);
    bool lens = search_toggle && w >= ui_px(184) + step;
    int field_end = right - (lens ? step : 0);
    for (auto &button : {back_, forward_, up_, refresh_}) {
        place(button, true, field_end - x >= ui_px(184) + step, x);
        if (button->is_visible()) x += step;
    }
    int available = std::max(2, field_end - x - gap);
    int filter = std::min(ui_px(240), available * (recursive_ ? 45 : 35) / 100);
    path_->set_bounds({x, y, available - filter, row});
    search_->set_bounds({field_end - filter, y, filter, row});
    place(recursive_btn_, search_toggle, lens, right-row);

    y += step;
    x = pad;
    int end = right - step;
    place(more_, !editing_name(), true, right-row);
    auto divider = [&](int pos) { dividers_.push_back({pos, y+ui_px(6), 1, ui_px(20)}); };
    // View controls stay right-aligned, leaving at least two primary actions.
    for (auto &button : {direction_btn_, sort_btn_, mode_}) {
        place(button, !editing_name() && (button != mode_ || !recursive_), end-x >= 3*step, end-row);
        if (button->is_visible()) end -= step;
    }
    if (end != right-step) divider(right-step+gap/2);
    auto group = [&](bool applicable, std::initializer_list<std::shared_ptr<ToolButton>> buttons) {
        bool separate = x > pad;
        for (auto &button : buttons) {
            int left = x + (separate ? ui_px(12) : 0);
            place(button, !editing_name() && applicable, left + row <= end, left);
            if (!button->is_visible()) continue;
            if (separate) divider(x+ui_px(4));
            separate = false;
            x = left + step;
        }
    };
    group(normal, {new_folder_btn_, new_document_btn_});
    group(trash, {restore_btn_, restore_to_btn_, empty_btn_});
    group(recursive_ && !collection_, {contents_btn_, case_btn_});
    group(recursive_, {reveal_btn_});
    group(true, {copy_btn_});
    group(normal || (recursive_ && !collection_), {cut_btn_});
    group(normal, {paste_btn_, rename_btn_, trash_btn_});
    group(true, {undo_btn_});
    bool linking = name_edit_ == NameEdit::Link;
    bool folder = name_edit_ == NameEdit::Folder || name_edit_ == NameEdit::DirectoryTree;
    folder_mode_->set_visible(folder);
    link_mode_->set_visible(linking);
    link_preview_->set_visible(linking);
    template_list_->set_visible(name_edit_ == NameEdit::Document);
    if (editing_name()) {
        int btn = std::min(ui_px(96), (w-2*gap)/3);
        new_folder_name_->set_bounds({pad, y, w-2*(btn+gap), row});
        create_folder_btn_->set_bounds({right-2*btn-gap, y, btn, row});
        cancel_folder_btn_->set_bounds({right-btn, y, btn, row});
        if (folder) {
            y += step;
            folder_mode_->set_text(name_edit_ == NameEdit::Folder ? tr("Hierarchy…", "Hierarchia…") : tr("Single folder", "Pojedynczy folder"));
            folder_mode_->set_bounds({pad, y, std::min(w, ui_px(180)), row});
        }
        if (name_edit_ == NameEdit::Document) {
            int lines = std::min<int>(templates_.size() + 1, height() - y >= 7 * step ? 4 : 2);
            int h = lines * (ThemeManager::instance().control_height() + ui_px(4));
            template_list_->set_bounds({pad, y + step, w, h});
            y += h + gap;
        }
        if (linking) {
            y += step;
            link_mode_->set_bounds({pad, y, btn, row});
            link_preview_->set_bounds({pad+btn+gap, y, w-btn-gap, row+ui_px(20)});
            update_link_preview();
            y += ui_px(20);
        }
    }
    y += row + pad;
    dividers_.push_back({pad, y-gap, w, 1});
    int side = std::min(ui_px(184), w/3);
    int list_h = std::max(1, height()-y-ui_px(36));
    bool pins = side >= ui_px(126) && list_h >= 2*step;
    place(pin_, true, pins, pad+side-row-step);
    place(unpin_, true, pins, pad+side-row);
    places_title_ = {pad+gap, y, side-gap-(pins ? 2*step : 0), row};
    places_->set_bounds({pad, y+step, side, std::max(1, list_h-step)});
    list_->set_bounds({pad+side+pad, y, std::max(1, w-side-pad), list_h});
    status_ = {pad, height()-ui_px(32), w, ui_px(28)};
    cancel_operation_->set_bounds({right-ui_px(84), status_.y, ui_px(84), status_.height});
    if (executor_.active()) status_.width -= ui_px(90);
    dialog_->arrange({0, 0, width(), height()});
    documents_->arrange({0, 0, width(), height()});
    chooser_->arrange({0, 0, width(), height()});
    report_->arrange({0, 0, width(), height()});
    properties_->arrange({0, 0, width(), height()});
    session_panel_->arrange({0, 0, width(), height()});
    locations_panel_->arrange({0, 0, width(), height()});
    searches_->arrange({0, 0, width(), height()});
    occurrences_->arrange({0, 0, width(), height()});
}

void SzponterWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    layout_controls();
}

void SzponterWindow::on_paint(Painter &painter) {
    Window::on_paint(painter);
    auto &theme = current_theme();
    for (auto line : dividers_) painter.fill_rect(line, theme.control_border());
    painter.draw_text(places_title_, tr("Places", "Miejsca"), theme.caption_font(), theme.text_secondary());
    std::string text;
    if (!progress_text_.empty()) {
        text = progress_text_;
    } else if (request_) {
        text = tr("Loading ", "Wczytywanie ") + request_->target + "…";
    } else if (unavailable_) {
        text = tr("Folder unavailable — use Up to return to an accessible parent. Retrying…", "Katalog niedostępny — przejdź wyżej do dostępnego katalogu. Ponawianie…");
    } else if (queued_open_ || (opening_ && !opening_->cancelled)) {
        text = !queued_open_ && opening_->step == OpenJob::Step::Save ? tr("Saving default application…", "Zapisywanie domyślnej aplikacji…") :
               !queued_open_ && opening_->step == OpenJob::Step::Launch ? tr("Opening documents…  Esc to cancel", "Otwieranie dokumentów…  Esc anuluje") :
               tr("Looking up applications…  Esc to cancel", "Wyszukiwanie aplikacji…  Esc anuluje");
    } else if (!error_.empty()) {
        text = error_;
    } else if (name_edit_ == NameEdit::DirectoryTree) {
        text = tr("Relative path · Separate folders with / · Enter: show plan", "Ścieżka względna · Oddziel katalogi znakiem / · Enter: pokaż plan");
    } else if (name_edit_ == NameEdit::SaveTemplate) {
        text = tr("Template name · Enter: preview · ", "Nazwa szablonu · Enter: podgląd · ") + selection_edit_.destination;
    } else if (name_edit_ == NameEdit::Document) {
        text = templates_.empty() ? tr("No templates available · Enter an empty document name", "Brak dostępnych szablonów · Wpisz nazwę pustego dokumentu") :
            tr("Choose document or project · Ctrl+N: list · Enter: edit name", "Wybierz dokument lub projekt · Ctrl+N: lista · Enter: edytuj nazwę");
    } else if (name_edit_ == NameEdit::Link) {
        text = absolute_link_ ? tr("Absolute path · Click Absolute to switch to relative", "Ścieżka bezwzględna · Kliknij Bezwzględne, aby zmienić na względną") :
                                tr("Relative path · Click Relative to switch to absolute", "Ścieżka względna · Kliknij Względne, aby zmienić na bezwzględną");
    } else if (name_edit_ == NameEdit::BatchRename) {
        text = tr("{name} name without extension · {001} number from 001, {5} from 5 · {ext} keep extension with dot", "{name} nazwa bez rozszerzenia · {001} numer od 001, {5} od 5 · {ext} zachowaj rozszerzenie z kropką");
    } else if (recursive_) {
        text = search_status_ + "  |  " + std::to_string(files_.size()) + tr(" results", " wyn.");
        if (!filters_.minimum.empty() || !filters_.maximum.empty())
            text += "  |  " + filters_.minimum + ".." + filters_.maximum + " B";
        const auto &date = filters_.modified;
        if (!date.empty()) {
            text += "  |  ";
            if (date == "today") text += tr("Today", "Dzisiaj").text();
            else if (date == "yesterday") text += tr("Yesterday", "Wczoraj").text();
            else if (date.find("..") != date.npos) text += date;
            else text += (tr("Last days: ", "Ostatnie dni: ") + date).text();
        }
    } else {
        if (detached_ || std::any_of(history_.begin(), history_.end(), [](auto &e) { return e.deferred; }))
            text = tr("More → Unavailable locations  |  ", "Więcej → Niedostępne lokalizacje  |  ");
        if (in_trash()) text += tr("Trash  ·  ", "Kosz  ·  ");
        text += std::to_string(visible_.size()) + (visible_.size() == 1 ? tr(" item", " elem.") : tr(" items", " elem."));
        if (hidden_count_ > 0 && !show_hidden_) {
            text += " (" + std::to_string(hidden_count_) + tr(" hidden)", " ukrytych)");
        }
        if (visible_.empty() && search_->text().empty()) {
            text += tr(" — Empty folder", " — Pusty katalog");
        } else if (selected_.size() != 1 || !selected_.count(cursor_)) {
            text += "  |  " + std::to_string(selected_.size()) + tr(" selected", " zazn.");
        } else {
            int sel = list_->selected();
            if (sel >= 0 && static_cast<size_t>(sel) < visible_.size()) {
                const auto &item = files_[visible_[sel]];
                text += "  |  " + item.name;
                if (item.broken_symlink) text += tr(" (broken link)", " (uszkodzone dowiązanie)");
                else if (item.type == FileType::Directory) text += item.is_symlink ? tr(" · Folder link", " · Dowiązanie do katalogu") : tr(" · Folder", " · Katalog");
                else text += " · " + file_size(item.size);
            }
        }
    }
    Rect info = status_;
    if (!executor_.active() && !request_ && error_.empty() && !editing_name() && info.width >= ui_px(580)) {
        std::string order = sort_btn_->text() + (order_.descending ? " ↓" : " ↑");
        painter.draw_text(info, order, theme.caption_font(), theme.text_secondary(), TextAlignment::Right);
        info.width -= painter.measure_text(order, theme.caption_font()).width + ui_px(12);
    }
    painter.push_clip(info);
    painter.draw_text(info, text, theme.caption_font(), error_.empty() ? theme.text_secondary() : theme.danger());
    painter.pop_clip();
}

void SzponterWindow::on_key_down(KeyEvent &event) {
    auto key = event.keysym();
    if (session_panel_->reviewing) {
        if (key == XK_Escape) cancel_review();
        event.accept();
        return;
    }
    if (closing_) {
        if (key == XK_Escape && !approved_) session_close(CloseAction::Resume);
        event.accept();
        return;
    }
    auto mods = event.modifiers();

    if (occurrences_->is_visible()) {
        if (key == XK_Escape || key == XK_F6) close_occurrences();
        else if (key == XK_m || key == XK_M) occurrences_->toggle_mark();
        else if (key == XK_Left || key == XK_Right) change_page(key == XK_Left);
        event.accept();
        return;
    }
    if (searches_->is_visible()) {
        if (key == XK_Escape) searches_->close->on_click();
        event.accept();
        return;
    }
    if (locations_panel_->is_visible()) {
        if (key == XK_Escape) locations_panel_->done->on_click();
        event.accept();
        return;
    }
    bool properties_key = mods.alt && !mods.ctrl && (key == XK_Return || key == XK_KP_Enter);
    if (properties_->is_visible()) {
        if (key == XK_Escape) dismiss_properties();
        event.accept();
        return;
    }
    if (properties_key) {
        show_properties();
        event.accept();
        return;
    }

    if (documents_->is_visible()) {
        if (key == XK_Escape) documents_->buttons[0]->on_click();
        event.accept();
        return;
    }

    if (report_->is_visible()) {
        if (key == XK_Escape) report_->done->on_click();
        else if (report_->toggle_open && key == XK_space) report_->rows->on_activated(report_->rows->selected());
        else if (!report_->groups.empty()) {
            if (key == XK_k || key == XK_K) report_->choose_keeper(0);
            else if (key == XK_j || key == XK_J) report_->choose_keeper(1);
            else if (key == XK_p || key == XK_P) report_->choose_keeper(2);
            else if (key == XK_space) report_->choose_keeper();
            else if (key == XK_Delete) confirm_duplicates();
        }
        else if (terminal_plan_ && key == XK_Return) report_->retry->on_click();
        event.accept();
        return;
    }

    if (chooser_->is_visible()) {
        if (key == XK_Escape) chooser_->cancel->on_click();
        event.accept();
        return;
    }

    if (dialog_->is_visible()) {
        if (key == XK_Escape) {
            dialog_->dismiss();
            event.accept();
        }
        return;
    }

    if (!editing_name() && (key == XK_F10 || key == XK_Menu)) {
        if (mods.shift || key == XK_Menu) show_actions(list_->pos(), true);
        else more_->on_click();
        event.accept();
        return;
    }
    if (key == XK_Escape) {
        if (manifest_) {
            if (!manifest_->done && !manifest_->commit_gate.test_and_set()) manifest_->cancelled = true;
            event.accept();
            return;
        }
        if (queued_open_ || (opening_ && !opening_->cancelled && opening_->step != OpenJob::Step::Save) ||
            (pending_created_.filesystem && created_open_id_ && created_open_id_ == open_id_)) {
            if (opening_ && !queued_open_ && !opening_->compare && opening_->id == open_id_)
                opening_->cancelled = true;
            else cancel_open();
            update(status_);
            event.accept();
            return;
        }
        if (recursive_) {
            toggle_search();
            list_->set_focus();
            event.accept();
            return;
        }
        if (request_ && !current_path_.empty()) {
            cancel_scan();
            request_.reset();
            path_->set_text(current_path_);
            restore_location();
            if (dirty_) schedule_scan();
            update();
            event.accept();
            return;
        }
        if (executor_.active()) {
            executor_.cancel();
            event.accept();
            return;
        }
        if (editing_name()) {
            end_name_edit();
            event.accept();
            return;
        }
        if (focused_widget() == path_.get()) {
            path_->set_text(current_path_);
            error_.clear();
            list_->set_focus();
            update();
            event.accept();
            return;
        }
        if (focused_widget() == search_.get()) {
            if (!search_->text().empty()) search_->set_text({});
            else list_->set_focus();
            update_filter();
            event.accept();
            return;
        }
    }

    if (mods.ctrl) {
        if (!mods.shift && !mods.alt && (key == XK_z || key == XK_Z) && !editing_name() &&
            focused_widget() != path_.get() && focused_widget() != search_.get()) {
            undo_last();
            event.accept();
            return;
        }
        if (!mods.alt && (key == XK_d || key == XK_D)) {
            if (mods.shift) {
                auto mark = std::find(bookmarks_.begin(), bookmarks_.end(), current_path_);
                if (mark == bookmarks_.end()) edit_bookmark(false);
                else if (!same_object(mark->identity, directory_))
                    paste_status(tr("Bookmark identity differs. Use Ctrl+Shift+B to rebind this folder.", "Inna tożsamość zakładki. Użyj Ctrl+Shift+B, aby powiązać katalog."));
            }
            else if (!editing_name() && focused_widget() != path_.get() && focused_widget() != search_.get())
                duplicate_selected();
            else return;
            event.accept(); return;
        }
        if (key == XK_b || key == XK_B) {
            if (mods.shift && !mods.alt) {
                review_places(selected_bookmark().empty() ? current_path_ : selected_bookmark());
                event.accept(); return;
            }
            places_->set_focus();
            if (!bookmarks_.empty() && selected_bookmark().empty()) {
                places_->set_selected(static_cast<int>(shortcuts_.size()));
                bookmark_state();
            }
            event.accept(); return;
        }
        if ((key == XK_a || key == XK_A) && !editing_name() && focused_widget() != path_.get() && focused_widget() != search_.get()) {
            list_->set_focus();
            select_row(list_->selected(), true);
            event.accept();
            return;
        }
        if (key == XK_l || key == XK_L) { path_->set_focus(); event.accept(); return; }
        if (key == XK_f || key == XK_F) {
            if (mods.shift && !recursive_) toggle_search();
            search_->set_focus(); event.accept(); return;
        }
        if (key == XK_h || key == XK_H) { toggle_hidden(); event.accept(); return; }
        if (!mods.alt && (key == XK_t || key == XK_T)) {
            open_windows(mods.shift);
            event.accept(); return;
        }
        if (!mods.alt && (key == XK_n || key == XK_N)) {
            if (mods.shift) begin_name_edit(NameEdit::Folder);
            else begin_document();
            event.accept(); return;
        }
        if (key == XK_r || key == XK_R) { load_directory(current_path_, Route::Refresh); event.accept(); return; }
        if (key == XK_c || key == XK_C) { copy_selected(false); event.accept(); return; }
        if (key == XK_x || key == XK_X) { copy_selected(true); event.accept(); return; }
        if (key == XK_v || key == XK_V) { paste_clipboard({}, mods.shift); event.accept(); return; }
    } else if (mods.alt) {
        if (key == XK_Left) { visit(-1); event.accept(); return; }
        if (key == XK_Right) { visit(1); event.accept(); return; }
        if (key == XK_Up) { go_up(); event.accept(); return; }
        if (key == XK_Home) { navigate_to(home_dir_); event.accept(); return; }
    } else {
        if (key == XK_F2 && focused_widget() == list_.get()) {
            begin_name_edit(NameEdit::Rename);
            event.accept(); return;
        }
        if (key == XK_BackSpace && focused_widget() != path_.get() && focused_widget() != search_.get() &&
            focused_widget() != new_folder_name_.get()) {
            go_up();
            event.accept();
            return;
        }
        if (key == XK_Delete && focused_widget() == places_.get()) {
            edit_bookmark(true);
            event.accept(); return;
        }
        if (key == XK_Delete && focused_widget() == list_.get()) {
            prompt_delete_selected();
            event.accept();
            return;
        }
        if (key == XK_F3) { open_selection(true); event.accept(); return; }
        if (key == XK_F4) { open_terminal(mods.shift); event.accept(); return; }
        if (key == XK_F5) { load_directory(current_path_, Route::Refresh); event.accept(); return; }
        if (key == XK_F6 && recursive_ && search_contents_ && !collection_) { show_occurrences(); event.accept(); return; }
        if (key == XK_F7) { open_selection(false, true); event.accept(); return; }
    }

    Window::on_key_down(event);
}

} // namespace Szponter
