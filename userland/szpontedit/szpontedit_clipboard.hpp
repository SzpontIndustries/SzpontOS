#pragma once

#include "szpontedit_controls.hpp"

#include "szpontedit_file_list.hpp"
#include <SzpontUI/SzpontUI.hpp>
#include <algorithm>

namespace SzpontEdit {

// Request raw UTF-8 so a malformed offer cannot silently fall back to Latin-1.
// The backend checks ownership throughout TARGETS and incremental transfers.
inline void read_clipboard_text(void *window, const void *recipient, SzpontUI::X11Backend::SelectionCallback callback) {
    SzpontUI::X11Backend::instance().paste_data(window,
        {"UTF8_STRING", "text/plain;charset=utf-8", "text/plain;charset=UTF-8", "text/plain"},
        std::move(callback), recipient);
}

// DocumentIO runs this scan without opening recovery stores or touching live tabs.
struct ClipboardScan final : SearchTask {
    struct Entry {
        SzpontUI::FilePicker::OpenFile file{};
        std::string problem, note;
    };
    SzpontUI::X11Backend::SelectionData data;
    std::atomic_bool cancelled{false};
    std::vector<file_version_t> live;
    std::vector<Entry> entries;
    std::string message;

    static bool current(const SzpontUI::FilePicker::OpenFile &file) {
        file_version_t parent{}, version{};
        auto slash = file.path.rfind('/');
        return !szpont_lversion(file.path.substr(0, slash ? slash : 1).c_str(), &parent) &&
               SzpontDesktop::DocumentLaunch::same_object(parent, file.parent) &&
               !szpont_lversion(file.path.c_str(), &version) &&
               SzpontDesktop::DocumentLaunch::same_object(version, file.version) &&
               version.changes == file.version.changes;
    }

    std::string check(Entry &entry, const file_version_t &offered) const {
        auto &file = entry.file;
        struct stat st{};
        if (lstat(file.path.c_str(), &st)) return "Missing or inaccessible";
        if (S_ISDIR(st.st_mode)) return "Folder";
        if (!S_ISREG(st.st_mode)) return "Not a regular file";
        auto slash = file.path.rfind('/');
        if (szpont_lversion(file.path.substr(0, slash ? slash : 1).c_str(), &file.parent))
            return "Folder unavailable";
        int fd = open(file.path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return "Cannot open file";
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || fversion(fd, &file.version)) {
            close(fd);
            return "Cannot verify file";
        }
        if (offered.filesystem && (!SzpontDesktop::DocumentLaunch::same_object(offered, file.version) ||
            offered.changes != file.version.changes)) {
            close(fd);
            return "Changed since copy or cut";
        }
        // A live tab owns its text, interpretation and undo stack.
        if (std::any_of(live.begin(), live.end(), [&](const auto &version) {
            return SzpontDesktop::DocumentLaunch::same_object(version, file.version);
        })) {
            close(fd);
            return current(file) ? "" : "Changed during review";
        }
        // Inspect only a prefix of paged documents. The normal reader remains
        // responsible for decoding and asking about legacy Polish encodings.
        const bool paged = st.st_size > off_t(SzpontUI::max_text_bytes);
        std::string bytes;
        if (st.st_size > 0) bytes.resize(paged ? 65536 : size_t(st.st_size));
        bool ok = true;
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = read(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = false; break; }
            pos += size_t(n);
        }
        close(fd);
        if (!ok) return "Cannot read file";
        if (!current(file)) return "Changed during review";
        if (bytes.compare(0, 2, "\xff\xfe") == 0 || bytes.compare(0, 2, "\xfe\xff") == 0) {
            for (size_t i = 2; i + 1 < bytes.size(); i += 2)
                if (!bytes[i] && !bytes[i + 1]) return "Binary file";
        } else if (bytes.find('\0') != bytes.npos) return "Binary file";
        if (paged) entry.note = "Paged preview";
        return {};
    }

    void run() override {
        SzpontUI::X11Backend::FileOffer offer;
        if (!SzpontUI::X11Backend::decode_files(data.format, data.bytes, offer)) {
            message = "Invalid clipboard file list. Copy local files again.";
            return;
        }
        message = offer.cut ? "Clipboard · Cut files will stay in place" : "Clipboard documents";
        for (auto &source : offer.files) {
            if (cancelled) return;
            auto &entry = entries.emplace_back();
            entry.file.path = std::move(source.path);
            entry.problem = check(entry, source.version);
        }
    }
};

