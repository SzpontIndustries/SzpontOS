#include <SzpontUI/Widgets/TextArea.hpp>
#include <SzpontUI/Widgets/Window.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include "TextAreaInvisibles.hpp"
#include <X11/keysym.h>
#include <algorithm>
#include <cstdlib>
#include <unordered_set>

namespace SzpontUI {

using Invisible = TextAreaInvisibles::Kind;

TextArea::TextArea() : Widget("TextArea") {
    set_focusable(true);
    set_indent_mode(IndentMode::Tabs);
}

TextArea::~TextArea() {
    drag_timer_.stop();
}

void TextArea::cancel_drag() {
    drag_timer_.stop();
    dragging_ = false;
    dragging_lines_ = false;
    words_ = {};
}

void TextArea::set_indent_mode(IndentMode mode, size_t spaces, bool auto_indent) {
    indent_mode_ = mode;
    indent_spaces_ = std::clamp<size_t>(spaces, 1, 16);
    auto_indent_ = mode != IndentMode::Disabled && auto_indent;
    set_wants_tab(mode != IndentMode::Disabled);
}

void TextArea::set_text(std::string contents) {
    if (contents.size() > max_bytes || !Utf8::valid(contents)) return;
    text_ = std::move(contents);
    cancel_drag();
    ++edit_revision_;
    limited_ = false;
    undo_.clear();
    redo_.clear();
    cursor_ = anchor_ = first_row_ = first_column_ = 0;
    upstream_ = false;
    preferred_column_ = std::string::npos;
    index_matches();
    lines_.assign(1, 0);
    for (size_t i = 0; i < text_.size(); ++i)
        if (text_[i] == '\n') lines_.push_back(i + 1);
    wrapped_.clear();
    ensure_layout();
    update();
    on_changed();
    on_cursor();
}

static size_t row_at(const std::vector<size_t> &starts, size_t position) {
    return std::upper_bound(starts.begin(), starts.end(), position) - starts.begin() - 1;
}

static size_t advance_column(char c, size_t column) {
    return column + (c == '\t' ? 4 - column % 4 : 1);
}

void TextArea::set_word_wrap(bool enabled) {
    if (enabled == wrap_) return;
    cancel_drag();
    first_row_ = row_at(lines_, rows()[first_row_]);
    wrap_ = enabled;
    wrapped_.clear();
    upstream_ = false;
    preferred_column_ = std::string::npos;
    ensure_layout();
    reveal_cursor();
    update();
}

void TextArea::set_line_numbers(bool enabled) {
    if (enabled == line_numbers_) return;
    cancel_drag();
    line_numbers_ = enabled;
    // Reflow around the old top byte without moving the logical selection.
    ensure_layout();
    update();
}

void TextArea::set_show_invisibles(bool enabled) {
    if (show_invisibles_ == enabled) return;
    show_invisibles_ = enabled;
    update();
}

bool TextArea::navigate_invisible(bool backwards) {
    const size_t origin = backwards ? std::min(anchor_, cursor_) : std::max(anchor_, cursor_);
    size_t pos = origin;
    for (size_t scanned = 0; scanned < text_.size();) {
        if (backwards) pos = Utf8::previous(text_, pos ? pos : text_.size());
        else if (pos == text_.size()) pos = 0;
        size_t end = pos;
        const auto kind = TextAreaInvisibles::classify(StringUtils::decode_utf8(text_, end));
        if (TextAreaInvisibles::problem(kind)) {
            anchor_ = pos;
            move(end, true, true);
            return true;
        }
        scanned += end - pos;
        if (!backwards) pos = end;
    }
    return false;
}

static size_t cluster_start(std::string_view text, size_t pos) {
    return Utf8::grapheme_boundary(text, pos) ? pos : Utf8::previous_grapheme(text, pos);
}

static bool invisible_selection(std::string_view text, size_t anchor, size_t cursor) {
    if (anchor >= cursor || cursor > text.size() || Utf8::continuation(text[anchor])) return false;
    auto kind = TextAreaInvisibles::classify(StringUtils::decode_utf8(text, anchor));
    return anchor == cursor && TextAreaInvisibles::problem(kind);
}

int TextArea::gutter_width(int pitch) const {
    if (!line_numbers_) return 0;
    int digits = 1;
    for (size_t n = lines_.size(); n >= 10; n /= 10) ++digits;
    const int gutter = std::max(2, digits) * pitch + ui_px(14);
    return width() >= 2 * ui_px(9) + gutter + pitch + ui_px(2) ? gutter : 0;
}

size_t TextArea::next_row(size_t start) const {
    size_t column = 0, boundary = start;
    for (size_t i = start; i < text_.size();) {
        const char c = text_[i];
        if (c == '\n') return i + 1;
        column = advance_column(c, column);
        // Even a tab wider than the viewport must consume one character.
        if (column > wrap_columns_ && i != start)
            return boundary > start ? boundary : i;
        i = Utf8::next_grapheme(text_, i);
        if (c == ' ' || c == '\t' || c == '-') boundary = i;
    }
    return text_.size() + 1;
}

void TextArea::ensure_layout() {
    const int pitch = column_width();
    const size_t columns = std::max(1, (width() - 2 * ui_px(9) - gutter_width(pitch) - ui_px(2)) / pitch);
    const size_t page = visible_rows();
    if (columns == wrap_columns_ && page == page_rows_ && (!wrap_ || !wrapped_.empty())) return;
    const auto &old = wrapped_.empty() ? lines_ : wrapped_;
    const size_t top = old[first_row_], caret = wrapped_.empty() ? line() : cursor_row();
    const bool tracking = caret >= first_row_ && caret < first_row_ + page_rows_;
    if (wrap_ && (wrapped_.empty() || columns != wrap_columns_)) {
        wrap_columns_ = columns;
        wrapped_.clear();
        for (size_t i = 0; i <= text_.size(); i = next_row(i)) wrapped_.push_back(i);
        first_row_ = row_at(wrapped_, top);
        first_column_ = 0;
        preferred_column_ = std::string::npos;
    }
    wrap_columns_ = columns;
    page_rows_ = page;
    first_row_ = std::min(first_row_, rows().size() > page ? rows().size() - page : 0);
    if (tracking) reveal_cursor();
}

// Replace only changed starts, translating the untouched suffix by the byte delta.
static void splice_starts(std::vector<size_t> &starts, size_t first, size_t last,
                          const std::vector<size_t> &added, size_t removed, size_t inserted) {
    if (removed != inserted)
        for (size_t i = last; i < starts.size(); ++i) starts[i] = starts[i] - removed + inserted;
    if (last - first == added.size()) {
        std::copy(added.begin(), added.end(), starts.begin() + first);
    } else {
        starts.erase(starts.begin() + first, starts.begin() + last);
        starts.insert(starts.begin() + first, added.begin(), added.end());
    }
}

void TextArea::reflow_edit(size_t from, size_t to, size_t inserted) {
    std::vector<size_t> added;
    for (size_t i = from; i < from + inserted; ++i)
        if (text_[i] == '\n') added.push_back(i + 1);
    splice_starts(lines_, row_at(lines_, from) + 1, row_at(lines_, to) + 1, added, to - from, inserted);
    if (!wrap_) return;

    // A word break can depend on the first overflowing character, even
    // when that character ended up two short rows beyond the break.
    size_t lookback = Utf8::grapheme_boundary(text_, from) ? from : Utf8::previous_grapheme(text_, from);
    for (size_t n = 0; n < wrap_columns_ && lookback && text_[lookback - 1] != '\n'; ++n)
        lookback = Utf8::previous_grapheme(text_, lookback);
    size_t first = row_at(wrapped_, lookback);
    size_t last = row_at(wrapped_, to) + 1;
    added.clear();
    for (size_t i = next_row(wrapped_[first]); ; i = next_row(i)) {
        while (last < wrapped_.size() && wrapped_[last] - (to - from) + inserted < i) ++last;
        if (i > text_.size() || (last < wrapped_.size() && wrapped_[last] - (to - from) + inserted == i)) break;
        added.push_back(i);
    }
    splice_starts(wrapped_, first + 1, last, added, to - from, inserted);
}

size_t TextArea::line() const {
    return row_at(lines_, cursor_);
}

size_t TextArea::cursor_row() const {
    size_t row = row_at(rows(), cursor_);
    return upstream_ && row && row_end(row - 1) == cursor_ ? row - 1 : row;
}

size_t TextArea::row_end(size_t row) const {
    if (row + 1 == rows().size()) return text_.size();
    size_t next = rows()[row + 1];
    return next - (text_[next - 1] == '\n');
}

size_t TextArea::line_end(size_t row) const {
    return row + 1 < lines_.size() ? lines_[row + 1] - 1 : text_.size();
}

size_t TextArea::col_from(size_t start, size_t pos) const {
    size_t column = 0;
    for (size_t i = start; i < pos; i = Utf8::next_grapheme(text_, i))
        column = advance_column(text_[i], column);
    return column;
}

size_t TextArea::column() const { return col_from(lines_[line()], cursor_); }

TextArea::ViewState TextArea::view_state() {
    ensure_layout();
    return {anchor_, cursor_, rows()[first_row_], first_column_, upstream_};
}

bool TextArea::restore_view(const ViewState &state) {
    if (!Utf8::grapheme_boundary(text_, state.top)) return false;
    if ((!Utf8::grapheme_boundary(text_, state.anchor) || !Utf8::grapheme_boundary(text_, state.cursor)) &&
        !invisible_selection(text_, state.anchor, state.cursor)) return false;
    cancel_drag();
    ensure_layout();
    anchor_ = state.anchor;
    cursor_ = state.cursor;
    upstream_ = state.upstream;
    preferred_column_ = std::string::npos;
    first_row_ = row_at(rows(), state.top);
    first_column_ = wrap_ ? 0 : std::min(state.first_column, text_.size() * advance_column('\t', 0));
    if (anchor_ != cursor_) publish_primary();
    update();
    on_cursor();
    return true;
}

bool TextArea::set_cursor(size_t row, size_t column) {
    if (row >= lines_.size()) return false;
    const size_t position = at_column(lines_[row], line_end(row), column);
    if (position == line_end(row) && col_from(lines_[row], position) < column) return false;
    move(position, false);
    return true;
}

size_t TextArea::at_column(size_t index, size_t end, size_t target) const {
    size_t column = 0;
    while (index < end && column < target) {
        size_t next = advance_column(text_[index], column);
        if (next > target) break;
        column = next;
        index = Utf8::next_grapheme(text_, index);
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
    return static_cast<size_t>(std::max(1, (height() - 2 * ui_px(7)) / line_height()));
}

void TextArea::reveal_cursor() {
    size_t row = cursor_row();
    auto count = page_rows_;
    if (row < first_row_) first_row_ = row;
    if (row >= first_row_ + count) first_row_ = row - count + 1;
    if (wrap_) {
        first_column_ = 0;
        if (anchor_ < cursor_ && current_match()) {
            size_t start = row_at(rows(), anchor_);
            if (row - start < count) first_row_ = std::min(first_row_, start);
        }
        return;
    }
    auto col = column();
    if (col < first_column_) first_column_ = col;
    if (col > first_column_ + wrap_columns_) first_column_ = col - wrap_columns_;
    // When stepping back across the left edge, revealing only the trailing
    // caret would leave the entire selected marker off screen.
    if (invisible_selection(text_, anchor_, cursor_)) {
        const size_t span = text_[anchor_] == '\t' ? std::min<size_t>(4, wrap_columns_) : 1;
        first_column_ = std::min(first_column_, col - std::min(col, span));
    }
}

void TextArea::move(size_t position, bool extend, bool upstream, bool pointer) {
    if (!pointer && dragging_) cancel_drag();
    cursor_ = std::min(text_.size(), position);
    // A diagnostic selection can be inside a cluster. Resume ordinary
    // grapheme selection when extending it with the keyboard or mouse.
    if (extend && !Utf8::grapheme_boundary(text_, anchor_) &&
        !invisible_selection(text_, anchor_, cursor_))
        anchor_ = cursor_ < anchor_ ? Utf8::grapheme_ceil(text_, anchor_) : cluster_start(text_, anchor_);
    upstream_ = upstream;
    preferred_column_ = std::string::npos;
    if (!extend) anchor_ = cursor_;
    else if (!dragging_) publish_primary();
    ensure_layout();
    // Word selection may extend far beyond the pointer's visual row.
    // During capture only the drag timer should advance the viewport.
    if (!dragging_) reveal_cursor();
    update();
    on_cursor();
}

// Match logical lines and clamp positions inside a removed prefix to the new
// line start. For equal-width case edits this preserves every byte offset.
static size_t indent_offset(size_t pos, size_t from, std::string_view before,
                            std::string_view after, bool left_bias) {
    if (pos < from) return pos;
    if (pos > from + before.size()) return pos - before.size() + after.size();
    size_t old_start = 0, new_start = 0;
    for (;;) {
        const size_t old_end = std::min(before.find('\n', old_start), before.size());
        const size_t new_end = std::min(after.find('\n', new_start), after.size());
        if (pos - from <= old_end) {
            if (left_bias && pos == from + old_start) return from + new_start;
            const size_t tail = old_end - (pos - from);
            return from + new_end - std::min(tail, new_end - new_start);
        }
        old_start = old_end + 1;
        new_start = new_end + 1;
    }
}

void TextArea::apply(Edit &edit, Direction direction, std::string_view input,
                     const Match *matches, size_t count) {
    const bool reverse = direction == Direction::Undo;
    const auto &before = reverse ? edit.after : edit.before;
    const auto &contents = reverse ? edit.before : edit.after;
    const size_t from = edit.position, to = from + before.size();
    const Selection selection = reverse ? edit.original : edit.result;
    cancel_drag();
    on_edit({direction, from, row_at(lines_, from), before, contents, edit.metadata,
             edit.metadata_only, edit.line_indent, input, matches, count});
    ++edit_revision_;
    if (edit.metadata_only) {
        on_changed();
        return;
    }
    if (limited_) {
        // Save the inverse range even when deletion collapses its endpoints.
        // A newly chosen search scope must instead follow the current edit.
        const size_t start = scope_start_, end = scope_end_;
        if (edit.scope_revision == scope_revision_) {
            scope_start_ = edit.scope_start;
            scope_end_ = edit.scope_end;
        } else if (edit.line_indent) {
            scope_start_ = indent_offset(start, from, before, contents, true);
            scope_end_ = indent_offset(end, from, before, contents, false);
        } else if (edit.swap_split) {
            // Follow a scope contained in either block, including a selected
            // trailing break. A scope spanning both stays a contiguous range.
            const size_t split = reverse ? before.size() + 1 - edit.swap_split : edit.swap_split;
            const size_t middle = from + split;
            if (start >= middle && end <= to + 1) {
                scope_start_ -= split;
                scope_end_ -= split;
            } else if (start >= from && start < middle && end <= middle) {
                const size_t shift = to + 1 - middle;
                scope_start_ += shift;
                scope_end_ = std::min(text_.size(), end + shift);
            } else {
                if (start > from && start < to) scope_start_ = from;
                if (end > from && end < to) scope_end_ = to;
            }
        } else {
            if (from < start)
                scope_start_ = to <= start ? start - (to - from) + contents.size() : from;
            if (from <= end)
                scope_end_ = std::max(end, to) - (to - from) + contents.size();
        }
        edit.scope_revision = scope_revision_;
        edit.scope_start = start;
        edit.scope_end = end;
    }
    ensure_layout();
    text_.replace(from, to - from, contents);
    reflow_edit(from, to, contents.size());
    first_row_ = std::min(first_row_, rows().size() - 1);
    index_matches();
    // Inserting a joiner or deleting a separator can merge the surrounding
    // clusters. Snap only the displayed selection, never the history splice.
    const bool exact = invisible_selection(text_, selection.anchor, selection.cursor);
    anchor_ = exact ? selection.anchor : Utf8::grapheme_ceil(text_, selection.anchor);
    move(exact ? selection.cursor : Utf8::grapheme_ceil(text_, selection.cursor), true, selection.upstream);
    on_changed();
}

static std::string normalize_breaks(std::string_view input) {
    if (input.find('\r') == input.npos) return std::string(input);
    std::string result;
    result.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] != '\r') result += input[i];
        else {
            result += '\n';
            if (i + 1 < input.size() && input[i + 1] == '\n') ++i;
        }
    }
    return result;
}

