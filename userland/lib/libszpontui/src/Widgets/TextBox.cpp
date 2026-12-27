#include <SzpontUI/Widgets/TextBox.hpp>
#include <SzpontUI/Widgets/Window.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Font/TextShaper.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <X11/keysym.h>
#include <hb.h>

namespace SzpontUI {

static constexpr size_t max_text_bytes = 4096;
static constexpr size_t max_edits = 64;

bool Utf8::unicode_grapheme_boundary(std::string_view text, size_t pos) {
    size_t left = previous(text, pos);
    const auto before = StringUtils::decode_utf8(text, left);
    const auto after = StringUtils::decode_utf8(text, pos);
    // Keep hard line breaks and tab stops independent even next to a joiner.
    auto control = [](uint32_t cp) {
        return cp < 0x20 || (cp >= 0x7f && cp <= 0x9f) || cp == 0x2028 || cp == 0x2029;
    };
    if (control(before) || control(after)) return true;
    if (after == 0x200d || after == 0x200c || (after >= 0x1f3fb && after <= 0x1f3ff) ||
        (after >= 0xe0020 && after <= 0xe007f)) return false;
    if (after < 128) return before != 0x200d || after == ' ';
    // All three mark categories, including BMP and supplementary variation selectors.
    auto category = hb_unicode_general_category(hb_unicode_funcs_get_default(), after);
    if (category >= HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK &&
        category <= HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK) return false;
    return before != 0x200d || category == HB_UNICODE_GENERAL_CATEGORY_SPACE_SEPARATOR;
}

Utf8::WordClass Utf8::unicode_class(std::string_view text, size_t pos) {
    auto cp = StringUtils::decode_utf8(text, pos);
    auto category = hb_unicode_general_category(hb_unicode_funcs_get_default(), cp);
    if (category == HB_UNICODE_GENERAL_CATEGORY_LINE_SEPARATOR ||
        category == HB_UNICODE_GENERAL_CATEGORY_PARAGRAPH_SEPARATOR || cp == 0x85) return WordClass::Break;
    if (category == HB_UNICODE_GENERAL_CATEGORY_SPACE_SEPARATOR) return WordClass::Space;
    if (category >= HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK &&
        category <= HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK) return WordClass::Mark;
    // HarfBuzz groups letters, marks, numbers and connectors consecutively.
    if (category >= HB_UNICODE_GENERAL_CATEGORY_LOWERCASE_LETTER &&
        category <= HB_UNICODE_GENERAL_CATEGORY_CONNECT_PUNCTUATION) return WordClass::Word;
    return WordClass::Punctuation;
}

TextBox::TextBox(std::string text) : Widget("TextBox"), text_(std::move(text)) {
    set_focusable(true);
    anchor_ = cursor_pos_ = text_.size();
}

void TextBox::set_text(std::string text) {
    reset_history();
    if (is_password_) std::fill(text_.begin(), text_.end(), '\0');
    text_ = std::move(text);
    anchor_ = cursor_pos_ = text_.size();
    update();
}

void TextBox::set_placeholder(std::string ph) {
    placeholder_ = std::move(ph);
    update();
}

void TextBox::set_password(bool password) {
    if (password == is_password_) return;
    reset_history();
    is_password_ = password;
    update();
}

Size TextBox::measure(Size) {
    return Size{ui_px(160), ThemeManager::instance().control_height()};
}

void TextBox::on_paint(Painter &painter) {
    auto &theme = current_theme();
    const Rect bounds{0, 0, width(), height()};
    int radius = theme.corner_radius_input();
    painter.fill_rounded_rect(bounds, radius, theme.control_bg());
    painter.draw_rounded_rect(bounds, radius, is_focused() ? theme.accent() : theme.control_border(),
                              is_focused() ? ui_px(2) : 1);
    auto font = theme.default_font();
    Rect area = bounds.shrunk_by(Insets{0, ui_px(9)});
    if (text_.empty() && !placeholder_.empty()) {
        painter.draw_text(area, placeholder_, font, theme.text_muted());
        return;
    }
    std::string masked;
    size_t cursor = cursor_pos_, anchor = anchor_;
    if (is_password_) {
        for (size_t i = 0; i < text_.size(); i = Utf8::next_grapheme(text_, i)) {
            if (i == cursor_pos_) cursor = masked.size();
            if (i == anchor_) anchor = masked.size();
            masked += '*';
        }
        if (cursor_pos_ == text_.size()) cursor = masked.size();
        if (anchor_ == text_.size()) anchor = masked.size();
    }
    std::string_view display = is_password_ ? std::string_view(masked) : std::string_view(text_);
    int cursor_x = painter.measure_text(display.substr(0, cursor), font).width;
    int offset = scroll_x_ = std::max(0, cursor_x - area.width + ui_px(3));
    painter.push_clip(area);
    if (anchor != cursor && is_focused()) {
        int anchor_x = painter.measure_text(display.substr(0, anchor), font).width;
        painter.fill_rect({area.x - offset + std::min(anchor_x, cursor_x), ui_px(5),
                           std::max(anchor_x, cursor_x) - std::min(anchor_x, cursor_x), height() - ui_px(10)},
                          theme.surface_active());
    }
    painter.draw_text({area.x - offset, 0, area.width + offset, area.height}, display, font, theme.text_primary());
    if (is_focused() && cursor_visible_) {
        int bar = ui_px(18);
        painter.fill_rect({area.x + cursor_x - offset, (height() - bar) / 2, ui_px(2), bar}, theme.accent());
    }
    painter.pop_clip();
}

size_t TextBox::hit(int x) const {
    x += scroll_x_ - ui_px(9);
    if (x <= 0 || text_.empty()) return 0;
    const auto font = current_theme().default_font();
    if (is_password_) {
        int pitch = std::max(1, TextShaper::shape_text("*", font).total_width);
        size_t pos = 0;
        for (int n = (x + pitch / 2) / pitch; n && pos < text_.size(); --n)
            pos = Utf8::next_grapheme(text_, pos);
        return pos;
    }
    const auto run = TextShaper::shape_text(text_, font);
    int advance = 0;
    // A single editing cell may span several glyphs and even several
    // HarfBuzz clusters when the font lacks a joined emoji glyph.
    for (size_t i = 0; i < run.glyphs.size();) {
        size_t start = run.glyphs[i].cluster;
        if (!Utf8::grapheme_boundary(text_, start)) start = Utf8::previous_grapheme(text_, start);
        const size_t end = Utf8::next_grapheme(text_, start);
        int width = 0;
        do {
            width += run.glyphs[i++].x_advance;
        } while (i < run.glyphs.size() && run.glyphs[i].cluster >= start && run.glyphs[i].cluster < end);
        if (x < advance + (words_.active ? width : (width + 1) / 2)) return start;
        advance += width;
    }
    return text_.size();
}

void TextBox::on_mouse_down(MouseEvent &event) {
    bool middle = event.button() == MouseButton::Middle;
    if (!is_enabled() || (middle && is_password_) || (!middle && event.button() != MouseButton::Left)) return;
    set_focus();
    typing_ = false;
    dragging_ = !middle;
    if (middle || event.modifiers().shift) words_ = {};
    else words_.press(event.x(), event.y(), ui_px(5));
    if (words_.active && is_password_) {
        anchor_ = 0;
        cursor_pos_ = text_.size();
    } else if (words_.active) {
        words_.select(text_, hit(event.x()), anchor_, cursor_pos_);
    } else {
        cursor_pos_ = hit(event.x());
        if (middle || !event.modifiers().shift) anchor_ = cursor_pos_;
    }
    if (middle) request_paste(true);
    event.accept();
    update();
}

void TextBox::on_mouse_move(MouseEvent &event) {
    if (!dragging_) return;
    typing_ = false;
    if (words_.active) {
        if (!is_password_) words_.select(text_, hit(event.x()), anchor_, cursor_pos_);
    } else cursor_pos_ = hit(event.x());
    update();
}

void TextBox::on_mouse_up(MouseEvent &event) {
    if (!dragging_ || event.button() != MouseButton::Left) return;
    dragging_ = false;
    if (anchor_ != cursor_pos_) words_ = {};
    publish_primary();
}

void TextBox::publish_primary() {
    if (is_password_ || anchor_ == cursor_pos_ || !window()) return;
    auto start = std::min(anchor_, cursor_pos_);
    X11Backend::instance().copy_text(window()->backend_handle(),
        text_.substr(start, std::max(anchor_, cursor_pos_) - start), X11Backend::Channel::Primary);
}

void TextBox::request_paste(bool primary) {
    if (is_password_ || !window()) return;
    typing_ = false;
    ++edit_revision_;
    X11Backend::instance().paste_text(window()->backend_handle(),
        [weak = weak_from_this(), anchor = anchor_, cursor = cursor_pos_, revision = edit_revision_](X11Backend::PasteResult text) {
            auto self = std::dynamic_pointer_cast<TextBox>(weak.lock());
            if (text && !text->empty() && self && self->is_enabled() && self->is_focused() && !self->is_password_ &&
                self->edit_revision_ == revision && self->anchor_ == anchor && self->cursor_pos_ == cursor)
                self->insert(*text);
        }, this, primary ? X11Backend::Channel::Primary : X11Backend::Channel::Clipboard);
}

void TextBox::reset_history() {
    words_ = {};
    dragging_ = false;
    history_.clear();
    applied_ = 0;
    typing_ = false;
    ++edit_revision_;
}

void TextBox::replay(bool redo) {
    typing_ = false;
    if (is_password_ || (redo ? applied_ == history_.size() : applied_ == 0)) return;
    const Edit &edit = history_[redo ? applied_++ : --applied_];
    if (redo) {
        text_.replace(edit.start, edit.removed.size(), edit.inserted);
        anchor_ = cursor_pos_ = Utf8::grapheme_ceil(text_, edit.start + edit.inserted.size());
    } else {
        text_.replace(edit.start, edit.inserted.size(), edit.removed);
        anchor_ = edit.anchor;
        cursor_pos_ = edit.cursor;
        publish_primary();
    }
    text_changed();
}

void TextBox::insert(std::string_view text, bool typing) {
    replace(std::min(anchor_, cursor_pos_), std::max(anchor_, cursor_pos_), text, typing);
}

void TextBox::replace(size_t start, size_t end, std::string_view text, bool typing) {
    size_t removed = end - start;
    if (!Utf8::valid(text) || text.find_first_of("\r\n\t") != std::string_view::npos ||
        (!text.empty() && text_.size() - removed + text.size() > max_text_bytes)) return;
    if (is_password_) {
        std::fill(text_.begin() + start, text_.begin() + end, '\0');
    } else if (removed > max_text_bytes) {
        // set_text can supply a value larger than the interactive input limit.
        reset_history();
    } else {
        history_.resize(applied_);
        typing = typing && !removed;
        if (typing && typing_ && applied_ &&
            history_.back().start + history_.back().inserted.size() == start) {
            history_.back().inserted.append(text);
        } else {
            if (history_.size() == max_edits) history_.erase(history_.begin());
            history_.push_back({start, anchor_, cursor_pos_, text_.substr(start, removed), std::string(text)});
        }
        applied_ = history_.size();
        typing_ = typing;
    }
    text_.replace(start, removed, text);
    anchor_ = cursor_pos_ = Utf8::grapheme_ceil(text_, start + text.size());
    text_changed();
}

void TextBox::text_changed() {
    words_ = {};
    dragging_ = false;
    ++edit_revision_;
    on_text_changed(text_);
    update();
}

void TextBox::on_key_down(KeyEvent &event) {
    if (!is_enabled()) return;
    auto key = event.keysym();
    const bool ctrl = event.modifiers().ctrl;
    const bool shift = event.modifiers().shift;
    if (ctrl && key != XK_Left && key != XK_Right && key != XK_BackSpace && key != XK_Delete) {
        typing_ = false;
        if (key == XK_z || key == XK_Z || key == XK_y || key == XK_Y) {
            replay(shift || key == XK_y || key == XK_Y);
        } else if (key == XK_a || key == XK_A) {
            anchor_ = 0;
            cursor_pos_ = text_.size();
            publish_primary();
        } else if (!is_password_ && (key == XK_c || key == XK_C || key == XK_x || key == XK_X)) {
            if (anchor_ != cursor_pos_ && window()) {
                auto start = std::min(anchor_, cursor_pos_);
                bool copied = X11Backend::instance().copy_text(window()->backend_handle(),
                    text_.substr(start, std::max(anchor_, cursor_pos_) - start));
                if (copied && (key == XK_x || key == XK_X)) insert({});
            }
        } else if (!is_password_ && (key == XK_v || key == XK_V) && window()) {
            request_paste(false);
        } else return;
        event.accept();
        update();
        return;
    }

    auto move = [&](size_t position) {
        typing_ = false;
        cursor_pos_ = position;
        if (!shift) anchor_ = position;
        else publish_primary();
    };
    auto step = [&](bool backward) {
        if (ctrl) return Utf8::word_boundary(text_, cursor_pos_, backward);
        return Utf8::character_step(text_, cursor_pos_, backward);
    };
    switch (key) {
        case XK_BackSpace:
        case XK_Delete: {
            typing_ = false;
            size_t other = anchor_ != cursor_pos_ ? anchor_ : step(key == XK_BackSpace);
            if (other != cursor_pos_) replace(std::min(other, cursor_pos_), std::max(other, cursor_pos_), {});
            break;
        }
        case XK_Left: move(!ctrl && !shift && anchor_ != cursor_pos_ ? std::min(anchor_, cursor_pos_) : step(true)); break;
        case XK_Right: move(!ctrl && !shift && anchor_ != cursor_pos_ ? std::max(anchor_, cursor_pos_) : step(false)); break;
        case XK_Home: move(0); break;
        case XK_End: move(text_.size()); break;
        case XK_Return:
        case XK_KP_Enter: typing_ = false; on_return_pressed(text_); break;
        default:
            if (event.text().empty() || static_cast<unsigned char>(event.text().front()) < 32 ||
                event.text().front() == 127 || event.modifiers().meta) return;
            insert(event.text(), true);
            break;
    }
    event.accept();
    update();
}

void TextBox::on_focus_in(Event &) {
    cursor_visible_ = true;
    update();
}

void TextBox::on_focus_out(Event &) {
    words_ = {};
    typing_ = false;
    ++edit_revision_;
    dragging_ = false;
    X11Backend::instance().cancel_pastes(this);
    cursor_visible_ = false;
    update();
}

} // namespace SzpontUI
