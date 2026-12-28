#pragma once

#include <SzpontUI/Widgets/Window.hpp>
#include <SzpontUI/Widgets/Button.hpp>
#include <SzpontUI/Widgets/TextBox.hpp>
#include <string_view>
#include <optional>
#include <set>
#include <stdio.h>

namespace SzpontUI {

struct ListEntry {
    std::string title;
    std::string detail;
    std::string icon;
};

class ListBox : public Widget {
public:
    ListBox();
    void set_grid(bool grid);
    void set_multiple(bool enabled);
    const std::set<int> &selected_indices() const { return marks_; }
    void set_entries(std::vector<ListEntry> entries, bool preserve_view = false);
    void set_selected(int index, bool notify = false);
    void restore_selection(int index) {
        int first = first_;
        set_selected(index, false);
        first_ = first;
    }
    int selected() const { return selected_; }
    int first_visible() const { return first_ * columns(); }
    void restore_view(int index) {
        if (index < 0 || index >= item_count()) return;
        int cols = columns();
        int last = (item_count() + cols - 1) / cols - visible_rows();
        first_ = last <= 0 ? 0 : (index / cols > last ? last : index / cols);
        update();
    }
    void move_selection(int offset);
    void activate_selection();

    Signal<int> on_selected;
    Signal<int> on_activated;

protected:
    void on_paint(Painter &painter) override;
    void on_key_down(KeyEvent &event) override;
    void on_mouse_down(MouseEvent &event) override;
    void on_mouse_wheel(MouseEvent &event) override;

private:
    friend class FilePicker;
    // A picker can project a snapshot without copying filenames on every edit.
    virtual int item_count() const { return static_cast<int>(entries_.size()); }
    virtual const ListEntry &item_at(int index) const { return entries_[index]; }
    // A review may append read-only diagnostics after its selectable rows.
    int mark_end_{-1};
    virtual bool can_mark(int index) const { return mark_end_ < 0 || index < mark_end_; }
    void choose(int index, bool toggle, bool extend);
    void focus_row(int index);
    bool multiple_{};
    int anchor_{-1};
    std::set<int> marks_;
    int row_height() const;
    int visible_rows() const;
    int columns() const;
    bool grid_{false};
    std::vector<ListEntry> entries_;
    int selected_{-1};
    int first_{0};
};

class DialogPanel : public Widget {
public:
    DialogPanel();
    void present(std::string title, std::string message, std::string action,
                 std::function<void()> callback, std::string alternative = {},
                 std::function<void()> alternate_callback = {});
    // Refresh an existing prompt without moving focus or replacing its decisions.
    void set_labels(std::string title, std::string message, std::string action,
                    std::string alternative, std::string cancel) {
        title_ = std::move(title);
        message_ = std::move(message);
        confirm_->set_text(std::move(action));
        alternative_->set_text(std::move(alternative));
        cancel_->set_text(std::move(cancel));
        update();
    }
    void dismiss();
    void arrange(Rect bounds) override;
    Signal<> on_dismissed;

protected:
    void on_paint(Painter &painter) override;
    void on_key_down(KeyEvent &event) override;

private:
    friend class FilePicker;
    Rect card_;
    std::string title_;
    std::string message_;
    std::function<void()> callback_;
    std::function<void()> alternate_callback_;
    std::shared_ptr<Button> alternative_;
    std::shared_ptr<Button> cancel_;
    std::shared_ptr<Button> confirm_;
};

class FilePicker : public Window {
public:
    // Shared by open dialogs for the current account, in approval order.
    static constexpr size_t recent_limit = 32;
    struct Filter {
        std::string label;
        std::vector<std::string> extensions; // Case insensitive, optional leading dot.
        // Used on the worker after the picker normalizes the extensions.
        bool matches_extension(std::string_view folded_name) const;
    };
    // Empty initial resumes the account's last folder and list position for
    // this application, operation and filter. An explicit path always wins.
    FilePicker(std::string title, bool save, const std::string &initial, Window *parent = nullptr);
    // First filter is active initially. All files is always available.
    FilePicker(std::string title, bool save, const std::string &initial, Window *parent,
               std::vector<Filter> filters);
    ~FilePicker() override;
    // Open mode: Add to list stages a batch; Open validates the ordered list.
    static constexpr size_t collection_limit = 128;
    void set_multiple(bool enabled);
    // Open dialogs only. Review clipboard files without consuming a cut.
    void paste_files();
    // Open mode: approve the selected folder or the displayed directory.
    // Consumers must revalidate the listing identity before use.
    Signal<const std::string &, file_version_t> &choose_directory();
    // In collection order. Consumers can check identity again after queued reads.
    // One-based Unicode scalar positions, bound to the enclosing file version.
    struct OpenPosition {
        uint64_t line{}, column{};
        std::string encoding; // resolved even when the report requested auto detection
        bool versioned{}, automatic{};
        bool operator==(const OpenPosition &other) const {
            return line == other.line && column == other.column && encoding == other.encoding &&
                   versioned == other.versioned && automatic == other.automatic;
        }
    };
    struct OpenFile {
        std::string path;
        file_version_t version, parent;
        std::vector<OpenPosition> positions{};
    };
    Signal<const std::vector<OpenFile> &> on_paths;
    // Open mode: pin one selected document and choose a new sibling name
    // or another folder. Completion follows the normal single-file open path.
    bool begin_working_copy();
    struct SaveTarget {
        std::string path;
        file_version_t parent{};
        // nullopt means the worker verified ENOENT for this exact name.
        std::optional<file_version_t> version;
        // Advisory snapshot, not a reservation or permission to overwrite.
        std::optional<uint64_t> available_bytes{};
        // Worker-only preflight/diagnosis. Publication must still use the original tokens.
        const char *conflict() const;
    };
    void set_save_extension(std::string extension);
    // Atomic publication keeps the original allocated until the new file is
    // complete. Supply the full new size (nullopt if unknown) and any extra
    // simultaneous scratch space on the destination filesystem.
    struct SaveRequirements {
        std::optional<uint64_t> minimum_bytes;
        uint64_t workspace_bytes{};
        // Additional files live alongside the staged output. A nonempty
        // workspace implies at least one; count empty scratch files too.
        uint64_t workspace_files{};
    };
    void set_save_requirements(SaveRequirements requirements);
    Signal<const SaveTarget &> &on_save();
    Signal<const std::string &> on_path;