void TextArea::replace_selection(std::string_view contents) {
    auto from = std::min(anchor_, cursor_), to = std::max(anchor_, cursor_);
    if (from == to && contents.empty()) return;
    if (contents.size() > max_bytes * 2) return;
    auto normalized = normalize_breaks(contents);
    if (normalized.size() > max_bytes - (text_.size() - (to - from)) || !Utf8::valid(normalized)) return;
    commit_edit(from, to, std::move(normalized), false, contents);
}

void TextArea::commit_edit(size_t from, size_t to, std::string contents, bool line_indent,
                           std::string_view input, const Match *matches, size_t count) {
    const size_t end = from + contents.size();
    Selection original{to, to, false};
    Selection result{end, end, false};
    auto before = text_.substr(from, to - from);
    if (line_indent) {
        original = {anchor_, cursor_, upstream_};
        result = {indent_offset(anchor_, from, before, contents, anchor_ < cursor_),
                  indent_offset(cursor_, from, before, contents, cursor_ < anchor_), upstream_};
    }
    record({from, std::move(before), std::move(contents), original, result, line_indent}, input, matches, count);
}

void TextArea::commit_metadata(Metadata metadata) {
    Selection selection{anchor_, cursor_, upstream_};
    record({0, {}, {}, selection, selection, false, std::move(metadata), true});
}