class ClipboardPanel final : public SzpontUI::Widget {
    using Button = EditorButton;
    std::shared_ptr<Button> toggle{std::make_shared<Button>("Add / remove")};
    std::shared_ptr<Button> all{std::make_shared<Button>("Select all")};
    std::string message;

    void mark(int index) {
        if (index < 0 || size_t(index) >= entries.size() || !entries[index].problem.empty()) return;
        auto it = std::find(order.begin(), order.end(), size_t(index));
        if (it == order.end()) order.push_back(index);
        else order.erase(it);
        refresh();
    }
public:
    std::shared_ptr<EditorList> list{std::make_shared<EditorList>()};
    std::shared_ptr<Button> open{std::make_shared<Button>("Open")};
    std::shared_ptr<Button> cancel{std::make_shared<Button>("Cancel")};
    std::vector<ClipboardScan::Entry> entries;
    std::vector<size_t> order;

    ClipboardPanel() : Widget("ClipboardPanel") {
        add_child(list);
        for (auto button : {toggle, all, open, cancel}) add_child(button);
        list->on_activated.connect([this](int index) { mark(index); });
        toggle->on_click.connect([this]() { mark(list->selected()); });
        all->on_click.connect([this]() {
            if (!order.empty()) order.clear();
            else select_all();
            refresh();
        });
        set_visible(false);
    }

    void select_all() {
        for (size_t i = 0; i < entries.size(); ++i)
            if (entries[i].problem.empty()) order.push_back(i);
    }

    void show(std::string title, std::vector<ClipboardScan::Entry> items = {}) {
        message = std::move(title);
        entries = std::move(items);
        order.clear();
        select_all();
        refresh();
    }

    void refresh() {
        std::vector<size_t> rank(entries.size());
        for (size_t i = 0; i < order.size(); ++i) rank[order[i]] = i + 1;
        std::vector<SzpontUI::ListEntry> rows;
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto &entry = entries[i];
            const auto &path = entry.file.path;
            std::string title = rank[i] ? "#" + std::to_string(rank[i]) + "  " : "—  ";
            if (!entry.problem.empty()) title += message_part(entry.problem) + " · ";
            else if (!entry.note.empty()) title += message_part(entry.note) + " · ";
            rows.push_back({title + display_path(path.substr(path.rfind('/') + 1)), display_path(path), ":file"});
        }
        int index = list->selected();
        list->set_entries(std::move(rows), true);
        if (!entries.empty()) list->restore_selection(index >= 0 && size_t(index) < entries.size() ? index : 0);
        all->set_text(order.empty() ? "Select all" : "Clear all");
        open->set_text(msg_id("Open (") + std::to_string(order.size()) + ")");
        open->set_enabled(!order.empty() && order.size() <= session_limit);
        update();
    }

    void arrange(SzpontUI::Rect bounds) override {
        using namespace SzpontUI;
        Widget::arrange(bounds);
        int gap = ui_px(6), row = ThemeManager::instance().control_height();
        int w = (width() - 5 * gap) / 4, y = height() - row - gap;
        list->set_bounds({gap, 2 * row, width() - 2 * gap, std::max(1, y - gap - 2 * row)});
        int x = gap;
        for (auto button : {toggle, all, open, cancel}) {
            button->set_bounds({x, y, w, row});
            x += w + gap;
        }
    }

    void on_paint(SzpontUI::Painter &painter) override {
        using namespace SzpontUI;
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, theme.surface());
        int row = ThemeManager::instance().control_height(), gap = ui_px(6);
        painter.draw_text({gap, 0, width() - 2 * gap, row}, render(message), theme.default_font(), theme.text_primary());
        painter.draw_text({gap, row, width() - 2 * gap, row}, order.size() > session_limit ?
            ui_text("Select at most ") + std::to_string(session_limit) + ui_text(" documents") :
            ui_text("Enter removes or adds at the end · Esc cancels · Ctrl+Alt+O opens clipboard files"),
            theme.default_font(), theme.text_primary());
    }
};

} // namespace SzpontEdit
