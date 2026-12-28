#pragma once

#include "szpontedit_locale.hpp"
#include <SzpontUI/Widgets/Controls.hpp>
#include <SzpontUI/Widgets/Window.hpp>

namespace SzpontEdit {

class EditorButton final : public SzpontUI::Button {
    std::string caption_;
public:
    explicit EditorButton(std::string caption = {}) { set_text(std::move(caption)); }
    void set_text(std::string caption) {
        caption_ = std::move(caption);
        translate();
    }
    void translate() { Button::set_text(render(caption_)); }
};

class EditorField final : public SzpontUI::TextBox {
    std::string hint_;
public:
    void set_placeholder(std::string hint) {
        hint_ = std::move(hint);
        translate();
    }
    void translate() { TextBox::set_placeholder(render(hint_)); }
};

// ListBox projects rows through item_at. Translate only explicitly marked
// fields; never replace the list, its selection, scroll offset or marks.
class EditorList final : public SzpontUI::ListBox {
    using Row = SzpontUI::ListEntry;
    std::vector<Row> rows_;
    mutable Row visible_;
    int item_count() const override { return static_cast<int>(rows_.size()); }
    const Row &item_at(int index) const override {
        const auto &row = rows_[index];
        bool title = row.title.find('\0') != row.title.npos;
        bool detail = row.detail.find('\0') != row.detail.npos;
        if (!title && !detail) return row;
        visible_ = {title ? render(row.title) : row.title, detail ? render(row.detail) : row.detail, row.icon};
        return visible_;
    }
public:
    void set_entries(std::vector<Row> rows, bool preserve = false) {
        rows_ = std::move(rows);
        ListBox::set_entries({}, preserve);
    }
};

class EditorDialog final : public SzpontUI::DialogPanel {
    using Callback = std::function<void()>;
    std::string title_, message_, action_, alternative_;
    Callback accept_, alternate_;
    SzpontUI::Button *cancel_{};
public:
    EditorDialog() {
        // Cancel is the only button with a caption before the first present.
        for (auto &child : children())
            if (auto *b = dynamic_cast<SzpontUI::Button *>(child.get()); b && !b->text().empty()) cancel_ = b;
        on_dismissed.connect([this] { accept_ = {}; alternate_ = {}; });
    }
    void present(std::string title, std::string message, std::string action, Callback accept,
                 std::string alternative = {}, Callback alternate = {}) {
        title_ = std::move(title);
        message_ = std::move(message);
        action_ = std::move(action);
        alternative_ = std::move(alternative);
        accept_ = std::move(accept);
        alternate_ = std::move(alternate);
        translate();
    }
    void translate() {
        if (cancel_) cancel_->set_text(ui_text("Cancel"));
        // Reuse the original decision closures, including their pinned file
        // versions. present() does not dismiss or dispatch either action.
        auto *focused = is_visible() && window() ? window()->focused_widget() : nullptr;
        DialogPanel::present(render(title_), render(message_), render(action_), accept_, render(alternative_), alternate_);
        if (focused) focused->set_focus();
    }
};

inline void translate_controls(SzpontUI::Object &root) {
    if (auto *button = dynamic_cast<EditorButton *>(&root)) button->translate();
    if (auto *field = dynamic_cast<EditorField *>(&root)) field->translate();
    if (auto *dialog = dynamic_cast<EditorDialog *>(&root); dialog && dialog->is_visible()) dialog->translate();
    for (auto &child : root.children()) translate_controls(*child);
}

} // namespace SzpontEdit