void TextArea::record(Edit edit, std::string_view input, const Match *matches, size_t count) {
    if (undo_.size() == 120) undo_.erase(undo_.begin());
    undo_.push_back(std::move(edit));
    redo_.clear();
    apply(undo_.back(), Direction::Commit, input, matches, count);
    size_t bytes = 0;
    for (auto i = undo_.rbegin(); i != undo_.rend(); ++i) {
        bytes += i->before.size() + i->after.size() + i->metadata.before.size() + i->metadata.after.size();
        if (bytes > max_bytes * 3 && i != undo_.rbegin()) {
            undo_.erase(undo_.begin(), i.base());
            break;
        }
    }
}

void TextArea::undo() {
    if (undo_.empty()) return;
    auto edit = std::move(undo_.back());
    undo_.pop_back();
    redo_.push_back(std::move(edit));
    apply(redo_.back(), Direction::Undo);
}

void TextArea::redo() {
    if (redo_.empty()) return;
    auto edit = std::move(redo_.back());
    redo_.pop_back();
    undo_.push_back(std::move(edit));
    apply(undo_.back(), Direction::Redo);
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

static constexpr struct { uint32_t base, mark, upper, lower; } polish_letters[] = {
    {'a', 0x0328, U'Ą', U'ą'}, {'c', 0x0301, U'Ć', U'ć'},
    {'e', 0x0328, U'Ę', U'ę'}, {'n', 0x0301, U'Ń', U'ń'},
    {'o', 0x0301, U'Ó', U'ó'}, {'s', 0x0301, U'Ś', U'ś'},
    {'z', 0x0301, U'Ź', U'ź'}, {'z', 0x0307, U'Ż', U'ż'},
    {0, 0, U'Ł', U'ł'}, // No canonical decomposition.
};

static uint32_t map_case(uint32_t cp, TextArea::CaseAction action) {
    using Action = TextArea::CaseAction;
    if (cp < 128) {
        if (action != Action::Lower && cp >= 'a' && cp <= 'z') return cp - ('a' - 'A');
        if (action != Action::Upper && cp >= 'A' && cp <= 'Z') return cp + ('a' - 'A');
    } else {
        for (const auto &letter : polish_letters) {
            if (action != Action::Lower && cp == letter.lower) return letter.upper;
            if (action != Action::Upper && cp == letter.upper) return letter.lower;
        }
    }
    return cp;
}

bool TextArea::change_case(CaseAction action) {
    if (!is_enabled() || anchor_ == cursor_) return false;
    const size_t from = std::min(anchor_, cursor_), to = std::max(anchor_, cursor_);
    const auto source = std::string_view(text_).substr(from, to - from);
    // All pairs have equal UTF-8 width. Change only the base of decomposed
    // letters, leaving even alternative spellings of combining marks intact.
    std::string result;
    for (size_t pos = 0; pos < source.size();) {
        const size_t start = pos;
        const auto cp = StringUtils::decode_utf8(source, pos);
        const auto mapped = map_case(cp, action);
        if (mapped == cp) continue;
        if (result.empty()) result.assign(source);
        if (mapped < 128) result[start] = static_cast<char>(mapped);
        else result.replace(start, pos - start, Utf8::encode(mapped));
    }
    if (result.empty()) return false;
    const Selection selection{anchor_, cursor_, upstream_};
    record({from, std::string(source), std::move(result), selection, selection, true});
    return true;
}

// Consume one comparison unit, advancing by its original UTF-8 byte length.
static uint32_t search_unit(std::string_view text, size_t &pos, bool match_case) {
    const auto cp = StringUtils::decode_utf8(text, pos);
    if (cp < 128) {
        const bool upper = cp >= 'A' && cp <= 'Z';
        const auto base = upper ? cp + ('a' - 'A') : cp;
        if (pos < text.size() && static_cast<unsigned char>(text[pos]) >= 128) {
            size_t next = pos;
            auto mark = StringUtils::decode_utf8(text, next);
            if (mark == 0x0341) mark = 0x0301; // Canonical equivalent of acute.
            for (const auto &letter : polish_letters) {
                if (base != letter.base || mark != letter.mark) continue;
                pos = next;
                return match_case && upper ? letter.upper : letter.lower;
            }
        }
        return match_case ? cp : base;
    }
    return match_case ? cp : map_case(cp, TextArea::CaseAction::Lower);
}

void TextArea::set_search(std::string_view query, bool match_case) {
    if (!match_index_ && query == query_ && match_case == match_case_) return;
    match_index_ = {};
    query_ = query.size() <= max_bytes && Utf8::valid(query) ? std::string(query) : std::string();
    match_case_ = match_case;
    index_matches();
}

void TextArea::set_match_index(MatchIndex index) {
    query_.clear();
    match_index_ = std::move(index);
    index_matches();
}

bool TextArea::limit_to_selection(bool enabled) {
    if (enabled && anchor_ == cursor_) return false;
    ++scope_revision_;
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
    update();
    if (match_index_) {
        match_index_(text_, start, end, matches_);
        size_t previous = start;
        for (const auto &hit : matches_) {
            if (hit.start < previous || hit.end < hit.start || hit.end > end ||
                !Utf8::grapheme_boundary(text_, hit.start) || !Utf8::grapheme_boundary(text_, hit.end)) {
                matches_.clear();
                break;
            }
            previous = hit.end + (hit.start == hit.end);
        }
        return;
    }
    if (query_.empty() || start == end) return;
    std::vector<uint32_t> pattern;
    for (size_t i = 0; i < query_.size();)
        pattern.push_back(search_unit(query_, i, match_case_));
    if (pattern.size() > end - start) return;

    // Linear even for large pasted queries with long repeating prefixes.
    std::vector<uint32_t> prefix(pattern.size());
    for (size_t i = 1, n = 0; i < pattern.size(); ++i) {
        while (n && pattern[i] != pattern[n]) n = prefix[n - 1];
        if (pattern[i] == pattern[n]) ++n;
        prefix[i] = n;
    }
    // Keep only the last pattern.size() byte offsets. Even after KMP
    // fallback the oldest of these is the start of a complete match.
    const auto source = std::string_view(text_).substr(0, end);
    std::vector<uint32_t> offsets(pattern.size());
    for (size_t i = start, n = 0, slot = 0; i < end;) {
        offsets[slot++] = i;
        if (slot == offsets.size()) slot = 0;
        const auto unit = search_unit(source, i, match_case_);
        while (n && unit != pattern[n]) n = prefix[n - 1];
        if (unit == pattern[n]) ++n;
        if (n == pattern.size()) {
            if (Utf8::grapheme_boundary(text_, offsets[slot]) && Utf8::grapheme_boundary(text_, i)) {
                matches_.push_back({offsets[slot], static_cast<uint32_t>(i)});
                n = 0; // Non-overlapping, identical for navigation and replacement.
            } else {
                n = prefix[n - 1];
            }
        }
    }
}

size_t TextArea::current_match() const {
    const auto start = std::min(anchor_, cursor_);
    auto it = std::lower_bound(matches_.begin(), matches_.end(), start);
    if (it == matches_.end() || it->start != start || it->end != std::max(anchor_, cursor_)) return 0;
    return it - matches_.begin() + 1;
}

bool TextArea::navigate_match(bool backwards) {
    if (matches_.empty()) return false;
    const auto position = backwards ? std::min(anchor_, cursor_) : std::max(anchor_, cursor_);
    auto it = std::lower_bound(matches_.begin(), matches_.end(), position);
    if (backwards) {
        if (it == matches_.begin()) it = matches_.end();
        --it;
    } else {
        if (anchor_ == cursor_ && it != matches_.end() && it->start == position && it->end == position) ++it;
        if (it == matches_.end()) it = matches_.begin();
    }
    anchor_ = it->start;
    move(it->end, true, true);
    return true;
}

bool TextArea::apply_replacement(Replacement replacement, bool all) {
    const auto current = current_match();
    if (matches_.empty() || (!all && !current)) return false;
    const size_t first = all ? 0 : current - 1, count = all ? matches_.size() : 1;
    const size_t start = matches_[first].start, end = matches_[first + count - 1].end;
    auto &result = replacement.text;
    if (replacement.lengths.size() != count || result.size() > max_bytes - (text_.size() - (end - start)) ||
        !Utf8::valid(result)) return false;

    // Translate both ends independently so a backwards selection stays backwards.
    auto translate = [&](size_t pos, bool trailing) {
        size_t src = start, dst = start;
        if (pos < src) return pos;
        for (size_t i = 0; i < count; ++i) {
            auto hit = matches_[first + i];
            if (pos < hit.start) break;
            dst += hit.start - src;
            if (pos < hit.end || (pos == hit.start && !trailing))
                return dst + (trailing ? replacement.lengths[i] : 0);
            dst += replacement.lengths[i];
            src = hit.end;
        }
        return dst + (pos - src);
    };
    if (translate(end, true) != start + result.size()) return false;
    Selection original{anchor_, cursor_, upstream_}, after{start + result.size(), start + result.size(), false};
    if (all) after = {translate(anchor_, anchor_ > cursor_), translate(cursor_, cursor_ > anchor_), upstream_};
    auto before = text_.substr(start, end - start);
    if (before != result || replacement.metadata.before != replacement.metadata.after)
        record({start, std::move(before), std::move(result), original, after, false, std::move(replacement.metadata)});
    if (!all && !matches_.empty() && (matches_.back().start >= cursor_ || matches_.front().end <= start))
        navigate_match(false);
    return true;
}

size_t TextArea::replace_matches(std::string_view replacement, bool all) {
    if (matches_.empty()) return 0;
    const auto current = current_match();
    if (!all && !current) return 0;
    if (replacement.size() > max_bytes * 2) return std::string::npos;
    const auto input = replacement;
    auto normalized = normalize_breaks(input);
    replacement = normalized;
    const size_t first = all ? 0 : current - 1;
    const size_t count = all ? matches_.size() : 1;
    size_t removed = 0;
    for (size_t i = first; i < first + count; ++i)
        removed += matches_[i].end - matches_[i].start;
    const size_t retained = text_.size() - removed;
    if (replacement.size() > (max_bytes - retained) / count || !Utf8::valid(replacement))
        return std::string::npos;

    // Assemble one contiguous history edit from the original offsets only.
    const size_t start = matches_[first].start, end = matches_[first + count - 1].end;
    std::string result;
    result.reserve(end - start - removed + count * replacement.size());
    size_t copied = start;
    for (size_t i = first; i < first + count; ++i) {
        result.append(text_, copied, matches_[i].start - copied);
        result.append(replacement);
        copied = matches_[i].end;
    }
    const bool changed = std::string_view(text_).substr(start, end - start) != result;
    if (changed) commit_edit(start, end, std::move(result), false, input, matches_.data() + first, count);
    // Don't wrap onto a hit inside the just-inserted text when it is the
    // only remaining source of matches. Explicit navigation can still find it.
    if (!all && !matches_.empty() && (!changed || matches_.back().start >= cursor_ ||
                                     matches_.front().end <= start))
        navigate_match(false);
    return count;
}

// Use primitives instead of font glyphs: a missing glyph or a proportional
// fallback must never change the advance of the source cell.
static void draw_invisible(Painter &painter, Rect cell, Invisible kind, bool embedded) {
    auto &theme = current_theme();
    const Color ink = kind == Invisible::Space || kind == Invisible::LineEnd || kind == Invisible::Tab
        ? theme.text_secondary() : theme.accent();
    const int x = cell.x + cell.width / 2, y = cell.y + cell.height / 2;
    const int r = std::max(1, std::min({ui_px(3), (cell.width - 2) / 2, cell.height / 5}));
    const int stroke = std::max(1, ui_px(1));
    if (embedded) {
        // Mark a joiner/selector below the glyph, leaving the cluster intact.
        painter.fill_rect({x - r, cell.bottom() - ui_px(5), 2 * r + 1, ui_px(2)}, ink);
    } else if (kind == Invisible::Space) {
        painter.fill_rect({x - stroke, y - stroke, 2 * stroke, 2 * stroke}, ink);
    } else if (kind == Invisible::Tab) {
        const int tip = cell.right() - stroke - 1;
        painter.draw_line({cell.x + stroke, y}, {tip, y}, ink, stroke);
        painter.draw_line({tip - r, y - r}, {tip, y}, ink, stroke);
        painter.draw_line({tip - r, y + r}, {tip, y}, ink, stroke);
    } else if (kind == Invisible::LineEnd) {
        painter.draw_line({x + r, y - 2 * r}, {x + r, y}, ink, stroke);
        painter.draw_line({x + r, y}, {x - r, y}, ink, stroke);
        painter.draw_line({x, y - r}, {x - r, y}, ink, stroke);
        painter.draw_line({x, y + r}, {x - r, y}, ink, stroke);
    } else if (kind == Invisible::NoBreak) {
        painter.draw_rounded_rect({x - r, y - r, 2 * r + 1, 2 * r + 1}, r, ink, stroke);
    } else if (kind == Invisible::UnicodeSpace) {
        painter.fill_rect({x - r, y + r, 2 * r + 1, stroke}, ink);
    } else {
        painter.draw_rect({x - r, y - 2 * r, 2 * r + 1, 4 * r + 1}, ink, stroke);
        if (kind == Invisible::Control)
            painter.draw_line({x - r, y + 2 * r}, {x + r, y - 2 * r}, ink, stroke);
    }
}

void TextArea::on_paint(Painter &painter) {
    ensure_layout();
    auto &theme = current_theme();
    Rect area{0, 0, width(), height()};
    auto inner = area.shrunk_by({ui_px(7), ui_px(9)});
    if (inner.width <= 0 || inner.height <= 0) return;
    const int row_height = line_height(), char_width = column_width();
    const auto terminal_font = theme.mono_font();
    auto sel_start = std::min(cursor_, anchor_), sel_end = std::max(cursor_, anchor_);
    if (sel_start != sel_end) sel_start = cluster_start(text_, sel_start);
    painter.fill_rounded_rect(area, theme.corner_radius_input(), theme.control_bg());
    if (const int gutter = gutter_width(char_width)) {
        const int divider = inner.x + gutter - ui_px(7);
        painter.push_clip(inner);
        painter.fill_rect({divider, inner.y, 1, inner.height}, theme.control_border());
        size_t logical = row_at(lines_, rows()[first_row_]);
        const size_t active = line();
        int y = inner.y;
        for (size_t row = first_row_; row < rows().size() && y < inner.y + inner.height;
             ++row, y += row_height) {
            const size_t base = rows()[row];
            if (logical + 1 < lines_.size() && base == lines_[logical + 1]) ++logical;
            if (base != lines_[logical]) continue;
            painter.draw_text({inner.x, y, gutter - ui_px(14), row_height}, std::to_string(logical + 1),
                              terminal_font, logical == active ? theme.accent() : theme.text_secondary(),
                              TextAlignment::Right);
        }
        painter.pop_clip();
        inner.x += gutter;
        inner.width -= gutter;
    }
    const size_t last_col = first_column_ + std::max(1, inner.width / char_width + 1);
    struct Marker { Rect cell; Invisible kind; bool embedded; };
    std::vector<Marker> markers;
    painter.push_clip(inner);
    const size_t caret_row = cursor_row();
    for (size_t row = first_row_, y = 0; row < rows().size() && y < static_cast<size_t>(inner.height);
         ++row, y += row_height) {
        const size_t base = rows()[row], limit = row_end(row);
        auto start = at_column(base, limit, first_column_);
        size_t visual_start = col_from(base, start), column = visual_start;
        if (start == limit && visual_start < first_column_) continue;
        const int text_x = inner.x + (static_cast<int>(visual_start) - static_cast<int>(first_column_)) * char_width;
        Rect row_rect{text_x, inner.y + static_cast<int>(y), inner.width + ui_px(24), row_height};
        markers.clear();
        std::string visible;
        bool composite = false;
        size_t end = start;
        while (end < limit && column < last_col) {
            const size_t i = end;
            auto next = Utf8::next_grapheme(text_, i);
            const size_t after = advance_column(text_[i], column);
            size_t pos = i;
            auto kind = TextAreaInvisibles::classify(StringUtils::decode_utf8(text_, pos));
            const bool embedded = pos != next;
            composite |= embedded;
            if (show_invisibles_) {
                auto marker = kind;
                while (pos < next && !TextAreaInvisibles::problem(marker)) {
                    auto part = TextAreaInvisibles::classify(StringUtils::decode_utf8(text_, pos));
                    if (TextAreaInvisibles::problem(part)) marker = part;
                }
                if (marker != Invisible::Text) {
                    const int x = text_x + static_cast<int>(column - visual_start) * char_width;
                    markers.push_back({{x, row_rect.y, static_cast<int>(after - column) * char_width, row_height},
                                       marker, embedded});
                }
            }
            if (!embedded && kind != Invisible::Text) {
                // Standalone zero-width controls still occupy one editor cell.
                visible.append(after - column, ' ');
            } else {
                visible.append(text_, i, next - i);
            }
            column = after;
            end = next;
        }
        auto hit = std::lower_bound(matches_.begin(), matches_.end(), start);
        if (hit != matches_.begin() && (hit - 1)->end > start) --hit;
        size_t offset = start, col = visual_start;
        auto advance = [&](size_t target) {
            while (offset < target) {
                col = advance_column(text_[offset], col);
                offset = Utf8::next_grapheme(text_, offset);
            }
            return static_cast<int>(col - visual_start) * char_width;
        };
        for (; hit != matches_.end() && hit->start <= end; ++hit) {
            int x = advance(hit->start), last = advance(std::min<size_t>(end, hit->end));
            if (hit->end > end && text_[end] == '\n') last += char_width;
            painter.fill_rect({text_x + x, row_rect.y + row_height - ui_px(2),
                               std::max(ui_px(3), last - x), ui_px(2)}, theme.accent());
        }
        if (sel_start < sel_end && sel_end > start && sel_start <= end) {
            offset = start;
            col = visual_start;
            const int a = advance(sel_start);
            int b = advance(std::min(end, sel_end));
            if (sel_end > end && text_[end] == '\n') b += char_width;
            painter.fill_rect({text_x + a, row_rect.y, b - a, row_height}, theme.surface_active());
        }
        // A fallback font can give a ZWJ sequence several advances. Keep
        // subsequent cells aligned with hit testing even in that case.
        if (!composite || painter.measure_text(visible, terminal_font).width ==
                          static_cast<int>(column - visual_start) * char_width) {
            painter.draw_text(row_rect, visible, terminal_font, theme.text_primary());
        } else {
            Rect cell{text_x, row_rect.y, char_width, row_height};
            for (size_t i = start, col = visual_start; i < end;) {
                const size_t next = Utf8::next_grapheme(text_, i);
                size_t pos = i;
                auto kind = TextAreaInvisibles::classify(StringUtils::decode_utf8(text_, pos));
                if (kind == Invisible::Text || pos != next) {
                    painter.push_clip(cell);
                    painter.draw_text(cell, std::string_view(text_).substr(i, next - i),
                                      terminal_font, theme.text_primary());
                    painter.pop_clip();
                }
                col = advance_column(text_[i], col);
                cell.x = text_x + static_cast<int>(col - visual_start) * char_width;
                i = next;
            }
        }
        for (const auto &marker : markers) {
            auto cell = marker.cell;
            if (marker.kind == Invisible::Tab) {
                const int right = std::min(cell.right(), inner.right());
                cell.x = std::max(cell.x, inner.x);
                cell.width = right - cell.x;
            }
            if (!cell.is_empty()) draw_invisible(painter, cell, marker.kind, marker.embedded);
        }
        if (show_invisibles_ && end == limit && end < text_.size() && text_[end] == '\n') {
            // Use the right inset at a full row, never add a wrap column.
            const auto edge = wrap_ ? std::min(column, wrap_columns_) : column;
            const int x = text_x + static_cast<int>(edge - visual_start) * char_width;
            if (x < inner.right()) {
                painter.pop_clip();
                painter.push_clip({inner.x, inner.y, inner.width + ui_px(6), inner.height});
                draw_invisible(painter, {x, row_rect.y, std::min(char_width, inner.right() + ui_px(6) - x),
                                         row_height}, Invisible::LineEnd, false);
                painter.pop_clip();
                painter.push_clip(inner);
            }
        }
        if (is_focused() && row == caret_row && cursor_ >= start && cursor_ <= end) {
            offset = start;
            col = visual_start;
            int caret = advance(cursor_);
            if (wrap_) caret = std::min(caret, static_cast<int>(wrap_columns_) * char_width);
            painter.fill_rect({text_x + caret, row_rect.y + ui_px(2), ui_px(2), row_height - ui_px(4)}, theme.accent());
        }
    }
    painter.pop_clip();
    painter.draw_rounded_rect(area, theme.corner_radius_input(), is_focused() ? theme.accent() : theme.control_border(),
                              is_focused() ? ui_px(2) : 1);
}

void TextArea::move_to_row(size_t row, size_t column, bool extend) {
    size_t end = row_end(row);
    size_t position = at_column(rows()[row], end, column);
    move(position, extend, position == end);
}

// Signed cells per tick. Motion events change the speed, never the cadence.
static int drag_step(int coordinate, int inset, int extent, int pitch) {
    if (coordinate < inset) return -1 - std::min(11, (inset - 1 - coordinate) / pitch);
    if (coordinate >= extent - inset) return 1 + std::min(11, (coordinate - (extent - inset)) / pitch);
    return 0;
}

void TextArea::scroll_drag() {
    // Window focus and ancestor visibility can change without a widget FocusOut.
    auto *win = window();
    if (!dragging_ || !is_focused() || !win || !win->is_focused()) return cancel_drag();
    for (const Object *node = this; node; node = node->parent()) {
        auto *widget = dynamic_cast<const Widget *>(node);
        if (widget && (!widget->is_visible() || !widget->is_enabled())) return cancel_drag();
    }
    move_to_point(drag_point_, true, true);
}

void TextArea::move_to_point(Point point, bool extend, bool scroll_tick) {
    ensure_layout();
    const int pitch = column_width(), height_per_row = line_height();
    const int gutter = gutter_width(pitch);
    const int left = ui_px(9) + gutter, top = ui_px(7);
    const int dy = drag_step(point.y, top, height(), height_per_row);
    const int dx = wrap_ || dragging_lines_ ? 0 : drag_step(point.x - gutter, ui_px(9), width() - gutter, pitch);
    const size_t last_top = rows().size() > page_rows_ ? rows().size() - page_rows_ : 0;
    if (scroll_tick)
        first_row_ = std::clamp<long>(static_cast<long>(first_row_) + dy, 0, last_top);
    size_t y = std::max(0, point.y - top) / height_per_row;
    size_t row = std::min(rows().size() - 1, first_row_ + (dy > 0 ? page_rows_ - 1 : y));
    if (dragging_) {
        drag_point_ = point;
        bool can_scroll = dy < 0 ? first_row_ > 0 : dy > 0 && first_row_ < last_top;
        if (dx < 0) {
            if (scroll_tick) first_column_ -= std::min(first_column_, static_cast<size_t>(-dx));
            can_scroll |= first_column_ > 0;
        } else if (dx > 0) {
            // Probe only as far as the next right edge, even on very long lines.
            const size_t next = first_column_ + (scroll_tick ? dx : 0);
            const size_t base = rows()[row], end = row_end(row);
            if (at_column(base, end, next + wrap_columns_) < end) {
                first_column_ = next;
                can_scroll = true;
            } else {
                const size_t length = col_from(base, end);
                // Crossing a short row during a diagonal drag must not scroll left.
                if (length > first_column_ + wrap_columns_) first_column_ = length - wrap_columns_;
            }
        }
        if (!can_scroll) drag_timer_.stop();
        else if (!drag_timer_.is_active()) drag_timer_.start();
    }
    if (dragging_lines_) {
        const size_t hit = row_at(lines_, rows()[row]);
        if (!extend) drag_line_ = hit;
        // Include the terminating newline when present, even on reverse drags.
        const size_t first = lines_[std::min(hit, drag_line_)];
        const size_t next = std::max(hit, drag_line_) + 1;
        const size_t last = next < lines_.size() ? lines_[next] : text_.size();
        anchor_ = hit < drag_line_ ? last : first;
        return move(hit < drag_line_ ? first : last, true, false, true);
    }
    size_t x = std::max(0, point.x - left + (words_.active ? 0 : pitch / 2)) / pitch;
    size_t col = first_column_ + std::min(x, wrap_columns_);
    size_t end = row_end(row);
    size_t hit = at_column(rows()[row], end, col);
    if (!words_.active) return move(hit, extend, hit == end, true);
    // The right margin belongs to this row, not the first glyph of the next.
    if (hit == end && hit > rows()[row]) hit = Utf8::previous_grapheme(text_, hit);
    size_t target;
    words_.select(text_, hit, anchor_, target);
    move(target, true, target > anchor_, true);
}

void TextArea::on_mouse_down(MouseEvent &event) {
    if (!is_enabled()) return;
    if (event.button() == MouseButton::Middle) {
        cancel_drag();
        move_to_point(event.pos(), false);
        request_paste(true);
        event.accept();
        return;
    }
    if (event.button() != MouseButton::Left) return;
    set_focus();
    dragging_ = true;
    const int gutter = gutter_width(column_width());
    dragging_lines_ = gutter && event.x() < ui_px(9) + gutter;
    if (dragging_lines_ && event.modifiers().shift) {
        // A reverse selection anchors at the exclusive end of its origin line.
        drag_line_ = row_at(lines_, anchor_ > cursor_ ? anchor_ - 1 : anchor_);
    }
    if (dragging_lines_ || event.modifiers().shift) words_ = {};
    else words_.press(event.x(), event.y(), ui_px(5));
    move_to_point(event.pos(), event.modifiers().shift);
    event.accept();
}

void TextArea::on_mouse_move(MouseEvent &event) {
    if (dragging_) move_to_point(event.pos(), true);
}

void TextArea::on_mouse_up(MouseEvent &event) {
    if (!dragging_ || event.button() != MouseButton::Left) return;
    drag_timer_.stop();
    dragging_ = false;
    dragging_lines_ = false;
    if (anchor_ != cursor_) words_ = {};
    publish_primary();
}

void TextArea::on_focus_out(Event &) {
    cancel_drag();
    X11Backend::instance().cancel_pastes(this);
}

void TextArea::on_mouse_wheel(MouseEvent &event) {
    ensure_layout();
    long first = static_cast<long>(first_row_) + event.wheel() * 3;
    long limit = static_cast<long>(rows().size()) - static_cast<long>(page_rows_);
    first_row_ = static_cast<size_t>(std::clamp(first, 0L, std::max(0L, limit)));
    event.accept();
    if (dragging_) move_to_point(drag_point_, true);
    else update();
}

// X11 initializes LC_CTYPE only. Read the account's collation category once
// per command without changing the process-wide locale of other UI clients.
static bool polish_collation() {
    for (auto name : {"LC_ALL", "LC_COLLATE", "LANG"}) {
        const char *value = std::getenv(name);
        if (value && *value) return std::string_view(value) == "pl_PL.UTF-8";
    }
    return false;
}

static int compare_polish_lines(std::string_view a, std::string_view b) {
    // Match libc's Polish primary weights and lower-before-upper tie break.
    // search_unit composes decomposed accents without rewriting the document.
    auto weight = [](std::string_view text, size_t &pos, bool &upper) {
        auto cp = search_unit(text, pos, true);
        upper = cp >= 'A' && cp <= 'Z';
        if (upper) cp += 'a' - 'A';
        if (cp == 'l' && pos < text.size()) {
            size_t next = pos;
            auto mark = StringUtils::decode_utf8(text, next);
            if (mark == 0x0335 || mark == 0x0337 || mark == 0x0338) {
                pos = next;
                return 4u * 'l' + 1;
            }
        }
        if (cp >= 128 && cp <= 0x17f) {
            constexpr std::u32string_view letters = U"ąĄćĆęĘłŁńŃóÓśŚźŹżŻ";
            const auto index = letters.find(cp);
            if (index != letters.npos) {
                upper = index % 2;
                return 4u * "acelnoszz"[index / 2] + (index / 2 == 8 ? 2 : 1);
            }
        }
        return 4u * cp;
    };
    size_t i = 0, j = 0;
    int secondary = 0;
    while (i < a.size() && j < b.size()) {
        bool upper_a, upper_b;
        auto x = weight(a, i, upper_a), y = weight(b, j, upper_b);
        if (x != y) return x < y ? -1 : 1;
        if (!secondary) secondary = upper_a - upper_b;
    }
    if (i < a.size()) return 1;
    if (j < b.size()) return -1;
    return secondary;
}

void TextArea::order_lines(LineAction action, size_t first, size_t last) {
    if (first == last) return;
    const size_t start = lines_[first], end = line_end(last);
    const bool terminated = last + 1 < lines_.size();
    auto body = [&](size_t row) {
        return std::string_view(text_).substr(lines_[row], line_end(row) - lines_[row]);
    };
    std::vector<uint32_t> order;
    order.reserve(last - first + 1);
    const bool unique = action == LineAction::RemoveDuplicates;
    if (unique) {
        std::unordered_set<std::string_view> seen;
        for (size_t row = first; row <= last; ++row)
            if (seen.insert(body(row)).second) order.push_back(row);
        if (order.size() == last - first + 1) return;
    } else {
        for (size_t row = first; row <= last; ++row) order.push_back(row);
        const bool polish = polish_collation();
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            const int cmp = polish ? compare_polish_lines(body(a), body(b)) : body(a).compare(body(b));
            if (!cmp) return a < b;
            return action == LineAction::SortAscending ? cmp < 0 : cmp > 0;
        });
    }

    // As for MoveUp/Down, gaps between replacement ranges carry the original
    // separator tags. Skip a duplicate together with its own break. At EOF
    // an unterminated duplicate consumes the preceding break instead.
    const size_t to = end + (unique && terminated && order.back() != last);
    std::vector<Match> bodies;
    bodies.reserve(order.size() + 1);
    std::string result;
    result.reserve(to - start);
    size_t from = start;
    for (size_t i = 0; i < order.size(); ++i) {
        size_t stop = line_end(unique ? order[i] : first + i);
        if (!terminated && i + 1 == order.size()) stop = end;
        bodies.push_back({static_cast<uint32_t>(from), static_cast<uint32_t>(stop)});
        result += body(order[i]);
        if (stop < to) result += '\n';
        from = stop + 1;
    }
    if (from < to) bodies.push_back({static_cast<uint32_t>(from), static_cast<uint32_t>(to)});
    if (text_.compare(start, to - start, result) == 0) return;

    // Keep the transformed block selected in the original direction. Include
    // a selected trailing LF even when it lies just beyond the splice.
    size_t finish = start + result.size() + (std::max(anchor_, cursor_) > to);
    if (to == end && terminated && body(order.back()).empty()) finish = start + result.size() + 1;
    Selection after{start, finish, false};
    if (anchor_ > cursor_) std::swap(after.anchor, after.cursor);
    record({start, text_.substr(start, to - start), std::move(result),
            {anchor_, cursor_, upstream_}, after, false}, {}, bodies.data(), bodies.size());
}