    // Start the same inline edit as F2. Returns false without a single
    // eligible selection in the current directory. Enter commits, Esc cancels.
    bool begin_rename();

protected:
    void on_key_down(KeyEvent &event) override;

private:
    template<class Control> struct NavigationInput;
    struct Content;
    bool drop_files(const std::vector<std::string> &paths);
    std::shared_ptr<Content> content_;
};

class Switch : public Widget {
public:
    explicit Switch(std::string text = "", bool checked = false);

    const std::string &text() const { return text_; }
    void set_text(std::string text);

    bool is_checked() const { return checked_; }
    void set_checked(bool checked, bool notify = false);

    Size measure(Size available) override;
    Signal<bool> on_toggled;

protected:
    void on_paint(Painter &painter) override;
    void on_mouse_down(MouseEvent &event) override;
    void on_key_down(KeyEvent &event) override;

private:
    std::string text_;
    bool checked_{false};
};

class SegmentedControl : public Widget {
public:
    SegmentedControl();

    void set_options(std::vector<std::string> options);
    void set_selected(int index, bool notify = false);
    int selected() const { return selected_; }
    const std::vector<std::string> &options() const { return options_; }

    Size measure(Size available) override;
    Signal<int> on_selected;

protected:
    void on_paint(Painter &painter) override;
    void on_mouse_down(MouseEvent &event) override;
    void on_mouse_move(MouseEvent &event) override;
    void on_mouse_leave(MouseEvent &event) override;
    void on_key_down(KeyEvent &event) override;

private:
    std::vector<std::string> options_;
    int selected_{0};
    int hovered_{-1};
};

class ScrollView : public Widget {
public:
    ScrollView();

    void set_content(std::shared_ptr<Widget> content);
    std::shared_ptr<Widget> content() const { return content_; }
    void set_content_height(int height);
    int content_height() const { return content_height_; }
    void set_scroll_y(int y);
    int scroll_y() const { return scroll_y_; }
    int max_scroll_y() const;
    int viewport_width() const;

    void arrange(Rect bounds) override;

protected:
    void on_paint(Painter &painter) override;
    void on_mouse_down(MouseEvent &event) override;
    void on_mouse_move(MouseEvent &event) override;
    void on_mouse_up(MouseEvent &event) override;
    void on_mouse_wheel(MouseEvent &event) override;

private:
    Rect thumb_rect() const;
    int scrollbar_gutter() const;
    void sync_content_bounds();

    std::shared_ptr<Widget> content_;
    int content_height_{0};
    int scroll_y_{0};
    bool dragging_thumb_{false};
    int drag_start_y_{0};
    int drag_start_scroll_{0};
};

} // namespace SzpontUI
