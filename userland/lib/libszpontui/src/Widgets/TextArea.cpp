#include <SzpontUI/Widgets/TextArea.hpp>
#include <SzpontUI/Widgets/Window.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <X11/keysym.h>
#include <algorithm>

namespace SzpontUI {

TextArea::TextArea() : Widget("TextArea") {
    set_focusable(true);
}

void TextArea::set_text(std::string contents) {
    if (contents.size() > max_bytes || !Utf8::valid(contents)) return;
    text_ = std::move(contents);
    ++edit_revision_;
    limited_ = false;
    undo_.clear();
    redo_.clear();
    cursor_ = anchor_ = first_row_ = first_column_ = 0;
    index_document();
    update();
    on_changed();
    on_cursor();
}

void TextArea::index_document() {
    // Rebuild both indexes for this revision before notifying observers.
    index_matches();
    lines_.assign(1, 0);
    for (size_t i = 0; i < text_.size(); ++i)
        if (text_[i] == '\n') lines_.push_back(i + 1);
}

size_t TextArea::line() const {
    return static_cast<size_t>(std::upper_bound(lines_.begin(), lines_.end(), cursor_) - lines_.begin() - 1);
}

size_t TextArea::line_end(size_t row) const {
    return row + 1 < lines_.size() ? lines_[row + 1] - 1 : text_.size();
}

size_t TextArea::col_from(size_t row, size_t pos) const {
    size_t column = 0;
    auto stop = std::min(pos, line_end(row));
    for (size_t i = lines_[row]; i < stop; i = Utf8::next(text_, i)) {
        column += text_[i] == '\t' ? 4 - column % 4 : 1;
    }
    return column;
}

size_t TextArea::column() const { return col_from(line(), cursor_); }

bool TextArea::set_cursor(size_t row, size_t column) {
    if (row >= lines_.size()) return false;
    const size_t position = at_column(row, column);
    if (position == line_end(row) && col_from(row, position) < column) return false;
    move(position, false);
    return true;
}

size_t TextArea::at_column(size_t row, size_t target) const {
    size_t column = 0, index = lines_[row], end = line_end(row);
    while (index < end && column < target) {
        size_t next = column + (text_[index] == '\t' ? 4 - column % 4 : 1);
        if (next > target) break;
        column = next;
        index = Utf8::next(text_, index);
    }
    return index;
}

int TextArea::line_height() const { return current_theme().mono_font().size() + ui_px(7); }

int TextArea::column_width() const {
    BitmapSurface dummy(1, 1);
    Painter painter(dummy);
    return std::max(1, painter.measure_text("M", current_theme().mono_font()).width);
}

size_t TextArea::visible_rows() const {
    return static_cast<size_t>(std::max(1, (height() - ui_px(14)) / line_height()));
}

void TextArea::reveal_cursor() {
    size_t row = line(), col = column();
    auto count = visible_rows();
    auto columns = static_cast<size_t>(std::max(1, (width() - ui_px(24)) / column_width()));
    if (row < first_row_) first_row_ = row;
    if (row >= first_row_ + count) first_row_ = row - count + 1;
    if (col < first_column_) first_column_ = col;
    if (col >= first_column_ + columns) first_column_ = col - columns + 1;
}

void TextArea::move(size_t position, bool extend) {
    cursor_ = std::min(text_.size(), position);
    if (!extend) anchor_ = cursor_;
    else if (!dragging_) publish_primary();
    reveal_cursor();
    update();
    on_cursor();
}

void TextArea::replace(size_t from, size_t to, std::string_view contents) {
    if (limited_) {
        // Keep the original search range independent of the highlighted hit.
        // Insertions at either boundary belong to the range, including redo.
        if (from < scope_start_)
            scope_start_ = to <= scope_start_ ? scope_start_ - (to - from) + contents.size() : from;
        if (from <= scope_end_)
            scope_end_ = std::max(scope_end_, to) - (to - from) + contents.size();
    }
    text_.replace(from, to - from, contents);
    ++edit_revision_;
    index_document();
    move(from + contents.size(), false);
    on_changed();
}

void TextArea::replace_selection(std::string_view contents) {
    auto from = std::min(anchor_, cursor_), to = std::max(anchor_, cursor_);
    if (from == to && contents.empty()) return;
    if (text_.size() - (to - from) + contents.size() > max_bytes || !Utf8::valid(contents)) return;
    if (undo_.size() == 120) undo_.erase(undo_.begin());
    undo_.push_back({from, text_.substr(from, to - from), std::string(contents)});
    size_t bytes = 0;
    for (auto i = undo_.rbegin(); i != undo_.rend(); ++i) {
        bytes += i->before.size() + i->after.size();
        if (bytes > max_bytes * 3 && i != undo_.rbegin()) {
            undo_.erase(undo_.begin(), i.base());
            break;
        }
    }
    redo_.clear();
    replace(from, to, undo_.back().after);
}

void TextArea::undo() {
    if (undo_.empty()) return;
    auto edit = std::move(undo_.back());
    undo_.pop_back();
    replace(edit.position, edit.position + edit.after.size(), edit.before);
    redo_.push_back(std::move(edit));
}

void TextArea::redo() {
    if (redo_.empty()) return;
    auto edit = std::move(redo_.back());
    redo_.pop_back();
    replace(edit.position, edit.position + edit.before.size(), edit.after);
    undo_.push_back(std::move(edit));
}

void TextArea::publish_primary() {
    if (anchor_ == cursor_ || !window()) return;
    auto start = std::min(anchor_, cursor_), end = std::max(anchor_, cursor_);
    X11Backend::instance().copy_text(window()->backend_handle(), text_.substr(start, end - start),
                                     X11Backend::Channel::Primary);
}

bool TextArea::copy() {
    if (anchor_ == cursor_ || !window()) return false;
    auto start = std::min(anchor_, cursor_), end = std::max(anchor_, cursor_);
    return X11Backend::instance().copy_text(window()->backend_handle(), text_.substr(start, end - start));
}

void TextArea::cut() {
    if (copy()) replace_selection({});
}

void TextArea::paste() {
    request_paste(false);
}

void TextArea::request_paste(bool primary) {
    if (!window() || !is_enabled()) return;
    set_focus();
    auto weak = weak_from_this();
    X11Backend::instance().paste_text(window()->backend_handle(), [weak, anchor = anchor_, cursor = cursor_, revision = edit_revision_](X11Backend::PasteResult contents) {
        auto area = std::dynamic_pointer_cast<TextArea>(weak.lock());
        if (contents && !contents->empty() && area && area->is_enabled() && area->is_focused() &&
            area->edit_revision_ == revision && area->anchor_ == anchor && area->cursor_ == cursor)
            area->replace_selection(*contents);
    }, this, primary ? X11Backend::Channel::Primary : X11Backend::Channel::Clipboard);
}

bool TextArea::find_next(std::string_view query) {
    set_search(query, true);
    return navigate_match(false);
}

// These case pairs preserve UTF-8 byte lengths, so offsets in a folded
// snapshot are also exact boundaries in the original document.
static void fold_search_text(std::string &text) {
    constexpr std::string_view upper = "ĄĆĘŁŃÓŚŹŻ", lower = "ąćęłńóśźż";
    for (size_t i = 0; i < text.size(); i = Utf8::next(text, i)) {
        if (text[i] >= 'A' && text[i] <= 'Z') text[i] += 'a' - 'A';
        else if (static_cast<unsigned char>(text[i]) >= 0xc0 &&
                 static_cast<unsigned char>(text[i]) < 0xe0) {
            auto pos = upper.find(std::string_view(text).substr(i, 2));
            if (pos != std::string_view::npos) {
                text[i] = lower[pos];
                text[i + 1] = lower[pos + 1];
            }
        }
    }
}

void TextArea::set_search(std::string_view query, bool match_case) {
    if (query == query_ && match_case == match_case_) return;
    query_ = query.size() <= max_bytes && Utf8::valid(query) ? std::string(query) : std::string();
    match_case_ = match_case;
    index_matches();
}

bool TextArea::limit_to_selection(bool enabled) {
    if (enabled && anchor_ == cursor_) return false;
    limited_ = enabled;
    scope_start_ = std::min(anchor_, cursor_);
    scope_end_ = std::max(anchor_, cursor_);
    index_matches();
    return true;
}

void TextArea::index_matches() {
    matches_.clear();
    const size_t start = limited_ ? scope_start_ : 0;
    const size_t end = limited_ ? scope_end_ : text_.size();
    if (query_.empty() || query_.size() > end - start) return;
    auto source = std::string_view(text_).substr(start, end - start);
    std::string folded, pattern = query_;
    if (!match_case_) {
        folded = source;
        fold_search_text(folded);
        fold_search_text(pattern);
        source = folded;
    }

    // Linear even for large pasted queries with long repeating prefixes.
    std::vector<uint32_t> prefix(pattern.size());
    for (size_t i = 1, n = 0; i < pattern.size(); ++i) {
        while (n && pattern[i] != pattern[n]) n = prefix[n - 1];
        if (pattern[i] == pattern[n]) ++n;
        prefix[i] = n;
    }
    for (size_t i = 0, n = 0; i < source.size(); ++i) {
        while (n && source[i] != pattern[n]) n = prefix[n - 1];
        if (source[i] == pattern[n]) ++n;
        if (n == pattern.size()) {
            matches_.push_back(start + i + 1 - n);
            n = 0; // Non-overlapping, identical for navigation and replacement.
        }
    }
}

size_t TextArea::current_match() const {
    const auto start = std::min(anchor_, cursor_);
    if (std::max(anchor_, cursor_) - start != query_.size()) return 0;
    auto it = std::lower_bound(matches_.begin(), matches_.end(), start);
    return it != matches_.end() && *it == start ? it - matches_.begin() + 1 : 0;
}

bool TextArea::navigate_match(bool backwards) {
    if (matches_.empty()) return false;
    const auto position = backwards ? std::min(anchor_, cursor_) : std::max(anchor_, cursor_);
    auto it = std::lower_bound(matches_.begin(), matches_.end(), position);
    if (backwards) {
        if (it == matches_.begin()) it = matches_.end();
        --it;
    } else if (it == matches_.end()) it = matches_.begin();
    anchor_ = *it;
    move(anchor_ + query_.size(), true);
    return true;
}

size_t TextArea::replace_matches(std::string_view replacement, bool all) {
    if (matches_.empty()) return 0;
    const auto current = current_match();
    if (!all && !current) return 0;
    const size_t first = all ? 0 : current - 1;
    const size_t count = all ? matches_.size() : 1;
    const size_t retained = text_.size() - count * query_.size();
    if (replacement.size() > (max_bytes - retained) / count || !Utf8::valid(replacement))
        return std::string::npos;

    // Assemble one contiguous history edit from the original offsets only.
    const size_t start = matches_[first], end = matches_[first + count - 1] + query_.size();
    std::string result;
    result.reserve(end - start - count * query_.size() + count * replacement.size());
    size_t copied = start;
    for (size_t i = first; i < first + count; ++i) {
        result.append(text_, copied, matches_[i] - copied);
        result.append(replacement);
        copied = matches_[i] + query_.size();
    }
    const bool changed = std::string_view(text_).substr(start, end - start) != result;
    if (changed) {
        anchor_ = start;
        cursor_ = end;
        replace_selection(result);
    }
    // Don't wrap onto a hit inside the just-inserted text when it is the
    // only remaining source of matches. Explicit navigation can still find it.
    if (!all && !matches_.empty() && (!changed || matches_.back() >= cursor_ ||
                                     matches_.front() + query_.size() <= start))
        navigate_match(false);
    return count;
}

void TextArea::on_paint(Painter &painter) {
    auto &theme = current_theme();
    Rect area{0, 0, width(), height()};
    auto inner = area.shrunk_by({ui_px(7), ui_px(9)});
    if (inner.width <= 0 || inner.height <= 0) return;
    const int row_height = line_height(), char_width = column_width();
    const auto terminal_font = theme.mono_font();
    const size_t last_col = first_column_ + std::max(1, inner.width / char_width + 1);
    auto sel_start = std::min(cursor_, anchor_), sel_end = std::max(cursor_, anchor_);
    painter.fill_rounded_rect(area, theme.corner_radius_input(), theme.control_bg());
    painter.push_clip(inner);
    for (size_t row = first_row_, y = 0; row < lines_.size() && y < static_cast<size_t>(inner.height);
         ++row, y += row_height) {
        auto start = at_column(row, first_column_), end = at_column(row, last_col);
        size_t visual_start = col_from(row, start), column = visual_start;
        std::string visible;
        for (auto i = start; i < end;) {
            auto next = Utf8::next(text_, i);
            if (text_[i] == '\t') {
                size_t spaces = 4 - column % 4;
                visible.append(spaces, ' ');
                column += spaces;
            } else if (text_[i] == '\r') {
                visible += ' ';
                ++column;
            } else {
                visible.append(text_, i, next - i);
                ++column;
            }
            i = next;
        }
        int text_x = inner.x + (static_cast<int>(visual_start) - static_cast<int>(first_column_)) * char_width;
        Rect row_rect{text_x, inner.y + static_cast<int>(y), inner.width + ui_px(24), row_height};
        if (sel_start < sel_end && sel_end > start && sel_start <= end) {
            size_t a = sel_start <= start ? visual_start : col_from(row, sel_start);
            size_t b = sel_end > end ? column + 1 : col_from(row, sel_end);
            painter.fill_rect({text_x + static_cast<int>(a - visual_start) * char_width, row_rect.y,
                               static_cast<int>(b - a) * char_width, row_height}, theme.surface_active());
        }
        painter.draw_text(row_rect, visible, terminal_font, theme.text_primary());
        if (is_focused() && cursor_ >= lines_[row] && cursor_ <= line_end(row) && cursor_ >= start && cursor_ <= end) {
            auto caret = col_from(row, cursor_);
            painter.fill_rect({text_x + static_cast<int>(caret - visual_start) * char_width,
                               row_rect.y + ui_px(2), ui_px(2), row_height - ui_px(4)}, theme.accent());
        }
    }
    painter.pop_clip();
    painter.draw_rounded_rect(area, theme.corner_radius_input(), is_focused() ? theme.accent() : theme.control_border(),
                              is_focused() ? ui_px(2) : 1);
}

size_t TextArea::hit(Point point) const {
    size_t row = std::min(lines_.size() - 1, first_row_ + std::max(0, point.y - ui_px(7)) / line_height());
    int pitch = column_width();
    size_t col = first_column_ + std::max(0, point.x - ui_px(9) + pitch / 2) / pitch;
    return at_column(row, col);
}

void TextArea::on_mouse_down(MouseEvent &event) {
    if (event.button() == MouseButton::Middle) {
        dragging_ = false;
        move(hit(event.pos()), false);
        request_paste(true);
        event.accept();
        return;
    }
    if (event.button() != MouseButton::Left) return;
    set_focus();
    dragging_ = true;
    move(hit(event.pos()), event.modifiers().shift);
}

void TextArea::on_mouse_move(MouseEvent &event) {
    if (dragging_) move(hit(event.pos()), true);
}

void TextArea::on_mouse_up(MouseEvent &event) {
    if (!dragging_ || event.button() != MouseButton::Left) return;
    dragging_ = false;
    publish_primary();
}

void TextArea::on_focus_out(Event &) {
    dragging_ = false;
    X11Backend::instance().cancel_pastes(this);
}

void TextArea::on_mouse_wheel(MouseEvent &event) {
    long first = static_cast<long>(first_row_) + event.wheel() * 3;
    long limit = static_cast<long>(lines_.size()) - static_cast<long>(visible_rows());
    first_row_ = static_cast<size_t>(std::clamp(first, 0L, std::max(0L, limit)));
    event.accept();
    update();
}

void TextArea::on_key_down(KeyEvent &event) {
    const auto key = event.keysym();
    const bool ctrl = event.modifiers().ctrl, shift = event.modifiers().shift;
    if (ctrl) {
        switch (key) {
            case XK_a: case XK_A: anchor_ = 0; move(text_.size(), true); break;
            case XK_c: case XK_C: copy(); break;
            case XK_x: case XK_X: cut(); break;
            case XK_v: case XK_V: paste(); break;
            case XK_z: case XK_Z: if (shift) redo(); else undo(); break;
            case XK_y: case XK_Y: redo(); break;
            case XK_Home: move(0, shift); break;
            case XK_End: move(text_.size(), shift); break;
            default: return;
        }
    } else {
        const size_t row = line();
        switch (key) {
            case XK_Left: move(!shift && cursor_ != anchor_ ? std::min(cursor_, anchor_) :
                               Utf8::previous(text_, cursor_), shift); break;
            case XK_Right: move(!shift && cursor_ != anchor_ ? std::max(cursor_, anchor_) :
                                Utf8::next(text_, cursor_), shift); break;
            case XK_Up: move(at_column(row ? row - 1 : 0, column()), shift); break;
            case XK_Down: move(at_column(std::min(row + 1, lines_.size() - 1), column()), shift); break;
            case XK_Page_Up: move(at_column(row > visible_rows() ? row - visible_rows() : 0, column()), shift); break;
            case XK_Page_Down: move(at_column(std::min(row + visible_rows(), lines_.size() - 1), column()), shift); break;
            case XK_Home: move(lines_[row], shift); break;
            case XK_End: move(line_end(row), shift); break;
            case XK_BackSpace:
                if (anchor_ == cursor_) anchor_ = Utf8::previous(text_, cursor_);
                replace_selection({});
                break;
            case XK_Delete:
                if (anchor_ == cursor_) anchor_ = Utf8::next(text_, cursor_);
                replace_selection({});
                break;
            case XK_Return: case XK_KP_Enter: replace_selection("\n"); break;
            default:
                if (event.text().empty() || static_cast<unsigned char>(event.text().front()) < 32 ||
                    event.text().front() == 127 || event.modifiers().meta) return;
                replace_selection(event.text());
                break;
        }
    }
    event.accept();
}

} // namespace SzpontUI