void TextArea::edit_lines(LineAction action) {
    if (!is_enabled()) return;
    const size_t low = std::min(anchor_, cursor_), high = std::max(anchor_, cursor_);
    const size_t first = row_at(lines_, low);
    const size_t last = row_at(lines_, low == high ? high : high - 1);
    if (action == LineAction::SortAscending || action == LineAction::SortDescending ||
        action == LineAction::RemoveDuplicates) return order_lines(action, first, last);
    const size_t start = lines_[first], end = line_end(last);
    const bool terminated = last + 1 < lines_.size();
    const Selection original{anchor_, cursor_, upstream_};
    auto translated = [&](size_t destination, size_t size) {
        auto offset = [&](size_t pos) { return std::min(size, destination + (pos - start)); };
        return Selection{offset(anchor_), offset(cursor_), upstream_};
    };

    if (action == LineAction::Delete) {
        // At EOF take the preceding separator instead of leaving a blank line.
        const size_t from = !terminated && start ? start - 1 : start;
        const size_t to = end + terminated;
        if (from == to) return;
        size_t caret = 0;
        if (terminated) {
            caret = start + (at_column(to, line_end(last + 1), column()) - to);
        } else if (first) {
            caret = at_column(lines_[first - 1], from, column());
        }
        record({from, text_.substr(from, to - from), {}, original, {caret, caret, false}, false});
        return;
    }

    if (action == LineAction::Duplicate || action == LineAction::DuplicateUp) {
        const size_t length = end - start + 1;
        if (text_.empty() || length > max_bytes - text_.size()) return;
        const bool above = action == LineAction::DuplicateUp;
        const size_t at = above ? start : end + terminated;
        // Only an insertion below an unterminated last line needs a leading LF.
        std::string copy;
        copy.reserve(length);
        if (!above && !terminated) copy += '\n';
        copy.append(text_, start, end - start);
        if (above || terminated) copy += '\n';
        const size_t destination = above ? start : end + 1;
        record({at, {}, copy, original, translated(destination, text_.size() + length), false}, copy);
        return;
    }

    const bool up = action == LineAction::MoveUp;
    if (up ? first == 0 : !terminated) return;
    const size_t top = up ? first - 1 : first, bottom = up ? last : last + 1;
    const size_t from = lines_[top], middle = up ? start : end + 1, to = line_end(bottom);
    // The position after a final LF is not a line to swap. Conversely, an
    // empty line cannot become the last line without adding a final LF.
    if (to == text_.size()) {
        const size_t new_last = up ? top : last;
        if (lines_[bottom] == to || lines_[new_last] == line_end(new_last)) return;
    }
    std::string swapped;
    swapped.reserve(to - from);
    swapped.append(text_, middle, to - middle);
    swapped += '\n';
    swapped.append(text_, from, middle - from - 1);
    const size_t destination = up ? from : from + (to - middle) + 1;
    Edit edit{from, text_.substr(from, to - from), std::move(swapped), original,
              translated(destination, text_.size()), false};
    edit.swap_split = middle - from;

    // Report the replaced line bodies as disjoint ranges. The gaps are
    // unchanged separators, so clients retain their individual CR/LF tags.
    std::vector<Match> bodies;
    bodies.reserve(bottom - top + 1);
    for (size_t row = top; row <= bottom; ++row)
        bodies.push_back({static_cast<uint32_t>(lines_[row]), static_cast<uint32_t>(line_end(row))});
    record(std::move(edit), {}, bodies.data(), bodies.size());
}

void TextArea::indent(bool remove) {
    const bool spaces = indent_mode_ == IndentMode::Spaces;
    if (!remove && anchor_ == cursor_) {
        if (spaces) replace_selection(std::string(indent_spaces_ - column() % indent_spaces_, ' '));
        else replace_selection("\t");
        return;
    }

    const size_t low = std::min(anchor_, cursor_), high = std::max(anchor_, cursor_);
    const size_t first = row_at(lines_, low);
    // A selection ending at the next line's start excludes that line.
    const size_t last = row_at(lines_, high == low ? high : high - 1);
    const std::string unit = spaces ? std::string(indent_spaces_, ' ') : "\t";
    if (!remove && last - first + 1 > (max_bytes - text_.size()) / unit.size()) return;

    // Stop after the last changed prefix; the remaining suffix stays in place.
    const size_t from = lines_[first];
    size_t copied = from;
    std::string result;
    for (size_t row = first; row <= last; ++row) {
        const size_t start = lines_[row];
        result.append(text_, copied, start - copied);
        copied = start;
        if (!remove) {
            result += unit;
        } else if (copied < text_.size() && text_[copied] == '\t') {
            ++copied;
        } else {
            const size_t width = spaces ? indent_spaces_ : 4;
            while (copied < text_.size() && copied - start < width && text_[copied] == ' ' &&
                   Utf8::grapheme_boundary(text_, copied + 1))
                ++copied;
        }
    }
    if (result.size() != copied - from) commit_edit(from, copied, std::move(result), true);
}

void TextArea::insert_newline() {
    const size_t pos = std::min(anchor_, cursor_);
    const size_t start = lines_[row_at(lines_, pos)];
    size_t end = start;
    if (auto_indent_) {
        while (end < pos && (text_[end] == ' ' || text_[end] == '\t') &&
               Utf8::grapheme_boundary(text_, end + 1)) ++end;
    }
    std::string newline("\n");
    newline.append(text_, start, end - start);
    replace_selection(newline);
}

void TextArea::on_key_down(KeyEvent &event) {
    if (!is_enabled()) return;
    const auto key = event.keysym();
    const bool ctrl = event.modifiers().ctrl, shift = event.modifiers().shift;
    const bool alt = event.modifiers().alt, meta = event.modifiers().meta;
    if (ctrl && !alt && !meta && !shift && key == XK_F11) {
        set_show_invisibles(!show_invisibles_);
    } else if (ctrl && !alt && !meta && key == XK_F12) {
        navigate_invisible(shift);
    } else if (ctrl && alt && !meta && !shift && (key == XK_Up || key == XK_Down)) {
        edit_lines(key == XK_Up ? LineAction::SortAscending : LineAction::SortDescending);
    } else if (alt && !meta && !ctrl && (key == XK_Up || key == XK_Down)) {
        if (shift) edit_lines(key == XK_Up ? LineAction::DuplicateUp : LineAction::Duplicate);
        else edit_lines(key == XK_Up ? LineAction::MoveUp : LineAction::MoveDown);
    } else if (ctrl && !alt && !meta && (key == XK_d || key == XK_D)) {
        edit_lines(shift ? LineAction::RemoveDuplicates : LineAction::Duplicate);
    } else if (ctrl && !meta && (key == XK_k || key == XK_K)) {
        if (alt) change_case(shift ? CaseAction::Upper : CaseAction::Lower);
        else if (shift) edit_lines(LineAction::Delete);
        else change_case(CaseAction::Toggle);
    } else if (key == XK_Tab || key == XK_ISO_Left_Tab || key == XK_KP_Tab) {
        if (event.modifiers().alt || event.modifiers().meta) return;
        const bool reverse = shift || key == XK_ISO_Left_Tab;
        if (ctrl || indent_mode_ == IndentMode::Disabled) {
            if (window()) window()->focus_next(reverse);
        } else {
            indent(reverse);
        }
    } else if (key == XK_Left || key == XK_Right || key == XK_BackSpace || key == XK_Delete) {
        const bool backward = key == XK_Left || key == XK_BackSpace;
        auto step = [&] {
            return ctrl ? Utf8::word_boundary(text_, cursor_, backward)
                        : Utf8::character_step(text_, cursor_, backward);
        };
        if (key == XK_BackSpace || key == XK_Delete) {
            if (anchor_ == cursor_) anchor_ = step();
            replace_selection({});
        } else if (!ctrl && !shift && cursor_ != anchor_) {
            move(backward ? cluster_start(text_, std::min(cursor_, anchor_))
                          : Utf8::grapheme_ceil(text_, std::max(cursor_, anchor_)), false);
        } else {
            move(step(), shift, ctrl && !backward);
        }
    } else if (ctrl) {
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
        ensure_layout();
        const size_t row = cursor_row();
        switch (key) {
            case XK_Up: case XK_Down: case XK_Page_Up: case XK_Page_Down: {
                const size_t step = key == XK_Up || key == XK_Down ? 1 : page_rows_;
                const size_t target = key == XK_Up || key == XK_Page_Up ? row - std::min(row, step)
                                                                       : std::min(row + step, rows().size() - 1);
                const size_t goal = preferred_column_ == std::string::npos ? col_from(rows()[row], cursor_)
                                                                          : preferred_column_;
                move_to_row(target, goal, shift);
                preferred_column_ = goal;
                break;
            }
            case XK_Home: move(rows()[row], shift); break;
            case XK_End: move(row_end(row), shift, true); break;
            case XK_Return: case XK_KP_Enter: insert_newline(); break;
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
