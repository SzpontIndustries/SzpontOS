/*
 * SzpontOS calculator
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <SzpontUI/SzpontUI.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <X11/keysym.h>
#include "szpontcalc_io.hpp"
#include "szpontcalc_exchange.hpp"
#include "szpontcalc_portable.hpp"
#include "szpontcalc_export.hpp"
#include "szpontcalc_draft_archive.hpp"
#include "szpontcalc_relocation_journal.hpp"
#include "szpontcalc_import.hpp"
#include "szpontcalc_clipboard.hpp"
#include "szpontcalc_handoff.hpp"
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <spawn.h>
#include <sys/wait.h>

using namespace SzpontUI;
namespace Msg = CalcDocument::Msg;

namespace {

using CalcDocument::canonicalize;
using CalcDocument::decimal;
using CalcDocument::display;
using CalcDocument::format_result;

// Only for authenticating cached results in pre-roundtrip drafts.
std::string legacy_result(double value) {
    // SzpontOS printf uses fixed-point conversion for %g as well. Keep its
    // integer part in range and avoid rounding tiny nonzero results to zero.
    int scale = 0;
    if (std::fabs(value) >= 1e15 || (value != 0 && std::fabs(value) < 1e-6)) {
        while (std::fabs(value) >= 10) { value /= 10; ++scale; }
        while (std::fabs(value) < 1) { value *= 10; --scale; }
    }
    char formatted[128]{};
    snprintf(formatted, sizeof(formatted), "%.12g", value == 0 ? 0.0 : value);
    std::string text(formatted);
    auto exp_pos = text.find_first_of("eE");
    std::string exponent = exp_pos == std::string::npos ? std::string{} : text.substr(exp_pos);
    std::string mantissa = exp_pos == std::string::npos ? std::move(text) : text.substr(0, exp_pos);
    if (auto dot = mantissa.find('.'); dot != std::string::npos) {
        while (mantissa.size() > dot + 1 && mantissa.back() == '0') mantissa.pop_back();
        if (mantissa.back() == '.') mantissa.pop_back();
    }
    if (mantissa == "-0") mantissa = "0";
    return mantissa + (scale ? "e" + std::to_string(scale) : exponent);
}

class Expression {
public:
    explicit Expression(std::string text, bool legacy = false) : text_(std::move(text)), legacy_(legacy) {
        // Keep annotations in the record, but evaluate only the arithmetic.
        if (auto note = text_.find('#'); note != text_.npos && text_.find('=') == text_.npos)
            text_.resize(note);
    }

    bool evaluate(double &result) {
        result = sum(0);
        spaces();
        if (error_.empty() && (position_ != text_.size() || !std::isfinite(result)))
            error_ = Msg::enter_a_valid_expression;
        return error_.empty();
    }

    Msg::Message error() const { return error_; }
    size_t offset() const { return position_; }

private:
    void spaces() {
        while (position_ < text_.size() && isspace(static_cast<unsigned char>(text_[position_]))) ++position_;
    }

    char peek() {
        spaces();
        return position_ < text_.size() ? text_[position_] : '\0';
    }

    double sum(int depth) {
        double value = product(depth);
        while (error_.empty()) {
            auto op = peek();
            if (op != '+' && op != '-') break;
            ++position_;
            double next = product(depth);
            value = op == '+' ? value + next : value - next;
        }
        return value;
    }

    double product(int depth) {
        double value = factor(depth);
        while (error_.empty()) {
            auto op = peek();
            if (op != '*' && op != '/') break;
            ++position_;
            double next = factor(depth);
            if (op == '/' && next == 0 && error_.empty()) error_ = Msg::cannot_divide_by_zero;
            if (!error_.empty()) return 0;
            value = op == '*' ? value * next : value / next;
        }
        return value;
    }

    double factor(int depth) {
        if (depth > 48 || !error_.empty()) {
            if (error_.empty()) error_ = Msg::the_expression_is_nested_too;
            return 0;
        }
        auto first = peek();
        double result = 0;
        if (first == '+' || first == '-') {
            ++position_;
            result = factor(depth + 1);
            if (first == '-') result = -result;
        } else if (first == '(') {
            ++position_;
            result = sum(depth + 1);
            if (peek() != ')') { if (error_.empty()) error_ = Msg::a_closing_parenthesis_is_missing; }
            else ++position_;
        } else if (isdigit(static_cast<unsigned char>(first)) || first == '.') {
            const char *start = text_.c_str() + position_;
            const char *end = start;
            if (!decimal(start, end, result)) error_ = Msg::invalid_or_out_of_range;
            else if (legacy_) result = strtod(start, nullptr);
            position_ += static_cast<size_t>(end - start);
        } else error_ = Msg::enter_a_valid_expression;
        while (error_.empty() && peek() == '%') { ++position_; result /= 100; }
        return result;
    }

    std::string text_;
    Msg::Message error_;
    size_t position_{0};
    bool legacy_;
};

struct Worksheet : CalcDocument::Snapshot {
    static std::string preview_file(CalcDocument::TextTransfer &data, bool *native = nullptr) {
        return CalcDocument::preview_text(data, [](const auto &text, auto &result, size_t *offset = nullptr) -> Msg::Message {
            Expression parser(text);
            double value;
            if (!parser.evaluate(value)) {
                if (offset) *offset = parser.offset();
                return parser.error();
            }
            result = format_result(value);
            return {};
        }, [](const std::string &text, size_t *offset = nullptr) -> std::string {
            const char *end = nullptr;
            double value;
            if (!decimal(text.c_str(), end, value)) return {};
            if (*end) {
                if (offset) *offset = end - text.c_str();
                return {};
            }
            return format_result(value);
        }, native);
    }

    static bool valid_result(const CalcDocument::Record &row) {
        double value;
        if (!Expression(row.expression).evaluate(value)) return false;
        if (format_result(value) == row.result) return true;
        return Expression(row.expression, true).evaluate(value) && legacy_result(value) == row.result;
    }

    std::string serialize() const {
        std::string bytes = CalcDocument::header;
        bytes.reserve(size);
        bytes += '\n';
        for (const auto &row : records) bytes += row.expression + " = " + row.result + "\n";
        return bytes;
    }

    static Msg::Message parse_row(const std::string &text, size_t line, CalcDocument::Record &row,
                                 std::vector<std::string> *original, bool allow_expression = false) {
        auto split = text.find('=');
        if (split == std::string::npos && !allow_expression) return Msg::expected_expression_result;
        row.expression = text.substr(0, split);
        row.expression.erase(row.expression.find_last_not_of(" \t") + 1);
        if (!canonicalize(row.expression, !allow_expression)) return Msg::expected_digits_after_decimal_separator;
        Expression parser(row.expression);
        double value;
        if (!parser.evaluate(value)) return parser.error();
        if (split == std::string::npos) {
            row.result = format_result(value);
            return {};
        }
        auto saved = text.substr(split + 1);
        saved.erase(0, saved.find_first_not_of(" \t"));
        saved.erase(saved.find_last_not_of(" \t") + 1);
        if (!canonicalize(saved)) return Msg::invalid_saved_result;
        const char *tail = nullptr;
        double number;
        if (!decimal(saved.c_str(), tail, number) || *tail) return Msg::invalid_saved_result;
        row.result = format_result(value);
        if (row.result != saved && row.result != format_result(number)) row.corrected_line = line;
        if (original) original->push_back(row.expression + " = " + saved);
        return {};
    }

    static std::string preview_clipboard(const std::string &bytes, CalcDocument::TextTransfer &data) {
        if (bytes.size() > CalcDocument::max_bytes) return Msg::clipboard_exceeds_the_1_mib();
        size_t start = bytes.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
        for (size_t line = 1; start < bytes.size(); ++line) {
            auto end = bytes.find_first_of("\r\n", start);
            auto text = bytes.substr(start, end - start);
            start = end == bytes.npos ? bytes.size() : end + 1;
            if (start < bytes.size() && bytes[end] == '\r' && bytes[start] == '\n') ++start;
            if ((line == 1 && text == CalcDocument::header) || text.find_first_not_of(" \t") == text.npos) continue;
            if (text.find('\0') != text.npos || !Utf8::valid(text))
                return Msg::line() + std::to_string(line) + ": " + Msg::expected_utf_8_clipboard_text();
            if (data.rows.size() >= CalcDocument::max_rows)
                return Msg::line() + std::to_string(line) + ": " + Msg::too_many_clipboard_rows_4096();

            CalcDocument::Record row;
            auto error = parse_row(text, line, row, nullptr, true);
            if (!error.empty()) {
                data.add(line, {std::move(text), {}}, std::move(error));
            } else if (row.corrected_line) {
                auto saved = text.find_first_not_of(" \t", text.find('=') + 1);
                data.add(line, std::move(row), {}, text.substr(saved), true);
            } else data.add(line, std::move(row));
        }
        return data.rows.empty() ? Msg::no_calculations_on_the_clipboard() : "";
    }

    // One expression = displayed result per line, oldest first. Accept text
    // editor BOM, CRLF and a missing final newline without changing row order.
    std::string load(size_t &first_change, std::vector<std::string> *original = nullptr,
                     CalcDocument::RowErrors *errors = nullptr) {
        std::string bytes;
        auto error = CalcDocument::read_sheet(target, bytes);
        if (!error.empty()) return error;
        return parse(bytes, first_change, original, errors);
    }

    std::string parse(const std::string &bytes, size_t &first_change, std::vector<std::string> *original = nullptr,
                      CalcDocument::RowErrors *errors = nullptr) {
        size_t start = bytes.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
        for (size_t line = 1; ; ++line) {
            auto end = bytes.find('\n', start);
            auto text = bytes.substr(start, end - start);
            if (!text.empty() && text.back() == '\r') text.pop_back();
            auto where = Msg::line() + std::to_string(line) + ": ";
            if (!Utf8::valid(text) || text.find('\r') != std::string::npos || text.find('\0') != std::string::npos)
                return where + Msg::invalid_worksheet_text();
            if (line == 1) {
                if (text != CalcDocument::header) return Msg::expected_szpontcalc_1_on_line();
            } else if (!text.empty()) {
                if (records.size() + (errors ? errors->count : 0) >= CalcDocument::max_rows)
                    return where + Msg::worksheet_limit_exceeded();
                CalcDocument::Record row;
                auto problem = parse_row(text, line, row, original);
                if (!problem.empty()) {
                    if (!errors) return where + problem();
                    if (!errors->count++) errors->first = where + problem();
                } else {
                    if (row.corrected_line && !first_change) first_change = line;
                    if (!append(std::move(row.expression), std::move(row.result), row.corrected_line))
                        return where + Msg::worksheet_limit_exceeded();
                }
            }
            if (end == std::string::npos || end + 1 == bytes.size()) break;
            start = end + 1;
        }
        if (!errors) base = expressions();
        return {};
    }
};

struct VersionRestore {
    struct Change {
        size_t first, end; // half-open local range; insertions share a gap
        std::optional<size_t> saved;
    };
    CalcDocument::Target target;
    uint64_t generation;
    std::vector<CalcDocument::Record> local, saved;
    std::vector<Change> changes;
    std::vector<size_t> selected;
    std::optional<std::vector<CalcDocument::Record>> result;

    void align(const CalcDocument::Expressions &original) {
        CalcDocument::Expressions now;
        for (const auto &r : local) now.push_back(r.expression + " = " + r.result);
        // Advance both cursors over unchanged runs. Looking up a saved row by
        // value would lose its occurrence (and any recalculation marker).
        size_t cursor = 0, source = 0;
        for (const auto &edit : CalcDocument::edits(now, original)) {
            source += edit.first - cursor;
            cursor = edit.first;
            for (size_t i = 0; i < edit.replacement.size(); ++i) {
                size_t end = cursor < edit.end ? cursor + 1 : cursor;
                changes.push_back({cursor, end, source++});
                cursor = end;
            }
            for (; cursor < edit.end; ++cursor) changes.push_back({cursor, cursor + 1, std::nullopt});
        }
    }

    bool compose() {
        std::vector<CalcDocument::Record> rows;
        size_t cursor = 0, bytes = sizeof(CalcDocument::header);
        auto append = [&](const auto &row) {
            if (rows.size() >= CalcDocument::max_rows || row.bytes() > CalcDocument::max_bytes - bytes) return false;
            bytes += row.bytes();
            rows.push_back(row);
            return true;
        };
        // Always splice in original coordinates, never into a shifted result.
        std::sort(selected.begin(), selected.end());
        for (size_t index : selected) {
            const auto &change = changes[index];
            while (cursor < change.first) if (!append(local[cursor++])) return false;
            if (change.saved && !append(saved[*change.saved])) return false;
            cursor = change.end;
        }
        while (cursor < local.size()) if (!append(local[cursor++])) return false;
        result = std::move(rows);
        return true;
    }
};

class ExpressionBox final : public TextBox {
public:
    bool editing{};
protected:
    void on_key_down(KeyEvent &event) override {
        // Let the worksheet handle undo after committing an expression.
        auto key = event.keysym();
        if (event.modifiers().ctrl && (!editing || event.modifiers().shift) &&
            (key == XK_v || key == XK_V)) return;
        if (!editing && event.modifiers().ctrl &&
            (key == XK_z || key == XK_Z || key == XK_y || key == XK_Y)) return;
        TextBox::on_key_down(event);
    }
};

class RowList : public ListBox {
public:
    // ListBox::set_entries clears multi-selection even with preserve_view.
    // Keep the projection separate so relabeling preserves marks and anchor.
    void set_entries(std::vector<ListEntry> entries, bool preserve_view = false) {
        rows_ = std::move(entries);
        ListBox::set_entries({}, preserve_view);
    }
    void relabel(std::vector<ListEntry> entries) {
        rows_ = std::move(entries);
        update();
    }
    // ListBox exposes bulk selection through its filtered Select All action.
    // Keep it local so restoring marks never generates another checkpoint.
    void restore_marks(const std::vector<size_t> &indices) {
        if (indices.empty()) return;
        restoring_ = &indices;
        KeyEvent select(EventType::KeyDown, 0, XK_a, {}, {false, true});
        ListBox::on_key_down(select);
        restoring_ = nullptr;
    }
    bool restoring() const { return restoring_ != nullptr; }
protected:
    std::vector<ListEntry> rows_;
    int item_count() const override { return static_cast<int>(rows_.size()); }
    const ListEntry &item_at(int index) const override { return rows_[index]; }
    const std::vector<size_t> *restoring_{};
    bool can_mark(int i) const override {
        return !restoring_ || std::binary_search(restoring_->begin(), restoring_->end(), static_cast<size_t>(i));
    }
};

class ReviewList final : public RowList {
public:
    std::optional<CalcDocument::TextTransfer> transfer;
    std::vector<size_t> export_marks;
    bool clipboard{}, launched_import{};
    bool importing() const { return clipboard || transfer->source.version.has_value(); }
    bool exporting_rows() const { return transfer && !transfer->rows.empty() && !importing(); }
private:
    bool can_mark(int i) const override {
        return RowList::can_mark(i) && (!transfer || transfer->rows.empty() ||
               (static_cast<size_t>(i) < transfer->rows.size() && !transfer->rows[i].result.empty()));
    }
};

// Keep translated labels separate from the callbacks and their captured
// targets. Relabeling a prompt must never re-run the operation that opened it.
class CalcDialog final : public DialogPanel {
public:
    struct Text {
        std::function<std::string()> render;
        Text() = default;
        Text(Msg::Message message) : render(message) {}
        Text(std::string text) : render([text = std::move(text)] { return text; }) {}
        Text(const char *text) : Text(std::string(text)) {}
        template<class F> Text(F fn) : render(std::move(fn)) {}
        std::string operator()() const { return render ? render() : std::string{}; }
    };

    CalcDialog() { on_dismissed.connect([this] { if (!is_visible()) labels_ = {}; }); }
    void present(Text title, Text message, Text action, std::function<void()> callback,
                 Text alternative = {}, std::function<void()> alternate = {}) {
        labels_ = {std::move(title), std::move(message), std::move(action), std::move(alternative)};
        DialogPanel::present(labels_.title(), labels_.message(), labels_.action(), std::move(callback),
                             labels_.alternative(), std::move(alternate));
        relabel();
    }
    void relabel() {
        if (is_visible()) set_labels(labels_.title(), labels_.message(), labels_.action(), labels_.alternative(), Msg::cancel());
    }
private:
    struct Labels { Text title, message, action, alternative; } labels_;
};

class Calculator final : public Widget {
    using Action = CalcDocument::Executor::Completion;
    using Recent = CalcDocument::Recent;
    std::optional<Recent> recent_;
    std::optional<CalcDocument::Target> recent_source_;
    std::vector<std::string> project_roots_;
    std::optional<CalcDocument::ProjectPlan> project_;
    std::vector<std::string> draft_paths_;
    using DraftOp = CalcDocument::DraftArchive::Operation;
    std::optional<CalcDocument::Target> deleted_preview_;
    // A comparison alone does not accept the disk version at a new path.
    CalcDocument::Target pending_move_{};
    bool recent_failed_{};
    static constexpr Msg::Message tool_labels_[]{Msg::new_label, Msg::open_prompt, Msg::save, Msg::save_as_prompt,
        Msg::drafts, Msg::import_label_prompt, Msg::export_label_prompt, Msg::sheets_prompt, Msg::recent, Msg::versions,
        Msg::saved_sheet, Msg::exports_prompt};
    static constexpr Msg::Message row_labels_[]{Msg::edit, Msg::insert, Msg::delete_label, Msg::up, Msg::down,
        Msg::undo, Msg::redo, Msg::templates_prompt};
    ConnectionId region_connection_{};
public:
    Calculator() : Widget("Calculator") {
        add_child(input_);
        add_child(history_);
        add_child(copy_);
        add_child(copy_rows_);
        add_child(paste_rows_);
        history_->set_multiple(true);
        history_->on_selected.connect([this](int) {
            if (history_->restoring()) return;
            const auto &marks = history_->selected_indices();
            sheet_.marks.clear();
            if (marks.size() > 1) sheet_.marks.assign(marks.begin(), marks.end());
            sheet_.selection = selected_row().value_or(CalcDocument::max_rows);
            if (!busy() && sheet_.needs_draft()) checkpoint();
            else refresh_controls();
            update();
        });
        copy_rows_->on_click.connect([this] { copy_history(); });
        paste_rows_->on_click.connect([this] { paste_history(); });
        input_->on_return_pressed.connect([this](const std::string &) { calculate(); });
        input_->on_text_changed.connect([this](const std::string &) { input_changed(); });
        history_->on_activated.connect([this](int index) {
            if (busy() || review_->is_visible()) return;
            if (sheet_.edited) return report(Msg::finish_or_cancel_the_current());
            if (index < 0 || static_cast<size_t>(index) >= sheet_.records.size()) return;
            result_ = sheet_.records[sheet_.records.size() - 1 - index].result;
            input_->set_text(display(result_));
            input_->set_focus();
            error_.clear();
            checkpoint();
            update();
        });
        copy_->on_click.connect([this]() {
            if (!result_.empty() && window()) X11Backend::instance().copy_text(window()->backend_handle(), display(result_));
        });
        copy_->set_enabled(false);
        for (const char *symbol : {"C", "(", ")", "⌫", "7", "8", "9", "÷", "4", "5", "6", "×",
                                   "1", "2", "3", "−", "0", ".", "%", "+", "="}) {
            auto button = std::make_shared<Button>(symbol);
            keys_.push_back(button);
            add_child(button);
            button->on_click.connect([this, symbol]() { press(symbol); });
        }
        keys_.back()->set_style(ButtonStyle::Primary);
        for (auto label : tool_labels_) {
            tools_.push_back(std::make_shared<Button>(label()));
            add_child(tools_.back());
        }
        tools_[0]->on_click.connect([this] { replace(false); });
        tools_[1]->on_click.connect([this] { replace(true); });
        tools_[2]->on_click.connect([this] { save(false); });
        tools_[3]->on_click.connect([this] { save(true); });
        tools_[4]->on_click.connect([this] { drafts(false); });
        tools_[5]->on_click.connect([this] {
            dialog_->present(Msg::import_label, Msg::add_text_calculations_or_open,
                Msg::working_copy_prompt, [this] { replace(true, true); }, Msg::text_prompt, [this] { import_text(); });
        });
        tools_[6]->on_click.connect([this] {
            if (pending_) return pending_export();
            if (review_->exporting_rows()) return export_worksheet();
            if (review_->is_visible()) return export_work();
            dialog_->present(Msg::export_label, Msg::export_rows_as_a_worksheet,
                Msg::working_copy_prompt, [this] { export_work(); }, Msg::select_rows_prompt, [this] { select_export(); });
        });
        tools_[7]->on_click.connect([this] { import_sheets(); });
        tools_[8]->on_click.connect([this] { recent(); });
        tools_[9]->on_click.connect([this] { versions(); });
        tools_[10]->on_click.connect([this] { show_publication(published_sheet_); });
        tools_[11]->on_click.connect([this] { show_exports(); });
        review_->on_selected.connect([this](int row) {
            if (repair_) return;
            if (batch_ && batch_->preview)
                actions_[2]->set_text(batch_->preview_issue(row) ? Msg::problems() : Msg::sheets_prompt());
            if (batch_ && !batch_->preview && !batch_->choosing_encoding) source_button(row);
            if (locating_) location_button(row);
            if (!candidates_.empty() && project_roots_.empty() && !deleted_preview_) draft_buttons(row);
            if (restore_ && !restore_->result) restore_heading();
            if (review_->transfer && !review_->transfer->rows.empty()) transfer_heading();
            if (recent_ && !recent_source_ && project_roots_.empty()) recent_buttons(row);
        });
        for (auto label : row_labels_) {
            row_tools_.push_back(std::make_shared<Button>(label()));
            add_child(row_tools_.back());
        }
        row_tools_[0]->on_click.connect([this] { begin_row(false); });
        row_tools_[1]->on_click.connect([this] { begin_row(true); });
        row_tools_[2]->on_click.connect([this] { change_row(0); });
        row_tools_[3]->on_click.connect([this] { change_row(1); });
        row_tools_[4]->on_click.connect([this] { change_row(-1); });
        row_tools_[5]->on_click.connect([this] { replay(false); });
        row_tools_[6]->on_click.connect([this] { replay(true); });
        row_tools_[7]->on_click.connect([this] { templates(); });
        refresh_controls();
        add_child(review_);
        review_->set_visible(false);
        for (int i = 0; i < 4; ++i) {
            auto button = std::make_shared<Button>();
            add_child(button);
            button->set_visible(false);
            button->on_click.connect([this, i] { review_action(i); });
            actions_.push_back(button);
        }
        add_child(dialog_);
        dialog_->on_dismissed.connect([this] { if (review_->is_visible()) review_->set_focus(); else input_->set_focus(); });
    }

    ~Calculator() override {
        ThemeManager::instance().region_changed.disconnect(region_connection_);
    }

    void start(CalcDocument::Target target) {
        region_connection_ = ThemeManager::instance().region_changed.connect([this](ThemeManager::Region region) {
            if (!closed_) refresh_region(region);
        });
        refresh_region(ThemeManager::instance().region());
        input_->set_focus();
        window()->set_close_guard([this] {
            if (closed_) return true;
            if (modal()) return false;
            if (working_) {
                if (scanning_) scanning_->store(true);
                close_requested_ = true;
                return false;
            }
            if (pending_ && !keeping_export_) {
                pending_export(true);
                return false;
            }
            keeping_export_ = false;
            if (sheet_.conflict != CalcDocument::BindingConflict::None) {
                dialog_->present(Msg::unresolved_worksheet, Msg::keep_calculations_and_unfinished_input,
                    Msg::keep_draft, [this] { keep_draft(); });
                return false;
            }
            if (review_->is_visible()) return false;
            if (io_.fd() < 0 && !unsaved()) return true;
            confirm([this] {
                if (io_.fd() < 0) { closed_ = true; return window()->close(); }
                command([this](CalcDocument::Draft &draft) -> Action {
                    if (!draft.discard()) return [this] { removal_failed(); };
                    return [this] { closed_ = true; window()->close(); };
                }, true);
            });
            return false;
        });
        if (io_.fd() < 0) return report(Msg::cannot_start_worksheet_i_o());
        window()->set_file_drop_handler([this](const std::vector<std::string> &paths) {
            if (closed_ || busy() || review_->is_visible() || pasting_ || paths.empty()) return false;
            if (sheet_.edited || paths.size() > CalcDocument::max_import_files) {
                report(sheet_.edited ? Msg::finish_or_cancel_the_current() : Msg::drop_at_most_256_files());
                return false;
            }
            // Local directory URIs may keep a trailing slash. Preserve drop
            // order and occurrences, including a folder alongside its files.
            auto inputs = paths;
            for (auto &path : inputs)
                while (path.size() > 1 && path.back() == '/') path.pop_back();
            load_sheets({}, {}, std::move(inputs));
            return true;
        });
        Application::instance()->watch_fd(io_.fd(), [this] { io_.dispatch(); });
        if (CalcDocument::exchange_document(target.path)) {
            review_->launched_import = true;
            choose_encoding(std::move(target));
            preview_encoding();
        } else if (!target.path.empty()) open_sheet(std::move(target));
        refresh_title();
        startup_drafts_ = busy() || review_->is_visible();
        if (!startup_drafts_) drafts(true);
        auto monitor = Application::instance()->set_interval(200, [this] {
            if (!busy() && !review_->is_visible()) check_handoffs();
            for (auto it = editors_.begin(); it != editors_.end();) {
                int status{};
                auto result = waitpid(*it, &status, WNOHANG);
                if (!result || (result < 0 && errno == EINTR)) { ++it; continue; }
                it = editors_.erase(it);
                if (repair_ && !busy() && !dialog_->is_visible() && result > 0 && (!WIFEXITED(status) || WEXITSTATUS(status)))
                    dialog_->present(Msg::cannot_preview, Msg::edit_failed, "OK", {});
            }
            for (auto it = copies_.begin(); it != copies_.end();) {
                int status = 0;
                auto result = waitpid(*it, &status, WNOHANG);
                if (result > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 127)
                    report(Msg::cannot_start_another_calculator_open());
                if (result > 0 || (result < 0 && errno == ECHILD)) it = copies_.erase(it);
                else ++it;
            }
            check_disk();
        });
        auto timer = Application::instance()->set_interval(2000, [this] {
            if (busy() || closed_) return;
            if (review_->is_visible()) {
                if (draft_failed_ && !checkpoint_pending_ && sheet_.conflict != CalcDocument::BindingConflict::None)
                    store_checkpoint();
                return;
            }
            if (startup_drafts_) {
                startup_drafts_ = false;
                return drafts(true);
            }
            if (draft_failed_ && !checkpoint_pending_) store_checkpoint();
        });
        window()->on_close.connect([this, timer, monitor] {
            closed_ = true;
            cancel_paste();
            watch_.reset({});
            Application::instance()->cancel_timer(monitor);
            Application::instance()->cancel_timer(timer);
            Application::instance()->unwatch_fd(io_.fd());
        });
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int pad = ui_px(13), gap = ThemeManager::instance().spacing(), row = ThemeManager::instance().control_height();
        dialog_->arrange({0, 0, width(), height()});
        bool reviewing = review_->is_visible();
        for (auto &tool : tools_) tool->set_visible(!reviewing);
        for (auto &tool : row_tools_) tool->set_visible(!reviewing && width() >= ui_px(490));
        for (auto &key : keys_) key->set_visible(!reviewing);
        input_->set_visible(!reviewing);
        copy_->set_visible(!reviewing);
        copy_rows_->set_visible(!reviewing && width() >= ui_px(490));
        paste_rows_->set_visible(!reviewing);
        for (auto &button : actions_) button->set_visible(reviewing);
        if (reviewing) {
            history_->set_visible(false);
            if (review_->exporting_rows() || sheet_.review || stale_ || locating_ || comparing_) {
                tools_[6]->set_visible(true);
                tools_[6]->set_bounds({width() - pad - ui_px(145), pad, ui_px(145), row});
                tools_[6]->set_text(review_->exporting_rows() ? Msg::save_worksheet_prompt() : Msg::working_copy_prompt());
            }
            int cell = (width() - 2 * pad - 3 * gap) / 4;
            for (int i = 0; i < 4; ++i)
                actions_[i]->set_bounds({pad + i * (cell + gap), height() - pad - row, cell, row});
            review_->set_bounds({pad, pad + row, width() - 2 * pad, height() - 2 * (pad + row) - gap});
            return;
        }
        tools_[6]->set_text(Msg::export_label_prompt());
        int count = static_cast<int>(tools_.size());
        // Leave room for translated actions such as “Zapisz jako…”.
        int columns = width() - 2 * pad < count * (ui_px(106) + gap) ? 6 : count;
        int tool_width = (width() - 2 * pad - (columns - 1) * gap) / columns;
        for (int i = 0; i < count; ++i) {
            tools_[i]->set_bounds({pad + (i % columns) * (tool_width + gap),
                                   pad + (i / columns) * (row + gap), tool_width, row});
        }
        int row_top = pad + ((count + columns - 1) / columns) * (row + gap);
        int history_width = width() >= ui_px(490) ? width() / 3 : 0;
        int left_width = width() - 2 * pad - (history_width ? history_width + gap : 0);
        int cell = (left_width - gap * 3) / 4;
        int template_width = ui_px(112);
        int tool_cell = (width() - 2 * pad - 7 * gap - template_width) / 7;
        for (int i = 0; i < 7; ++i)
            row_tools_[i]->set_bounds({pad + i * (tool_cell + gap), row_top, tool_cell, row});
        row_tools_[7]->set_bounds({width() - pad - template_width, row_top, template_width, row});
        input_->set_bounds({pad, row_top + (history_width ? row + gap : 0), width() - 2 * pad, row});
        int start = input_->bounds().bottom() + ui_px(37);
        int copy_height = row;
        int keypad_gaps = history_width ? gap * 5 : gap * 6;
        int button_height = std::min(row, std::max(ui_px(20),
                                     (height() - start - pad - keypad_gaps - (history_width ? 0 : copy_height)) / 6));
        if (!history_width && start + 6 * button_height + keypad_gaps + copy_height + pad > height()) {
            button_height = copy_height = std::max(ui_px(20), (height() - start - pad - keypad_gaps) / 7);
        }
        for (int i = 0; i < 20; ++i)
            keys_[i]->set_bounds({pad + (i % 4) * (cell + gap), start + i / 4 * (button_height + gap),
                                  cell, button_height});
        int bottom = start + 5 * (button_height + gap);
        int half = (left_width - gap) / 2;
        keys_.back()->set_bounds({pad, bottom, history_width ? half : left_width, button_height});
        history_->set_visible(history_width > 0);
        copy_->set_visible(true);
        if (history_width > 0) {
            int history_x = pad + left_width + gap;
            history_->set_bounds({history_x, start + row, history_width, height() - start - row * 2 - pad - gap});
            copy_->set_bounds({pad + half + gap, bottom, half, button_height});
            int button = (history_width - gap) / 2;
            copy_rows_->set_bounds({history_x, height() - row - pad, button, row});
            paste_rows_->set_bounds({history_x + button + gap, height() - row - pad, button, row});
        } else {
            copy_->set_bounds({pad, bottom + button_height + gap, half, copy_height});
            paste_rows_->set_bounds({pad + half + gap, bottom + button_height + gap, half, copy_height});
        }
    }

protected:
    void on_key_down(KeyEvent &event) override {
        if (scanning_ && event.keysym() == XK_Escape) {
            scanning_->store(true);
            event.accept();
            return;
        }
        if (review_->is_visible()) {
            if (!busy() && event.keysym() == XK_Escape) {
                if (repair_) repair_action(3); else end_review();
                event.accept();
            }
            return;
        }
        if (busy()) return;
        if (event.keysym() == XK_Escape && pasting_) {
            cancel_paste();
            event.accept();
            return;
        }
        if (event.keysym() == XK_Escape && sheet_.edited) {
            cancel_input();
            event.accept();
            return;
        }
        if (!event.modifiers().ctrl) return;
        switch (event.keysym()) {
        case XK_c: case XK_C: copy_history(); break;
        case XK_v: case XK_V: paste_history(); break;
        case XK_z: case XK_Z: replay(event.modifiers().shift); break;
        case XK_y: case XK_Y: replay(true); break;
        case XK_n: case XK_N: replace(false); break;
        case XK_t: case XK_T: templates(); break;
        case XK_o: case XK_O: replace(true, event.modifiers().shift); break;
        case XK_r: case XK_R: recent(); break;
        case XK_h: case XK_H: versions(); break;
        case XK_i: case XK_I: event.modifiers().shift ? import_sheets() : import_text(); break;
        case XK_e: case XK_E: event.modifiers().shift ? export_work() : select_export(); break;
        case XK_s: case XK_S: save(event.modifiers().shift); break;
        default: return;
        }
        event.accept();
    }

    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        int pad = ui_px(13);
        if (review_->is_visible()) {
            painter.draw_text({pad, pad, width() - 2 * pad - (tools_[6]->is_visible() ? ui_px(150) : 0),
                               ThemeManager::instance().control_height()},
                              heading_, theme.title_font(), theme.text_primary());
            return;
        }
        Rect state{pad, input_->bounds().bottom() + ui_px(3), width() - 2 * pad, ui_px(30)};
        auto status = error_.empty() ? display(result_) : error_;
        if (sheet_.row_input) {
            auto edit = *sheet_.row_input;
            status = (edit.insert ? Msg::insert_before_row() : Msg::edit_row()) + std::to_string(edit.index + 1) +
                     " · " + (error_.empty() ? Msg::enter_to_apply_esc_to() : error_);
        }
        painter.draw_text(state, status,
                          error_.empty() ? theme.title_font() : theme.caption_font(),
                          error_.empty() ? theme.text_primary() : theme.danger(), TextAlignment::Right);
        if (history_->is_visible())
            painter.draw_text({history_->pos().x, history_->pos().y - ui_px(35), history_->width(), ui_px(28)},
                              Msg::history() + std::to_string(history_->selected_indices().size()) + "/" +
                              std::to_string(sheet_.records.size()) + " · Ctrl/Shift", theme.caption_font(), theme.text_secondary());
    }

private:
    bool modal() const { return dialog_->is_visible() || (picker_ && picker_->is_visible()); }
    bool busy() const { return working_ || modal(); }

    void bind_watch() {
        watch_.reset(sheet_.target);
        observed_.reset();
        stale_ = false;
    }

    void note_disk(const CalcDocument::Observation &state) {
        observed_ = state;
        auto conflict = state.conflict(sheet_.target);
        changed_ = conflict != CalcDocument::BindingConflict::None;
        if (sheet_.conflict != conflict) {
            sheet_.conflict = conflict;
            checkpoint();
        } else refresh_title();
    }

    void check_disk() {
        if (closed_ || !sheet_.target.version) return;
        watch_.tick();
        if (checking_ || busy() || reviewing_exports_ || recent_ || review_->transfer || batch_ || !candidates_.empty() || !watch_.take()) return;
        checking_ = true;
        io_.submit([this, path = sheet_.target.path, operation = operation_](CalcDocument::Draft &) {
            auto state = CalcDocument::observe(path);
            return [this, state, operation] {
                checking_ = false;
                if (closed_) return;
                // A publication or switch may have run behind the probe. Only
                // compare against the binding installed by its completion.
                if (operation != operation_ || busy() || reviewing_exports_ || review_->transfer || batch_ || !candidates_.empty())
                    return watch_.request();
                if (observed_ && state.equivalent(*observed_)) return;
                if (observed_ && state.parent.filesystem && !CalcDocument::same(state.parent, observed_->parent))
                    watch_.reset(sheet_.target);
                note_disk(state);
                if (locating_) return compare();
                if (!versions_.empty()) {
                    if (!changed_) return;
                    end_review();
                    return compare();
                }
                if (sheet_.review) {
                    const auto &r = *sheet_.review;
                    if (!state.matches({sheet_.target.path, r.parent, r.version})) invalidate_review();
                } else if (review_->is_visible() && external_.target.version) invalidate_review();
                else if (changed_ || review_->is_visible()) compare();
            };
        });
    }

    void invalidate_review() {
        stale_ = true;
        comparing_ = locating_ = false;
        preview_.reset();
        present_review([this](bool relabel) { stale_view(relabel); });
    }

    void stale_view(bool relabel) {
        show_review({{Msg::disk_version_changed_or_unavailable(), Msg::local_rows_and_merge_choices(), {}}},
                    Msg::review_out_of_date(), Msg::refresh(), Msg::save_copy_prompt(), "", relabel);
        actions_[2]->set_enabled(false);
        actions_[3]->set_text(Msg::cancel());
    }

    void command(CalcDocument::Executor::Work work, bool switching = false) {
        if (working_) return;
        if (io_.fd() < 0) return report(Msg::worksheet_i_o_unavailable());
        cancel_paste();
        ++operation_;
        working_ = true;
        refresh_controls();
        switching_ = switching;
        for (auto &tool : tools_) tool->set_enabled(false);
        if (switching) {
            if (!scanning_) window()->set_focused_widget(nullptr);
            input_->set_enabled(false);
            history_->set_enabled(false);
            for (auto &key : keys_) key->set_enabled(false);
        }
        io_.submit([this, work = std::move(work)](CalcDocument::Draft &draft) {
            auto finish = work(draft);
            return [this, finish = std::move(finish)] {
                working_ = false;
                refresh_controls();
                for (auto &tool : tools_) tool->set_enabled(true);
                if (switching_) {
                    switching_ = false;
                    input_->set_enabled(true);
                    history_->set_enabled(true);
                    for (auto &key : keys_) key->set_enabled(true);
                    input_->set_focus();
                }
                finish();
                if (close_requested_ && !working_ && !closed_) {
                    close_requested_ = false;
                    window()->close();
                }
            };
        });
    }

    bool unsaved() const { return sheet_.unsaved(); }

    void checkpoint() {
        cancel_paste();
        refresh_controls();
        sheet_.input = input_->text();
        if (!sheet_.edited) canonicalize(sheet_.input, true);
        ++generation_;
        store_checkpoint();
    }

    void store_checkpoint() {
        if (io_.fd() < 0) draft_failed_ = sheet_.needs_draft();
        else {
            checkpoint_pending_ = true;
            io_.checkpoint(generation_, sheet_, [this](uint64_t generation, bool ok, const std::string &detail) {
                if (generation != generation_) return;
                checkpoint_pending_ = false;
                if (!ok && !draft_failed_ && !detail.empty()) report(detail);
                draft_failed_ = !ok;
                refresh_title();
            });
        }
        refresh_title();
    }

    void input_changed() {
        if (switching_) { input_->set_text(sheet_.edited ? sheet_.input : display(sheet_.input)); return; }
        sheet_.edited = sheet_.row_input || !input_->text().empty();
        error_.clear();
        checkpoint();
        update();
    }

    void refresh_title() {
        if (review_->launched_import) {
            const auto &path = review_->transfer->source.path;
            window()->set_title(std::string(Msg::import_label()) + " · " + path.substr(path.rfind('/') + 1) + Msg::calculator_detail());
            return;
        }
        auto &target = sheet_.target;
        auto name = target.path.empty() ? Msg::untitled() : target.path.substr(target.path.rfind('/') + 1);
        if (sheet_.conflict == CalcDocument::BindingConflict::Missing) name += Msg::missing();
        else if (sheet_.conflict == CalcDocument::BindingConflict::Replaced) name += Msg::replaced();
        else if (changed_) name += Msg::changed_or_unavailable();
        if (draft_failed_) name += Msg::draft_failed();
        if (recent_failed_) name += Msg::history_unavailable();
        if (sheet_.pending_sync) name += Msg::retry_save();
        if (pending_) name += std::string(" · ") + Msg::pending_export();
        auto title = (unsaved() ? "* " : "") + name + Msg::calculator_detail();
        if (window()->title() != title) window()->set_title(title);
    }

    void refresh_region(const ThemeManager::Region &region) {
        const char point = CalcDocument::polish_numbers(region) ? ',' : '.';
        if (!error_.empty() && !expression_error_.empty()) error_ = expression_error_(region);
        for (size_t i = 0; i < tools_.size(); ++i) tools_[i]->set_text(tool_labels_[i](region));
        for (size_t i = 0; i < row_tools_.size(); ++i) row_tools_[i]->set_text(row_labels_[i](region));
        copy_->set_text(Msg::copy_result(region));
        copy_rows_->set_text(Msg::copy_rows(region));
        paste_rows_->set_text(pasting_ ? Msg::cancel(region) : Msg::paste_prompt(region));
        keys_[17]->set_text(std::string(1, point));
        input_->set_placeholder(Msg::enter_an_expression_e_g(region) + display("3.5 * 12 # Łódź", point));
        // set_text resets the caret, selection and undo stack. An in-progress
        // expression is user text, including incomplete decimal tokens.
        if (!sheet_.edited) {
            auto text = display(sheet_.input, point);
            if (input_->text() != text) input_->set_text(text);
        }
        history_->relabel(history_entries(region));
        refresh_controls();
        refresh_title();
        if (review_->is_visible()) {
            if (repair_) repair_view(true);
            else if (review_view_) review_view_(true);
            else if (review_->transfer) {
                if (review_->transfer->rows.empty()) encoding_view(true);
                else transfer_view(true);
            } else if (batch_) {
                if (batch_->preview) sheet_preview_view(true);
                else source_view(review_->selected(), true);
            }
        }
        dialog_->relabel();
        arrange(bounds());
        update();
    }

    std::vector<ListEntry> history_entries(const ThemeManager::Region &region = ThemeManager::instance().region()) const {
        const char point = CalcDocument::polish_numbers(region) ? ',' : '.';
        std::vector<ListEntry> rows;
        rows.reserve(sheet_.records.size());
        for (auto it = sheet_.records.rbegin(); it != sheet_.records.rend(); ++it) {
            auto prefix = it->corrected_line ? std::string("! ") + Msg::line(region) + std::to_string(it->corrected_line) + " · " : "";
            auto detail = it->expression.size() > 256 ?
                it->expression.substr(0, Utf8::previous(it->expression, 257)) + "…" : it->expression;
            rows.push_back({std::to_string(sheet_.records.size() - rows.size()) + " · " + prefix + display(it->result, point),
                            display(std::move(detail), point), {}});
        }
        return rows;
    }

    void refresh_history() {
        history_->set_entries(history_entries(), true);
        size_t selection = sheet_.row_input ? sheet_.row_input->index : sheet_.selection;
        if (!sheet_.records.empty())
            history_->set_selected(static_cast<int>(sheet_.records.size() - 1 - std::min(selection, sheet_.records.size() - 1)));
        history_->restore_marks(sheet_.marks);
        copy_->set_enabled(!result_.empty());
        refresh_controls();
        input_->set_focus();
        refresh_title();
        update();
    }

    void report(std::string message) {
        expression_error_ = {};
        error_ = std::move(message);
        input_->set_focus();
        update();
    }

    void removal_failed() {
        // Removal may have succeeded before the directory sync failed. Keep
        // the local worksheet active and retry its checkpoint on the timer.
        draft_failed_ = true;
        refresh_title();
        report(Msg::could_not_remove_previous_draft());
    }

    void display_sheet(Worksheet next) {
        pending_move_ = {};
        ++generation_;
        arrange(bounds());
        checkpoint_pending_ = draft_failed_ = changed_ = false;
        sheet_ = std::move(next);
        changed_ = sheet_.conflict != CalcDocument::BindingConflict::None;
        bind_watch();
        result_ = sheet_.records.empty() ? "" :
            sheet_.records[std::min(sheet_.selection, sheet_.records.size() - 1)].result;
        input_->set_text(sheet_.edited ? sheet_.input : display(sheet_.input));
        error_.clear();
        refresh_history();
    }

    Action open_conflict(std::string path, bool work_only = false) {
        return [this, path = std::move(path), work_only] {
            dialog_->present(Msg::worksheet_or_folder_changed, [path] { return Msg::inspect_the_current_file_before() + path; },
                             Msg::inspect, [this, path, work_only] { open_sheet({path, {}, std::nullopt}, true, {}, work_only); });
        };
    }

    void install(Worksheet next, bool corrected, CalcDocument::Target from = {}, CalcDocument::Target manifest = {}) {
        command([this, next = std::move(next), corrected, from, manifest](CalcDocument::Draft &draft) mutable -> Action {
            if (manifest.version && !CalcDocument::observe(manifest.path).matches(manifest))
                return [this] { report(Msg::collection_changed_select_it_again()); };
            if (next.target.version && !CalcDocument::observe(next.target.path).matches(next.target))
                return open_conflict(std::move(next.target.path));
            next.history.reset(corrected);
            if (!draft.discard()) return [this] { removal_failed(); };
            bool recorded = !next.target.version || Recent::remember(next.target, from);
            return [this, next = std::move(next), corrected, recorded]() mutable {
                recent_failed_ = !recorded;
                display_sheet(std::move(next));
                if (corrected) checkpoint();
            };
        }, true);
    }

    void install_work(Worksheet next, CalcDocument::Target source, CalcDocument::Merge plan) {
        command([this, next = std::move(next), source, plan = std::move(plan)](CalcDocument::Draft &draft) mutable -> Action {
            using CalcDocument::BindingResult;
            auto result = CalcDocument::commit_import(draft, next, {source});
            if (result == BindingResult::Stale) return [this] { report(Msg::working_copy_changed_open_again()); };
            if (result == BindingResult::Failed) return [this] { report(Msg::cannot_store_imported_draft_worksheet()); };
            return [this, next = std::move(next), plan = std::move(plan), result]() mutable {
                display_sheet(std::move(next));
                draft_failed_ = result == BindingResult::RetrySync;
                refresh_title();
                if (sheet_.review) {
                    plan_ = std::move(plan);
                    part_ = 0;
                    next_conflict();
                }
            };
        }, true);
    }

    void open_sheet(CalcDocument::Target target, bool inspect = false, CalcDocument::Target from = {},
                    bool work_only = false, CalcDocument::Target manifest = {}) {
        command([this, target = std::move(target), generation = generation_, inspect, from, work_only, manifest](CalcDocument::Draft &) mutable -> Action {
            if (target.path.empty() || target.path.front() != '/') {
                char cwd[4096];
                if (!getcwd(cwd, sizeof(cwd))) return [this] { report(Msg::cannot_locate_working_folder()); };
                target.path = std::string(cwd) + "/" + target.path;
            }
            Worksheet next;
            size_t line = 0;
            std::string bytes;
            auto error = CalcDocument::read_sheet(target, bytes, CalcDocument::Portable::limit);
            if (error.empty() && (work_only || !bytes.compare(0, 6, "SZWORK"))) {
                CalcDocument::Merge plan;
                if (!CalcDocument::Portable::decode(bytes, next, plan, Worksheet::valid_result, [](const auto &text) {
                    double value;
                    return Expression(text).evaluate(value);
                })) return [this] { report(Msg::invalid_incomplete_or_unsupported_working()); };
                return [this, generation, target, inspect, next = std::move(next), plan = std::move(plan)]() mutable {
                    if (generation != generation_) return report(Msg::local_edits_kept_open_again());
                    if (!inspect) return install_work(std::move(next), target, std::move(plan));
                    auto message = [target] { return Msg::import_this_version_as_an() + target.path; };
                    dialog_->present(Msg::current_working_copy, message, Msg::import_label,
                        [this, generation, target, next = std::move(next), plan = std::move(plan)]() mutable {
                            if (generation != generation_) return report(Msg::local_edits_kept_open_again());
                            install_work(std::move(next), target, std::move(plan));
                        });
                };
            }
            next.target = std::move(target);
            if (error.empty()) error = bytes.size() > CalcDocument::max_bytes ? Msg::worksheet_exceeds_size_limit() : next.parse(bytes, line);
            Action conflict;
            if (next.target.version && !CalcDocument::current(next.target))
                conflict = open_conflict(next.target.path, work_only);
            return [this, generation, error, line, inspect, conflict, from, manifest, next = std::move(next)]() mutable {
                if (generation != generation_) return report(Msg::local_edits_kept_open_again());
                if (conflict) return conflict();
                if (!error.empty()) return report(error);
                if (!line && !inspect) return install(std::move(next), false, from, manifest);
                auto message = [line, inspect, path = next.target.path, count = next.records.size()] {
                    auto text = line ? Msg::first_difference_on_line() + std::to_string(line) +
                                      Msg::open_with_recalculated_results_marked()
                                    : Msg::open_this_version() + Msg::row_count(count) + ")?";
                    if (inspect) text += "\n" + path;
                    return text;
                };
                auto title = line ? Msg::saved_results_differ : Msg::current_worksheet;
                if (from.version && inspect) {
                    CalcDocument::Snapshot original;
                    original.target = from;
                    auto kind = CalcDocument::classify(original, next, line != 0);
                    title = kind == CalcDocument::Relation::Unrelated ? Msg::different_file_replace_history_entry :
                            kind == CalcDocument::Relation::Modified ? Msg::worksheet_contents_changed : Msg::confirm_new_location;
                }
                dialog_->present(title, message,
                                 line ? Msg::recalculate : Msg::open, [this, line, generation, from, manifest, next = std::move(next)]() mutable {
                    if (generation != generation_) return report(Msg::local_edits_kept_open_again());
                    install(std::move(next), line != 0, from, manifest);
                });
            };
        });
    }

    // A review owns its presentation inputs until the next view replaces it.
    // Region changes only rebuild rows, never selection, focus or checkpoints.
    using ReviewView = std::function<void(bool)>;
    ReviewView review_view_;
    void present_review(ReviewView view) {
        view(false);
        review_view_ = std::move(view);
    }

    void show_review(std::vector<ListEntry> entries, std::string title, const char *first,
                     const char *second, const char *third, bool relabel = false) {
        heading_ = std::move(title);
        actions_[0]->set_text(first);
        actions_[1]->set_text(second);
        actions_[2]->set_text(third);
        actions_[3]->set_text(Msg::back());
        if (relabel) return review_->relabel(std::move(entries));
        review_view_ = {};
        cancel_paste();
        for (auto &button : actions_) button->set_enabled(true);
        review_->set_entries(std::move(entries));
        review_->set_selected(0);
        review_->set_visible(true);
        arrange(bounds());
        review_->set_focus();
        update();
    }

    void end_review() {
        repair_.reset();
        review_view_ = {};
        reviewing_exports_ = false;
        tools_[6]->set_enabled(!working_);
        versions_.clear();
        restore_.reset();
        version_index_.reset();
        recent_.reset();
        recent_source_.reset();
        project_roots_.clear();
        project_.reset();
        draft_paths_.clear();
        deleted_preview_.reset();
        review_->set_multiple(false);
        review_->transfer.reset();
        review_->export_marks.clear();
        review_->clipboard = false;
        if (review_->launched_import) {
            review_->launched_import = false;
            refresh_title();
        }
        batch_.reset();
        locating_ = false;
        comparing_ = false;
        locations_.clear();
        stale_ = false;
        review_->set_visible(false);
        review_->set_entries({});
        candidates_.clear();
        plan_.clear();
        preview_.reset();
        if (sheet_.review) {
            sheet_.review.reset();
            if (!sheet_.target.version) sheet_.base.reset();
            checkpoint();
        }
        external_ = {};
        arrange(bounds());
        input_->set_focus();
        update();
    }

    void versions() {
        if (busy() || review_->is_visible()) return;
        if (!sheet_.target.version) return report(Msg::save_the_worksheet_first());
        if (changed_) return compare();
        command([this, target = sheet_.target](CalcDocument::Draft &) -> Action {
            std::vector<CalcDocument::Versions::Entry> entries;
            auto error = CalcDocument::Versions{}.list(target, entries);
            if (!CalcDocument::observe(target.path).matches(target)) return [this] { compare(); };
            return [this, error, entries = std::move(entries)]() mutable {
                if (!error.empty() || entries.empty()) return dialog_->present(Msg::saved_versions,
                    error.empty() ? Msg::no_earlier_saves_for_this() : error, "OK", {});
                versions_ = std::move(entries);
                version_list();
            };
        }, true);
    }

    void version_list() {
        restore_.reset();
        review_->set_multiple(false);
        present_review([this](bool relabel) { versions_view(relabel); });
        review_->set_selected(static_cast<int>(version_index_.value_or(0)));
        version_index_.reset();
        preview_.reset();
    }

    void versions_view(bool relabel) {
        std::vector<ListEntry> rows;
        for (const auto &entry : versions_) {
            time_t when = entry.saved;
            struct tm local{};
            char date[32]{};
            if (localtime_r(&when, &local)) std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &local);
            rows.push_back({Msg::before_save() + std::string(date), std::to_string(entry.bytes.size()) + Msg::bytes(), {}});
        }
        show_review(std::move(rows), Msg::saved_versions_newest_first(), Msg::compare(), "", "", relabel);
        actions_[1]->set_enabled(false);
        actions_[2]->set_enabled(false);
    }

    void restore_heading() {
        auto count = review_->selected_indices().size();
        heading_ = std::to_string(count) + Msg::of() + std::to_string(restore_->changes.size()) +
                   Msg::changes_selected_ctrl_click_to();
        actions_[0]->set_enabled(count && !restore_->changes.empty());
        update();
    }

    static std::string version_row(size_t index, const CalcDocument::Record &row) {
        return std::to_string(index + 1) + ": " + display(row.expression) + " = " + display(row.result);
    }

    void restore_choices() {
        auto &plan = *restore_;
        plan.result.reset();
        review_->set_multiple(true);
        present_review([this](bool relabel) { choices_view(relabel); });
        if (!plan.selected.empty()) {
            review_->set_selected(static_cast<int>(plan.selected.front()));
            if (plan.selected.size() > 1) review_->restore_marks(plan.selected);
        }
        restore_heading();
    }

    void choices_view(bool relabel) {
        const auto &plan = *restore_;
        std::vector<ListEntry> entries;
        for (const auto &change : plan.changes) {
            bool add = change.first == change.end;
            std::string label = !change.saved ? Msg::delete_label() : add ? Msg::add() : Msg::replace();
            if (change.saved) {
                const auto &row = plan.saved[*change.saved];
                if (row.corrected_line) label += Msg::recalculated();
                label += Msg::saved() + version_row(*change.saved, row);
            }
            auto detail = add ? (change.first == plan.local.size() ? Msg::append_at_end() :
                                 Msg::before_local_row() + std::to_string(change.first + 1)) :
                                Msg::local() + version_row(change.first, plan.local[change.first]);
            entries.push_back({label, detail, {}});
        }
        show_review(std::move(entries), {}, Msg::preview(), Msg::save_version_prompt(), Msg::versions(), relabel);
        if (relabel) restore_heading();
    }

    void restore_action(int action) {
        auto &plan = *restore_;
        if (action == 2) return version_list();
        if (action == 1) return plan.result ? restore_choices() : save(true, {}, true);
        if (sheet_.edited || sheet_.row_input)
            return dialog_->present(Msg::unfinished_input, Msg::finish_or_cancel_input_before, "OK", {});
        if (changed_ || generation_ != plan.generation || sheet_.records != plan.local ||
            !CalcDocument::same_binding(sheet_.target, plan.target)) {
            end_review();
            return dialog_->present(Msg::review_out_of_date, Msg::worksheet_changed_compare_again, "OK", {});
        }
        if (plan.result) {
            if (*plan.result != plan.local) apply_import(*plan.result, true);
            return;
        }
        const auto &marks = review_->selected_indices();
        if (marks.empty() || plan.changes.empty()) return;
        plan.selected.assign(marks.begin(), marks.end());
        if (!plan.compose()) return dialog_->present(Msg::worksheet_limit, Msg::select_fewer_rows_or_include, "OK", {});
        review_->set_multiple(false);
        present_review([this](bool relabel) { restore_view(relabel); });
    }

    void restore_view(bool relabel) {
        const auto &plan = *restore_;
        std::vector<ListEntry> rows;
        for (const auto &row : *plan.result)
            rows.push_back({version_row(rows.size(), row), row.corrected_line ? Msg::recalculated_detail() : "", {}});
        bool changed = *plan.result != plan.local;
        auto title = Msg::row_count(rows.size()) + " · " + (changed ? Msg::local_preview_one_undo() : Msg::no_change());
        if (rows.empty()) rows.push_back({Msg::empty_worksheet(), Msg::all_local_rows_will_be(), {}});
        show_review(std::move(rows), title, Msg::restore_locally(), Msg::selection(), Msg::versions(), relabel);
        actions_[0]->set_enabled(changed);
    }

    void version_action(int action) {
        if (restore_) return restore_action(action);
        size_t index = review_->selected();
        if (index >= versions_.size()) return;
        command([this, index, bytes = versions_[index].bytes, target = sheet_.target, generation = generation_,
                 local = sheet_.records](CalcDocument::Draft &) mutable -> Action {
            Worksheet old;
            size_t corrected = 0;
            CalcDocument::Expressions saved;
            auto error = old.parse(bytes, corrected, &saved);
            if (!error.empty()) return [this, error] { dialog_->present(Msg::invalid_version, error, "OK", {}); };
            // parse() recalculates every saved result; retain original text only for alignment.
            VersionRestore plan{target, generation, std::move(local), std::move(old.records), {}, {}, {}};
            plan.align(saved);
            if (!CalcDocument::current(target)) return [this] { end_review(); compare(); };
            return [this, index, plan = std::move(plan)]() mutable {
                version_index_ = index;
                restore_ = std::move(plan);
                restore_choices();
            };
        }, true);
    }

    void project_roots(std::string path) {
        if (!CalcDocument::plain_path(path) || CalcDocument::folder(path) == "/")
            return dialog_->present(Msg::no_project_folder, Msg::select_a_worksheet_inside_a, "OK", {});
        project_.reset();
        project_roots_.clear();
        for (auto root = CalcDocument::folder(path); root != "/"; root = CalcDocument::folder(root))
            project_roots_.push_back(root);
        present_review([this, path](bool relabel) {
            std::vector<ListEntry> rows;
            for (const auto &root : project_roots_)
                rows.push_back({root, Msg::keep_relative_path() + path.substr(root.size() + 1), {}});
            show_review(std::move(rows), Msg::select_the_former_project_folder(), Msg::new_folder_prompt(), "", "", relabel);
        });
        actions_[1]->set_enabled(false);
        actions_[2]->set_enabled(false);
    }

    void choose_project(size_t row) {
        if (row >= project_roots_.size()) return;
        picker_ = std::make_shared<FilePicker>(Msg::select_the_moved_project_folder(), false, "", window());
        picker_->choose_directory().connect([this, root = project_roots_[row]](const std::string &path, file_version_t approved) {
            if (project_roots_.empty()) return;
            command([this, root, path, approved](CalcDocument::Draft &) -> Action {
                Recent list;
                auto error = list.update();
                if (list.pending.version) error = Msg::resume_the_pending_repair_in();
                if (!error.empty()) return [this, error] { dialog_->present(Msg::project_repair, error, "OK", {}); };
                CalcDocument::ProjectPlan plan;
                plan.build(list, root, path, approved);
                return [this, plan = std::move(plan)]() mutable {
                    if (plan.moves.empty()) return dialog_->present(Msg::project_repair,
                        Msg::no_matching_entries_or_the, "OK", {});
                    project_ = std::move(plan);
                    project_preview(0);
                };
            });
        });
        picker_->show();
    }

    void project_preview(int row) {
        present_review([this](bool relabel) { project_view(relabel); });
        review_->set_selected(row);
    }

    void project_view(bool relabel) {
        using CalcDocument::MoveState;
        std::vector<ListEntry> rows;
        size_t selected = 0;
        for (const auto &move : project_->moves) {
            std::string label = move.selected ? "[x] " : move.eligible() ? "[ ] " : "— ";
            label += move.draft.version ? Msg::draft() : move.pinned ? Msg::pinned() : Msg::recent();
            switch (move.state) {
            case MoveState::Ready: label += Msg::same_file(); break;
            case MoveState::Changed: label += Msg::changed_keep_old_base(); break;
            case MoveState::Unavailable: label += Msg::unavailable(); break;
            case MoveState::Ambiguous: label += Msg::ambiguous_link(); break;
            case MoveState::Foreign: label += Msg::different_file(); break;
            case MoveState::Occupied: label += Msg::already_in_recent(); break;
            case MoveState::Damaged: label += Msg::damaged_undo_history(); break;
            }
            if (move.draft.version) {
                label += " · ";
                if (move.merging) label += Msg::merge_detail();
                label += Msg::row_count(move.draft_rows) + " · " + move.draft.path.substr(move.draft.path.rfind('/') + 1);
                if (move.history_lost) label += Msg::damaged_undo_history_detail();
            }
            rows.push_back({label + " · " + move.from.path, "→ " + move.to.path, {}});
            selected += move.selected;
        }
        auto heading = Msg::repair_bindings() + std::to_string(selected) + Msg::selected();
        if (project_->skipped) heading += " · " + std::to_string(project_->skipped) + Msg::not_scanned();
        show_review(std::move(rows), heading, Msg::apply(), Msg::toggle(), Msg::folders_prompt(), relabel);
        actions_[0]->set_enabled(selected != 0);
    }

    void repair_project(std::vector<CalcDocument::ProjectMove> selected = {}) {
        command([this, selected = std::move(selected)](CalcDocument::Draft &) mutable {
            auto result = CalcDocument::ProjectRepair::run(std::move(selected));
            return [this, result] {
                end_review();
                auto message = result.error.empty() ? std::to_string(result.repaired) + Msg::bindings_repaired() +
                    std::to_string(result.skipped) + Msg::stale_or_conflicting_entries_skipped() : result.error;
                if (result.pending) message += Msg::use_recent_resume_project_repair();
                dialog_->present(Msg::project_repair, message, "OK", {});
            };
        });
    }

    void project_action(int index) {
        auto row = static_cast<size_t>(review_->selected());
        if (!project_) return choose_project(row);
        if (index == 2) return project_roots(project_->moves.front().from.path);
        if (index == 1) {
            if (row >= project_->moves.size()) return;
            auto &move = project_->moves[row];
            if (!move.eligible()) return dialog_->present(Msg::cannot_repair_this_binding,
                Msg::choose_a_unique_readable_original, "OK", {});
            move.selected = !move.selected;
            return project_preview(row);
        }
        std::vector<CalcDocument::ProjectMove> selected;
        for (const auto &move : project_->moves) if (move.selected) selected.push_back(move);
        if (!selected.empty()) repair_project(std::move(selected));
    }

    void recent_buttons(int row) {
        bool file = row >= 0 && static_cast<size_t>(row) < recent_->entries.size();
        actions_[0]->set_text(file ? Msg::open() : row > static_cast<int>(recent_->entries.size()) ? Msg::resume() :
                             recent_->enabled ? Msg::disable_prompt() : Msg::enable());
        actions_[1]->set_enabled(file);
        actions_[2]->set_enabled(file);
    }

    void recent(Recent::Change change = Recent::Change::Read, CalcDocument::Target target = {}) {
        command([this, change, target](CalcDocument::Draft &) -> Action {
            Recent list;
            auto error = list.update(change, target);
            if (!error.empty()) return [this, error] {
                dialog_->present(Msg::worksheet_history, error, "OK", {});
            };
            std::vector<Msg::Message> statuses;
            std::vector<CalcDocument::Target> files;
            for (const auto &entry : list.entries) {
                const auto &source = entry.target;
                auto state = CalcDocument::observe(source.path);
                statuses.push_back(state.error ? Msg::unavailable_use_locate : state.lost_binding(source) ? Msg::file_or_folder_replaced :
                                   state.matches(source) ? Msg::ready : Msg::contents_changed);
                files.push_back({source.path, state.parent, state.error ? std::nullopt : std::optional(state.file)});
            }
            return [this, list = std::move(list), files = std::move(files), statuses = std::move(statuses)]() mutable {
                recent_failed_ = false;
                refresh_title();
                recent_source_.reset();
                recent_ = std::move(list);
                locations_ = std::move(files);
                present_review([this, statuses = std::move(statuses)](bool relabel) {
                    std::vector<ListEntry> rows;
                    for (const auto &entry : recent_->entries) {
                        std::string detail = entry.pinned ? Msg::pinned_detail() : "";
                        rows.push_back({entry.target.path, detail + statuses[rows.size()](), {}});
                    }
                    rows.push_back({recent_->enabled ? Msg::disable_worksheet_history_prompt() : Msg::enable_worksheet_history(),
                                    recent_->enabled ? Msg::clear_all_recent_paths_including() : Msg::remember_opened_and_saved_worksheets(), {}});
                    if (recent_->pending.version) rows.push_back({Msg::resume_project_repair(), Msg::recheck_and_finish_selected_bindings(), {}});
                    show_review(std::move(rows), Msg::recent_worksheets(), Msg::open(), Msg::locate_prompt(), Msg::manage_prompt(), relabel);
                    if (relabel) recent_buttons(review_->selected());
                });
                int row = recent_->pending.version ? static_cast<int>(recent_->entries.size() + 1) : 0;
                review_->set_selected(row);
                recent_buttons(row);
            };
        });
    }

    void reopen(CalcDocument::Target file, CalcDocument::Target source) {
        if (!file.version || file.path.empty() || file.path.front() != '/' || file.path.size() > 4096 || !Utf8::valid(file.path))
            return dialog_->present(Msg::worksheet_unavailable, Msg::use_locate_to_choose_a, "OK", {});
        bool inspect = file.path != source.path || !CalcDocument::same(file.parent, source.parent) ||
                       !CalcDocument::same(*file.version, *source.version) || file.version->changes != source.version->changes;
        end_review();
        confirm([this, file, source, inspect] { open_sheet(file, inspect, source); });
    }

    void recent_action(int index) {
        using Change = Recent::Change;
        auto row = static_cast<size_t>(review_->selected());
        if (recent_source_) {
            if (index == 2) return project_roots(recent_source_->path);
            if (index == 1 || row >= locations_.size()) return choose_location();
            return reopen(locations_[row], *recent_source_);
        }
        if (!index && recent_->pending.version && row == recent_->entries.size() + 1) return repair_project();
        if (row == recent_->entries.size()) {
            if (index) return;
            if (!recent_->enabled) return recent(Change::Enable);
            return dialog_->present(Msg::disable_worksheet_history, Msg::forget_all_paths_and_pins,
                                    Msg::disable, [this] { recent(Change::Disable); });
        }
        if (row >= recent_->entries.size()) return;
        auto entry = recent_->entries[row];
        auto source = entry.target;
        if (!index) return reopen(locations_[row], source);
        if (index == 2) {
            return dialog_->present(Msg::recent_worksheet, source.path, entry.pinned ? Msg::unpin : Msg::pin,
                [this, entry] { recent(entry.pinned ? Change::Unpin : Change::Pin, entry.target); },
                Msg::remove, [this, source] { recent(Change::Remove, source); });
        }
        command([this, source](CalcDocument::Draft &) {
            auto found = CalcDocument::locate(source);
            return [this, source, found = std::move(found)]() mutable {
                recent_source_ = source;
                locations_ = std::move(found.matches);
                present_review([this, source, status = found.status](bool relabel) {
                    std::vector<ListEntry> rows;
                    for (const auto &match : locations_)
                        rows.push_back({match.path, match.version->changes == source.version->changes ?
                            Msg::same_file_detail() : Msg::same_file_contents_changed(), {}});
                    rows.push_back({status(), Msg::previous_path() + source.path, {}});
                    show_review(std::move(rows), Msg::locate_recent_worksheet(), Msg::relink_prompt(),
                                Msg::browse_prompt(), Msg::project_prompt(), relabel);
                });
                actions_[0]->set_enabled(!locations_.empty());
            };
        });
    }

    void draft_buttons(int row) {
        bool deleted = row >= 0 && static_cast<size_t>(row) >= draft_paths_.size();
        actions_[0]->set_text(deleted ? Msg::preview() : Msg::restore());
        actions_[1]->set_text(deleted ? Msg::restore() : Msg::save_copy_prompt());
        actions_[2]->set_text(deleted ? Msg::new_draft() : Msg::manage_prompt());
    }

    void drafts(bool startup) {
        command([this, startup, recover = !pending_](CalcDocument::Draft &) -> Action {
            if (recover) {
                auto image = std::make_shared<Publication>();
                CalcDocument::Target sync{};
                if (journal_.recover(*image, sync)) return [this, image, sync, startup] {
                    pending_ = image;
                    sync_export_ = sync;
                    durable_export_ = true;
                    startup_drafts_ = startup;
                    refresh_title();
                    pending_export();
                };
            }
            return scan_drafts(startup);
        });
    }

    // Retain only the summary, not the draft lease or its undo history.
    struct DraftSummary {
        std::string date, path, sample;
        size_t count{};
        std::vector<Msg::Message> flags;
        std::optional<CalcDocument::RowInput> row;
        bool edited{};

        ListEntry entry() const {
            auto label = path.empty() ? Msg::untitled() : path;
            if (!date.empty()) label = Msg::deleted() + date + label;
            auto detail = Msg::row_count(count);
            for (auto flag : flags) detail += flag();
            if (row) detail += (row->insert ? Msg::insert_before() : Msg::edit_row_detail()) + std::to_string(row->index + 1);
            if (!sample.empty()) detail += " · " + (edited ? sample : display(sample));
            if (detail.size() > 128) detail.resize(Utf8::previous(detail, 128));
            return {std::move(label), std::move(detail), {}};
        }
    };

    Action scan_drafts(bool startup) {
        Recent registry;
        if (startup && registry.update().empty() && registry.pending.version)
            return [this] { dialog_->present(Msg::interrupted_project_repair, Msg::resume_the_selected_bindings_drafts,
                Msg::resume, [this] { repair_project(); }, Msg::drafts, [this] { drafts(false); }); };
        std::vector<CalcDocument::Target> files;
        if (!CalcDocument::Draft::scan(files)) return [this] { report(Msg::cannot_access_private_drafts_folder()); };
        std::vector<CalcDocument::Target> candidates;
        std::vector<std::string> paths;
        std::vector<DraftSummary> entries;
        std::vector<CalcDocument::DraftArchive::Entry> deleted;
        auto error = startup ? std::string{} : CalcDocument::DraftArchive{}.list(deleted);
        if (!error.empty()) deleted.clear();
        auto append = [&](CalcDocument::Target file, std::string date) {
            CalcDocument::Draft probe;
            Worksheet snapshot;
            if (!probe.acquire(file, snapshot)) return;
            auto &summary = entries.emplace_back();
            summary.path = snapshot.target.path;
            summary.date = std::move(date);
            summary.count = snapshot.records.size();
            summary.row = snapshot.row_input;
            summary.edited = snapshot.edited;
            auto &flags = summary.flags;
            if (snapshot.conflict == CalcDocument::BindingConflict::Missing) flags.push_back(Msg::missing_file);
            else if (snapshot.conflict == CalcDocument::BindingConflict::Replaced) flags.push_back(Msg::replaced_file);
            else if (snapshot.conflict != CalcDocument::BindingConflict::None) flags.push_back(Msg::check_disk);
            if (snapshot.history_lost) flags.push_back(Msg::damaged_history);
            else if (!snapshot.unsaved()) flags.push_back(Msg::saved_rows);
            if (snapshot.history.can_undo()) flags.push_back(Msg::undo_detail);
            if (snapshot.history.can_redo()) flags.push_back(Msg::redo_detail);
            if (snapshot.review) flags.push_back(Msg::merge_in_progress);
            if (snapshot.pending_sync) flags.push_back(Msg::retry_save_detail);
            if (!snapshot.input.empty()) summary.sample = snapshot.input.substr(0, 128);
            else if (!snapshot.records.empty()) {
                summary.sample = snapshot.records.back().expression.substr(0, 128);
                summary.edited = false;
            }
            candidates.push_back(std::move(file));
            if (summary.date.empty()) paths.push_back(snapshot.target.path);
        };
        for (auto &file : files) append(std::move(file), {});
        for (auto &item : deleted) {
            struct tm local{};
            char date[32]{};
            if (localtime_r(&item.removed, &local)) std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &local);
            append(std::move(item.file), std::string(date) + " · ");
        }
        return [this, startup, error, paths = std::move(paths), candidates = std::move(candidates), entries = std::move(entries)]() mutable {
            if (!error.empty()) dialog_->present(Msg::deleted_drafts_unavailable, error, "OK", {});
            if (entries.empty()) {
                if (!startup && error.empty()) report(Msg::no_available_drafts());
                return;
            }
            candidates_ = std::move(candidates);
            draft_paths_ = std::move(paths);
            present_review([this, startup, entries = std::move(entries)](bool relabel) {
                std::vector<ListEntry> rows;
                for (const auto &entry : entries) rows.push_back(entry.entry());
                show_review(std::move(rows), startup ? Msg::recover_worksheets() : Msg::drafts_and_deleted_worksheets(),
                            Msg::restore(), Msg::save_copy_prompt(), Msg::manage_prompt(), relabel);
                draft_buttons(review_->selected());
            });
        };
    }

    void preview_deleted(CalcDocument::Target file) {
        command([this, file](CalcDocument::Draft &) -> Action {
            CalcDocument::Draft lease;
            Worksheet snapshot;
            if (!lease.acquire(file, snapshot)) return [this] {
                dialog_->present(Msg::draft_unavailable, Msg::draft_changed_or_in_use, "OK", {});
            };
            return [this, file, path = snapshot.target.path, input = snapshot.input, edited = snapshot.edited,
                    records = std::move(snapshot.records)]() mutable {
                deleted_preview_ = file;
                present_review([this, path, input, edited, records = std::move(records)](bool relabel) {
                    std::vector<ListEntry> rows;
                    rows.push_back({path.empty() ? Msg::untitled() : path, Msg::restore_to_drafts_or_create(), {}});
                    rows.push_back({edited ? Msg::unfinished_expression() : Msg::display(), edited ? input : display(input), {}});
                    for (auto it = records.rbegin(); it != records.rend(); ++it)
                        rows.push_back({display(it->result), display(it->expression), {}});
                    show_review(std::move(rows), Msg::deleted_draft_calculation_history(), Msg::restore(),
                                Msg::new_draft(), Msg::delete_label_prompt(), relabel);
                });
            };
        }, true);
    }

    void change_draft(CalcDocument::Target file, DraftOp op) {
        end_review();
        command([this, file, op, active = sheet_.target](CalcDocument::Draft &) -> Action {
            auto error = CalcDocument::DraftArchive{}.change(file, op, active);
            if (!error.empty()) return [this, error] {
                dialog_->present(Msg::draft_recovery, error, Msg::refresh, [this] { drafts(false); });
            };
            return [this] { drafts(false); };
        }, true);
    }

    void recover(CalcDocument::Target file, bool copy) {
        command([this, file, copy](CalcDocument::Draft &draft) -> Action {
            CalcDocument::Draft lease;
            Worksheet snapshot;
            if (!lease.acquire(file, snapshot)) return [this] { report(Msg::draft_changed_or_in_use()); };
            if (!std::all_of(snapshot.records.begin(), snapshot.records.end(), Worksheet::valid_result))
                return [this] { report(Msg::invalid_draft_calculation_draft_kept()); };
            if (!CalcDocument::HistoryCodec::valid_results(snapshot.history, Worksheet::valid_result))
                snapshot.drop_history(snapshot.history.dirty());
            CalcDocument::Merge plan;
            if (snapshot.review) {
                plan = CalcDocument::merge(*snapshot.base, snapshot.expressions(), snapshot.review->disk);
                if (!snapshot.review->legacy_decisions.empty()) {
                    size_t n = 0;
                    for (const auto &part : plan) if (part.conflict && n < snapshot.review->legacy_decisions.size())
                        snapshot.review->decisions.push_back({part.identity, snapshot.review->legacy_decisions[n++]});
                    snapshot.review->legacy_decisions.clear();
                }
                std::vector<CalcDocument::Decision> valid;
                for (const auto &decision : snapshot.review->decisions) {
                    size_t matches = 0;
                    for (const auto &part : plan)
                        if (part.conflict && part.identity == decision.identity) ++matches;
                    if (matches == 1 && (decision.choice == 'L' || decision.choice == 'D' || decision.choice == 'B'))
                        valid.push_back(decision);
                }
                snapshot.review->decisions = std::move(valid);
            }
            bool stale_review = false;
            if (snapshot.target.version) {
                auto state = CalcDocument::observe(snapshot.target.path);
                snapshot.conflict = state.conflict(snapshot.target);
                if (snapshot.review) stale_review = !state.matches({snapshot.target.path, snapshot.review->parent,
                                                                     snapshot.review->version});
            }
            if (!draft.discard()) return [this] { removal_failed(); };
            draft = std::move(lease);
            return [this, snapshot = std::move(snapshot), copy, stale_review, plan = std::move(plan)]() mutable {
                display_sheet(std::move(snapshot));
                if (sheet_.history_lost) report(Msg::recovered_worksheet_rows_and_input());
                if (stale_review) {
                    checkpoint();
                    invalidate_review();
                } else if (sheet_.review) {
                    changed_ = sheet_.target.version.has_value();
                    plan_ = std::move(plan);
                    part_ = 0;
                    return next_conflict(copy);
                } else if (changed_) {
                    checkpoint();
                    if (!copy) return compare();
                }
                if (copy) choose_output(prepare(Output::Review, sheet_.serialize()));
            };
        }, true);
    }

    void location_button(int row) {
        bool valid = row >= 0 && static_cast<size_t>(row) < locations_.size();
        actions_[0]->set_enabled(valid);
        actions_[0]->set_text(!valid || locations_[row].path != sheet_.target.path ? Msg::inspect_prompt() :
                              locations_[row].version ? Msg::compare_prompt() : Msg::recreate_prompt());
    }

    void show_locations(CalcDocument::Locations found, const CalcDocument::Observation &state) {
        locating_ = true;
        comparing_ = stale_ = false;
        external_ = {};
        preview_.reset();
        locations_.clear();
        bool missing = state.conflict(sheet_.target) == CalcDocument::BindingConflict::Missing;
        if (missing) locations_.push_back({sheet_.target.path, state.parent, std::nullopt});
        else if (!state.error) locations_.push_back({sheet_.target.path, state.parent, state.file});
        for (auto &file : found.matches) locations_.push_back(std::move(file));
        present_review([this, missing, unavailable = state.error, status = found.status](bool relabel) {
            std::vector<ListEntry> rows;
            if (missing) rows.push_back({Msg::recreate_from_local_rows_original(), sheet_.target.path, {}});
            else if (!unavailable) rows.push_back({Msg::compare_replacement_with_local_calculations(), sheet_.target.path, {}});
            for (size_t i = rows.size(); i < locations_.size(); ++i) {
                const auto &file = locations_[i];
                auto detail = file.version->changes == sheet_.target.version->changes ?
                    Msg::same_file_inspect_new_location() : Msg::same_file_version_changed();
                rows.push_back({file.path, detail, {}});
            }
            rows.push_back({status(), Msg::previous_path() + sheet_.target.path, {}});
            if (sheet_.edited) rows.push_back({Msg::unfinished_input_kept(), sheet_.input, {}});
            show_review(std::move(rows), missing ? Msg::worksheet_missing() : unavailable ? Msg::worksheet_unavailable() :
                        Msg::worksheet_replaced(), Msg::inspect_prompt(), Msg::locate_prompt(), Msg::save_copy_prompt(), relabel);
            location_button(review_->selected());
        });
    }

    void choose_location() {
        picker_ = std::make_shared<FilePicker>(Msg::locate_moved_worksheet(), false,
            recent_source_ ? recent_source_->path : sheet_.target.path, window());
        picker_->set_multiple(true);
        picker_->on_paths.connect([this](const auto &files) {
            if ((!locating_ && !recent_source_) || files.size() != 1)
                return dialog_->present(Msg::locate_worksheet, Msg::choose_one_worksheet, "OK", {});
            const auto &file = files.front();
            if (recent_source_) return reopen({file.path, file.parent, file.version}, *recent_source_);
            inspect_location({file.path, file.parent, file.version});
        });
        picker_->show();
    }

    void inspect_location(CalcDocument::Target file) {
        if (file.path == sheet_.target.path && file.version) return compare(file);
        if (!file.version || file.path.empty() || file.path.front() != '/' || file.path.size() > 4096 ||
            !Utf8::valid(file.path)) return dialog_->present(Msg::invalid_location, Msg::choose_another_file, "OK", {});
        command([this, file, local = sheet_](CalcDocument::Draft &) -> Action {
            Worksheet disk;
            disk.target = file;
            size_t line = 0;
            auto error = disk.load(line);
            if (!error.empty()) return [this, error] {
                dialog_->present(Msg::cannot_use_this_worksheet, error, "OK", {});
            };
            auto kind = CalcDocument::classify(local, disk, line != 0);
            return [this, kind, disk = std::move(disk)]() mutable {
                using CalcDocument::Relation;
                auto path = disk.target.path;
                if (kind == Relation::Unrelated) {
                    if (path != sheet_.target.path && sheet_.review)
                        return dialog_->present(Msg::unrelated_worksheet, Msg::cancel_the_current_merge_before, "OK", {});
                    return dialog_->present(Msg::different_file_and_base_rows, [path] { return Msg::possibly_unrelated_compare_with_local() + path; },
                        Msg::compare, [this, target = disk.target] { compare(target); });
                }
                auto title = kind == Relation::Copy ? Msg::matching_rows_different_file :
                             kind == Relation::Modified ? Msg::moved_worksheet_changed : Msg::same_worksheet_found;
                auto detail = kind == Relation::Modified ? Msg::keep_local_work_and_review :
                                     kind == Relation::Copy ? Msg::use_this_copy_for_future : Msg::use_this_location_for_future;
                dialog_->present(title, [detail, path] { return std::string(detail()) + "\n" + path; },
                    kind == Relation::Modified ? Msg::review : Msg::relink,
                    [this, kind, disk = std::move(disk)]() mutable { relink(std::move(disk), kind); });
            };
        });
    }

    void relink(Worksheet disk, CalcDocument::Relation kind) {
        auto next = sheet_;
        bool modified = kind == CalcDocument::Relation::Modified;
        next.target = disk.target;
        next.conflict = modified ? CalcDocument::BindingConflict::Modified : CalcDocument::BindingConflict::None;
        // Never bless unseen edits as a save baseline. Until reload or merge,
        // the old change counter forces even a later Save through comparison.
        if (modified) next.target.version = sheet_.target.version;
        else {
            next.base = std::move(disk.base);
            next.review.reset();
            if (kind == CalcDocument::Relation::Copy) next.pending_sync = false;
        }
        command([this, next = std::move(next), approved = disk.target, modified, from = sheet_.target]
                (CalcDocument::Draft &draft) mutable -> Action {
            auto result = CalcDocument::commit_binding(draft, next, approved);
            bool recorded = result != CalcDocument::BindingResult::Ready || modified || next.pending_sync ||
                            Recent::remember(approved, from);
            return [this, next = std::move(next), modified, result, recorded, from]() mutable {
                using CalcDocument::BindingResult;
                if (result == BindingResult::Stale || result == BindingResult::Failed)
                    return dialog_->present(Msg::location_not_changed, result == BindingResult::Stale ?
                        Msg::file_changed_locate_it_again : Msg::cannot_update_the_recovery_draft, "OK", {});
                recent_failed_ = !recorded;
                pending_move_ = modified || next.pending_sync ? from : CalcDocument::Target{};
                sheet_ = std::move(next);
                ++generation_;
                checkpoint_pending_ = false;
                draft_failed_ = result == BindingResult::RetrySync;
                changed_ = modified;
                bind_watch();
                locating_ = false;
                locations_.clear();
                refresh_title();
                if (modified) return compare();
                end_review();
            };
        }, true);
    }

    void compare(std::optional<CalcDocument::Target> replacement = {}) {
        changed_ = true;
        refresh_title();
        command([this, source = sheet_.target, base = sheet_.base, local = sheet_.expressions(),
                 generation = generation_, replacement](CalcDocument::Draft &) -> Action {
            const auto &path = replacement ? replacement->path : source.path;
            Worksheet external;
            external.target.path = path;
            auto state = CalcDocument::observe(path);
            if (replacement && !state.matches(*replacement)) return [this] {
                dialog_->present(Msg::file_changed, Msg::locate_the_worksheet_again, "OK", {});
            };
            if (!replacement && state.lost_binding(source)) {
                auto found = CalcDocument::locate(source);
                return [this, generation, state, found = std::move(found)]() mutable {
                    if (generation != generation_) {
                        observed_.reset();
                        return watch_.request();
                    }
                    note_disk(state);
                    show_locations(std::move(found), state);
                };
            }
            if (!state.error) external.target = {path, state.parent, state.file};
            size_t line = 0;
            std::vector<std::string> disk;
            auto error = state.error ? CalcDocument::failure(state.error) : external.load(line, &disk);
            CalcDocument::Merge plan;
            if (error.empty() && base) plan = CalcDocument::merge(*base, local, *external.base);
            return [this, external = std::move(external), line, disk = std::move(disk), error,
                    state, generation, plan = std::move(plan)]() mutable {
                if (generation != generation_) {
                    observed_.reset();
                    return watch_.request();
                }
                // A manually selected different object is only a comparison
                // until Reload or an explicit merge. Keep watching the source.
                bool alternate = external.target.path != sheet_.target.path;
                if (!alternate) note_disk(state);
                locating_ = false;
                locations_.clear();
                watch_.request();
                stale_ = false;
                changed_ = alternate || !state.matches(sheet_.target);
                refresh_title();
                if (sheet_.review && !state.lost_binding(sheet_.target)) {
                    if (!error.empty() || !state.matches(external.target)) return invalidate_review();
                    return resume_merge(std::move(external), std::move(plan));
                }
                compared_generation_ = generation_;
                plan_ = std::move(plan);
                external_ = std::move(external);
                external_change_ = line;
                auto path = external_.target.path;
                if (!error.empty()) external_ = {};
                comparing_ = true;
                present_review([this, disk = std::move(disk), error, path, links = state.links](bool relabel) {
                    show_comparison(disk, error, path, links, relabel);
                });
            };
        });
    }

    void show_comparison(const std::vector<std::string> &disk, const std::string &error,
                         const std::string &path, unsigned links, bool relabel) {
        std::vector<ListEntry> entries;
        if (path != sheet_.target.path)
            entries.push_back({Msg::different_file_reload_or_merge(), path, {}});
        if (!error.empty()) {
            entries.push_back({Msg::cannot_load_external_worksheet(), error, {}});
        } else {
            auto difference = [&](size_t i, size_t j) {
                bool has_local = i < sheet_.records.size(), has_disk = j < disk.size();
                std::string local = has_local ? sheet_.records[i].expression + " = " +
                                                sheet_.records[i].result : Msg::absent();
                std::string other = has_disk ? disk[j] : Msg::absent();
                if (local == other) return;
                local = CalcDocument::display_pair(local);
                other = CalcDocument::display_pair(other);
                // Keep the first changed token visible even for long expressions.
                size_t prefix = 0;
                while (prefix < std::min(local.size(), other.size()) && local[prefix] == other[prefix]) ++prefix;
                if (prefix > 18) {
                    auto start = Utf8::previous(local, prefix - 11);
                    local = "…" + local.substr(start);
                    other = "…" + other.substr(start);
                }
                entries.push_back({(has_local ? Msg::local() + std::to_string(i + 1) : Msg::local_detail()) + ": " + local,
                                   (has_disk ? Msg::disk() + std::to_string(j + 1) : Msg::disk_detail()) + ": " + other, {}});
            };
            // Walk the same alignment as the preview. A deletion must not
            // make every following calculation look like a replacement.
            size_t local = 0, remote = 0;
            auto group = [&](size_t left, size_t right) {
                for (size_t n = 0; n < std::max(left, right); ++n)
                    difference(n < left ? local + n : sheet_.records.size(), n < right ? remote + n : disk.size());
                local += left;
                remote += right;
            };
            if (!sheet_.base) group(sheet_.records.size(), disk.size());
            else for (const auto &part : plan_) {
                if (part.first == sheet_.base->size() && part.local_count && part.disk_count) {
                    entries.push_back({Msg::concurrent_appends(), Msg::keep_local_rows_followed_by(), {}});
                    group(part.local_count, 0);
                    group(0, part.disk_count);
                } else group(part.local_count, part.disk_count);
            }
            if (entries.empty()) entries.push_back({Msg::all_calculation_rows_match(), Msg::file_identity_or_formatting_changed(), {}});
        }
        if (links > 1 && external_.target.version)
            entries.insert(entries.begin(), {Msg::hard_links(links) + Msg::on_disk(),
                Msg::saving_after_review_will_ask(), {}});
        if (sheet_.edited) entries.push_back({sheet_.row_input ? Msg::back_finish_or_cancel_row() :
                                                               Msg::unfinished_input(), sheet_.input, {}});
        auto conflicts = std::count_if(plan_.begin(), plan_.end(), [](const auto &part) { return part.conflict; });
        auto title = !external_.target.version ? Msg::worksheet_unavailable_local_rows_kept() :
                     !unsaved() ? Msg::external_change_reload_from_disk() :
                     !sheet_.base ? Msg::external_change_no_base_save() :
                     Msg::external_change() + Msg::conflicts(conflicts);
        show_review(std::move(entries), title, Msg::save_copy_prompt(), Msg::reload_prompt(), conflicts ? Msg::resolve_prompt() : Msg::preview_prompt(), relabel);
        actions_[1]->set_enabled(external_.target.version.has_value());
        actions_[2]->set_enabled(unsaved() && external_.target.version && sheet_.base && !sheet_.row_input);
    }

    void resume_merge(Worksheet external, CalcDocument::Merge plan) {
        auto &review = *sheet_.review;
        std::vector<CalcDocument::Decision> kept;
        for (const auto &decision : review.decisions) {
            size_t matches = 0;
            for (const auto &part : plan)
                if (part.conflict && part.identity == decision.identity) ++matches;
            if (matches == 1) kept.push_back(decision);
        }
        review.decisions = std::move(kept);
        review.parent = external.target.parent;
        review.version = *external.target.version;
        review.disk = std::move(*external.base);
        plan_ = std::move(plan);
        stale_ = false;
        part_ = 0;
        next_conflict();
    }

    void next_conflict(bool export_copy = false) {
        comparing_ = false;
        checkpoint();
        compared_generation_ = generation_;
        while (part_ < plan_.size() && (!plan_[part_].conflict ||
               CalcDocument::decision_index(sheet_.review->decisions, plan_[part_].identity) <
               sheet_.review->decisions.size())) ++part_;
        if (part_ == plan_.size()) return preview_merge(export_copy);
        present_review([this, index = part_](bool relabel) { conflict_view(plan_[index], relabel); });
        if (export_copy) save(true, {}, true);
    }

    void conflict_view(const CalcDocument::Fragment &part, bool relabel) {
        std::vector<ListEntry> entries;
        for (size_t i = part.first; i < part.end; ++i)
            entries.push_back({Msg::base() + std::to_string(i + 1), display((*sheet_.base)[i]), {}});
        auto add = [&](const char *label, const auto &rows, const auto &other) {
            if (rows.empty()) entries.push_back({label, Msg::deleted_detail(), {}});
            for (size_t i = 0; i < rows.size(); ++i) {
                size_t prefix = 0;
                if (i < other.size() && rows[i] != other[i]) {
                    while (prefix < std::min(rows[i].size(), other[i].size()) && rows[i][prefix] == other[i][prefix])
                        ++prefix;
                }
                auto detail = display(rows[i]);
                if (prefix > 18) detail = "…" + detail.substr(Utf8::previous(detail, prefix - 11));
                entries.push_back({label, std::move(detail), {}});
            }
        };
        add(Msg::local_detail(), part.local, part.disk);
        add(sheet_.target.version ? Msg::disk_detail() : Msg::imported_disk_rows(), part.disk, part.local);
        bool gap = part.first == part.end;
        show_review(std::move(entries), std::string(gap ? Msg::insert_at_row() : Msg::conflict_at_row()) +
                    std::to_string(part.first + 1), Msg::use_local(), sheet_.target.version ? Msg::use_disk() : Msg::use_imported(), Msg::keep_both(), relabel);
        actions_[2]->set_enabled(!part.local.empty() && !part.disk.empty());
        actions_[3]->set_text(Msg::cancel());
    }

    void preview_merge(bool export_copy) {
        const auto &state = *sheet_.review;
        Worksheet next;
        if (sheet_.target.version) {
            next.target = {sheet_.target.path, state.parent, state.version};
            next.base = state.disk;
        }
        next.edited = sheet_.edited;
        next.input = sheet_.input;
        command([this, next = std::move(next), plan = plan_, decisions = state.decisions, export_copy]
                (CalcDocument::Draft &) mutable -> Action {
            bool valid = CalcDocument::render_merge(plan, decisions, next, [](const auto &expression, auto &result) {
                double value;
                if (!Expression(expression).evaluate(value)) return false;
                result = format_result(value);
                return true;
            });
            return [this, valid, next = std::move(next), export_copy]() mutable {
                preview_ = std::move(next);
                present_review([this, valid](bool relabel) { merge_view(valid, relabel); });
                if (export_copy) save(true, {}, true);
            };
        }, true);
    }

    void merge_view(bool valid, bool relabel) {
        std::vector<ListEntry> entries;
        if (valid) {
            for (const auto &row : preview_->records)
                entries.push_back({std::to_string(entries.size() + 1) + " · " + display(row.expression),
                                   "= " + display(row.result), {}});
            if (entries.empty()) entries.push_back({Msg::empty_worksheet(), Msg::all_calculations_removed(), {}});
            if (preview_->edited) entries.push_back({Msg::unfinished_input_kept_detail(), preview_->input, {}});
        } else entries.push_back({Msg::invalid_or_oversized_merge(), Msg::revise_choices_or_save_a(), {}});
        show_review(std::move(entries), Msg::merge_preview() + Msg::row_count(preview_->records.size()),
                    Msg::apply(), Msg::revise_prompt(), Msg::save_local_prompt(), relabel);
        actions_[0]->set_enabled(valid);
        actions_[1]->set_enabled(!sheet_.review->decisions.empty());
        actions_[3]->set_text(Msg::cancel());
    }

    // Stage the same history boundary for a merge and a reload (including a
    // different location). Publish rows, binding and history in one draft.
    void adopt_rows(Worksheet next, bool merging) {
        auto from = pending_move_.version || merging ? pending_move_ : sheet_.target;
        command([this, local = sheet_, next = std::move(next), merging, from,
                 corrected = external_change_ != 0](CalcDocument::Draft &draft) mutable -> Action {
            using CalcDocument::BindingResult;
            bool clean = !corrected;
            if (merging) {
                // Recovered reviews contain expressions only. Check the actual
                // saved results before marking an all-disk merge clean.
                clean = false;
                if (next.base && next.expressions() == *next.base) {
                    Worksheet disk;
                    disk.target = next.target;
                    size_t line = 0;
                    clean = disk.load(line).empty() && !line && disk.records == next.records;
                }
            }
            // A pending row edit cannot be retargeted by index after a reload.
            // Keep its text as an unfinished standalone calculation instead.
            next.input = local.edited ? local.input : std::string{};
            next.edited = local.edited && !next.input.empty();
            next.selection = local.selection;
            if (!local.history.exchange(local, next, clean)) return [this] {
                dialog_->present(Msg::worksheet_limit, Msg::cannot_apply_the_new_worksheet, "OK", {});
            };
            auto result = next.target.version ? CalcDocument::commit_binding(draft, next, next.target) :
                                               CalcDocument::store_snapshot(draft, next);
            if (result == BindingResult::Stale) return [this] { invalidate_review(); };
            if (result == BindingResult::Failed) return [this] {
                dialog_->present(Msg::worksheet_not_changed, Msg::cannot_update_the_recovery_draft, "OK", {});
            };
            bool recorded = !next.target.version || result != BindingResult::Ready || Recent::remember(next.target, from);
            return [this, next = std::move(next), result, recorded]() mutable {
                recent_failed_ = !recorded;
                sheet_.review.reset();
                end_review();
                display_sheet(std::move(next));
                draft_failed_ = result == BindingResult::RetrySync;
                refresh_title();
            };
        }, true);
    }

    void merge_at_location() {
        auto next = sheet_;
        auto approved = external_.target;
        // Preserve the original identity as a write guard if the review is
        // cancelled. Only the rendered merge adopts the new disk version.
        next.target.path = approved.path;
        next.target.parent = approved.parent;
        next.review = CalcDocument::MergeReview{approved.parent, *approved.version, *external_.base, {}, {}};
        command([this, next = std::move(next), approved](CalcDocument::Draft &draft) mutable -> Action {
            auto result = CalcDocument::commit_binding(draft, next, approved);
            return [this, next = std::move(next), result]() mutable {
                using CalcDocument::BindingResult;
                if (result == BindingResult::Stale) return invalidate_review();
                if (result == BindingResult::Failed)
                    return dialog_->present(Msg::location_not_changed, Msg::cannot_update_the_recovery_draft, "OK", {});
                if (!pending_move_.version) pending_move_ = sheet_.target;
                sheet_ = std::move(next);
                bind_watch();
                part_ = 0;
                next_conflict();
            };
        }, true);
    }

    void copy_history() {
        if (busy() || review_->is_visible() || !window()) return;
        const auto &indices = history_->selected_indices();
        if (indices.empty()) return report(Msg::select_history_rows_to_copy());
        // The history view runs newest first; clipboard text follows file order.
        std::vector<CalcDocument::Record> rows;
        rows.reserve(indices.size());
        for (auto it = indices.rbegin(); it != indices.rend(); ++it)
            rows.push_back(sheet_.records[sheet_.records.size() - 1 - *it]);
        if (!X11Backend::instance().copy_text(window()->backend_handle(), CalcDocument::encode_text(rows, false)))
            report(Msg::cannot_copy_calculations_to_the());
    }

    void cancel_paste() {
        if (!pasting_) return;
        pasting_ = false;
        X11Backend::instance().cancel_pastes(this);
        paste_rows_->set_text(Msg::paste_prompt());
    }

    void paste_history() {
        if (busy() || review_->is_visible() || !window()) return;
        if (pasting_) return cancel_paste();
        if (sheet_.edited) return report(Msg::finish_or_cancel_the_current());
        pasting_ = true;
        paste_rows_->set_text(Msg::cancel());
        X11Backend::instance().paste_data(window()->backend_handle(),
            {FileSelection::search_cut, FileSelection::native, FileSelection::gnome, FileSelection::uris},
            [this](std::optional<X11Backend::SelectionData> data) {
                if (!pasting_ || closed_) return;
                if (busy() || review_->is_visible() || sheet_.edited) return cancel_paste();
                if (!data) return paste_calculations();
                cancel_paste();
                if (!X11Backend::instance().selection_current(data->owner)) return report(Msg::clipboard_changed_paste_again());
                load_sheets({}, std::move(data));
            }, this);
    }

    void paste_calculations() {
        X11Backend::instance().paste_text(window()->backend_handle(),
            [this](X11Backend::PasteResult text) {
                if (!pasting_ || closed_) return;
                pasting_ = false;
                paste_rows_->set_text(Msg::paste_prompt());
                if (busy() || review_->is_visible() || sheet_.edited) return;
                if (!text) return report(Msg::cannot_read_text_from_the());
                command([this, bytes = std::move(*text)](CalcDocument::Draft &) -> Action {
                    CalcDocument::TextTransfer data;
                    auto error = Worksheet::preview_clipboard(bytes, data);
                    if (!error.empty()) return [this, error] { report(error); };
                    return [this, data = std::move(data)]() mutable { show_transfer(std::move(data), true); };
                }, true);
            }, this);
    }

    void transfer_heading() {
        auto count = review_->selected_indices().size();
        heading_ = (review_->clipboard ? std::string(Msg::clipboard()) : review_->importing() ?
                    std::string(Msg::import_label()) + " " + review_->transfer->format_name() : Msg::export_label()) +
                    " · " + std::to_string(count) + Msg::selected();
        const auto &data = *review_->transfer;
        if (review_->exporting_rows()) heading_ += std::string(data.csv ? " · " : " · TXT/TSV: ") + data.format_name();
        if (data.csv) heading_ += " · " + data.csv->description();
        if (data.tsv_point) heading_ += tsv_description(data.tsv_point);
        if (data.invalid) heading_ += " · " + Msg::invalid(data.invalid);
        if (data.mismatches) heading_ += " · " + std::to_string(data.mismatches) + Msg::recalculated_count();
        heading_ += Msg::ctrl_a_all_valid();
        actions_[0]->set_enabled(count != 0);
        actions_[1]->set_enabled(review_->launched_import || count != 0);
        if (review_->exporting_rows()) tools_[6]->set_enabled(count != 0 && !working_);
        update();
    }

    void show_transfer(CalcDocument::TextTransfer data, bool clipboard = false) {
        review_->transfer = std::move(data);
        review_->clipboard = clipboard;
        review_->set_multiple(true);
        transfer_view(false);
    }

    void transfer_view(bool relabel) {
        bool importing = review_->importing();
        bool csv = review_->transfer->csv.has_value();
        show_review(review_->transfer->entries(), {}, importing ? Msg::append() : csv ? "CSV…" : Msg::export_txt_prompt(),
                    importing ? Msg::replace_prompt() : csv ? "TXT/TSV" : Msg::export_tsv_prompt(),
                    importing || csv ? Msg::clear_selection() : "CSV…", relabel);
        if (!review_->transfer->issues.empty()) actions_[2]->set_text(Msg::problems());
        if (review_->launched_import) {
            actions_[0]->set_text(Msg::import_new());
            actions_[1]->set_text(Msg::cancel());
            if (!relabel) {
                std::vector<size_t> valid;
                const auto &rows = review_->transfer->rows;
                for (size_t i = 0; i < rows.size(); ++i)
                    if (!rows[i].result.empty()) valid.push_back(i);
                review_->restore_marks(valid);
            }
        } else if (!importing && !relabel) {
            if (!review_->export_marks.empty()) {
                review_->set_selected(static_cast<int>(review_->export_marks.front()));
                review_->restore_marks(review_->export_marks);
            } else review_->set_selected(-1);
        }
        actions_[3]->set_text(review_->clipboard ? Msg::cancel() : csv || review_->transfer->tsv_point ? "Format…" : Msg::encoding_prompt());
        transfer_heading();
    }

    void import_sheets() {
        if (busy() || review_->is_visible()) return;
        if (sheet_.edited) return report(Msg::finish_or_cancel_the_current());
        picker_ = std::make_shared<FilePicker>(std::string(Msg::import_worksheets_txt_tsv_or()) + " / CSV", false, "", window());
        picker_->set_multiple(true);
        picker_->on_paths.connect([this](const auto &files) {
            if (!files.empty()) load_sheets(files);
        });
        picker_->show();
    }

    void scan_sheets(const std::shared_ptr<CalcDocument::SheetImport> &plan, CalcDocument::Executor::Work work) {
        if (working_ || io_.fd() < 0) return report(Msg::worksheet_i_o_unavailable());
        scanning_ = plan->cancelled = std::make_shared<std::atomic<bool>>(false);
        int selected = review_->selected();
        present_review([this](bool relabel) {
            show_review({}, Msg::scan_project(), "", "", "", relabel);
            for (int i = 0; i < 3; ++i) actions_[i]->set_enabled(false);
            actions_[3]->set_text(Msg::cancel());
        });
        command([this, selected, work = std::move(work)](CalcDocument::Draft &draft) {
            auto done = work(draft);
            return [this, selected, done = std::move(done)] {
                bool cancelled = scanning_->load();
                scanning_.reset();
                if (batch_) show_sources(selected);
                else {
                    review_view_ = {};
                    review_->set_visible(false);
                    arrange(bounds());
                    input_->set_focus();
                    update();
                }
                if (!cancelled) done();
            };
        }, true);
    }

    void load_sheets(std::vector<FilePicker::OpenFile> files,
                     std::optional<X11Backend::SelectionData> data = {}, std::vector<std::string> paths = {}) {
        auto batch = std::make_shared<CalcDocument::SheetImport>();
        scan_sheets(batch, [this, batch, prior = batch_, files = std::move(files), data = std::move(data), paths = std::move(paths)]
                (CalcDocument::Draft &) mutable -> Action {
            std::string error;
            auto owner = data ? data->owner : 0;
            if (data) {
                error = CalcDocument::clipboard_sheets(*data, files);
                data.reset();
            }
            std::vector<CalcDocument::Target> inputs;
            if (prior) inputs = prior->roots;
            for (auto &path : paths) inputs.push_back({std::move(path), {}, std::nullopt});
            for (auto &file : files) inputs.push_back({std::move(file.path), file.parent, file.version});
            if (error.empty()) error = batch->prepare(inputs);
            if (!error.empty()) return [this, error] {
                dialog_->present(Msg::import_cancelled, error, "OK", {});
            };
            return [this, batch, owner] {
                if (owner && !X11Backend::instance().selection_current(owner))
                    return report(Msg::clipboard_changed_paste_again());
                if (batch->suggested_base.empty()) return read_sources(batch, owner);
                dialog_->present("files0", Msg::relative_paths,
                    Msg::manifest_folder, [this, batch, owner] { read_sources(batch, owner); },
                    Msg::choose_base, [this, batch, owner] {
                        picker_ = std::make_shared<FilePicker>(CalcDocument::polish() ? "Folder bazowy files0" : "files0 base folder",
                                                               false, batch->suggested_base, window());
                        picker_->choose_directory().connect([this, batch, owner](const std::string &path, file_version_t approved) {
                            read_sources(batch, owner, CalcDocument::SheetImport::Directory{path, approved});
                        });
                        picker_->show();
                    });
            };
        });
    }

    void read_sources(std::shared_ptr<CalcDocument::SheetImport> batch, Window_X11 owner,
                      std::optional<CalcDocument::SheetImport::Directory> base = {}) {
        scan_sheets(batch, [this, batch, owner, base, prior = batch_](CalcDocument::Draft &) {
            auto error = batch->load<Worksheet>(base, prior.get());
            return [this, batch, owner, error] {
                if (!error.empty()) return dialog_->present(Msg::import_cancelled, error, "OK", {});
                if (owner && !X11Backend::instance().selection_current(owner))
                    return report(Msg::clipboard_changed_paste_again());
                batch_ = batch;
                show_sources(0);
            };
        });
    }

    void source_button(int row) {
        if (row < 0 || static_cast<size_t>(row) >= batch_->sources.size()) return;
        const auto &source = batch_->sources[row];
        if (source.errors.count) {
            actions_[2]->set_text(!source.issues.empty() ? Msg::problems() : source.branch ? Msg::retry_project() : CalcDocument::polish() ? "Napraw…" : "Repair…");
            actions_[2]->set_enabled(true);
            return;
        }
        bool single = batch_->sources.size() == 1;
        actions_[2]->set_text(source.csv ? "CSV…" : source.encoding ? Msg::encoding_prompt() : single ? Msg::open_prompt() : Msg::move_up());
        actions_[2]->set_enabled(source.encoding || (single ? source.included && !source.errors.count && batch_->directories.empty() : row > 0));
    }

    void show_sources(int selected) {
        review_->transfer.reset();
        batch_->choosing_encoding.reset();
        batch_->preview.reset();
        source_view(selected, false);
    }

    void source_view(int selected, bool relabel) {
        std::vector<ListEntry> entries;
        size_t included = 0;
        for (const auto &source : batch_->sources) {
            auto label = source.included ? std::to_string(++included) : Msg::excluded();
            if (source.encoding) {
                if (source.csv) label += " · " + source.csv->description() + " · ";
                else if (source.tsv_point) label += tsv_description(source.tsv_point) + " · ";
                else label += CalcDocument::import_suffix(source.target.path, ".tsv") ? " · TSV · " : " · TXT · ";
                label += CalcDocument::encoding_name(*source.encoding);
            } else label += Msg::worksheet();
            if (source.errors.count) label += " · " + Msg::invalid(source.errors.count);
            label += " · " + Msg::valid(source.rows.size()) + " · " +
                     source.target.path.substr(source.target.path.rfind('/') + 1);
            entries.push_back({std::move(label), source.errors.count ? source.errors.first + " · " + source.target.path : source.target.path, {}});
        }
        auto title = Msg::import_order() + Msg::sources_selected(included);
        if (batch_->overlaps) title += std::string(" · ") + Msg::overlap() + ": " + std::to_string(batch_->overlaps);
        show_review(std::move(entries), title,
                    Msg::preview_import_prompt(), Msg::include_exclude(), Msg::move_up(), relabel);
        if (!relabel) review_->set_selected(selected);
        actions_[0]->set_enabled(included != 0);
        source_button(selected);
    }

    void preview_sheets() {
        command([this, batch = batch_, local = sheet_](CalcDocument::Draft &) -> Action {
            std::vector<size_t> stale;
            for (size_t i = 0; i < batch->sources.size(); ++i) {
                const auto &source = batch->sources[i];
                if (!source.included || (source.errors.count && source.issues.empty()) || batch->available(source)) continue;
                if (source.encoding && CalcDocument::exchange_document(source.target.path)) return [this, i] {
                    show_sources(i);
                    dialog_->present(Msg::cannot_preview, Msg::changed_import, Msg::recheck,
                        [this, i] { start_repair(i); recheck_source(); }, Msg::choose_file, [this, i] { replace_source(i); });
                };
                stale.push_back(i);
            }
            if (!batch->current_project()) return [this] {
                show_sources(0);
                dialog_->present(Msg::import_cancelled, Msg::source_or_worksheet_changed_check,
                                 Msg::retry_project, [this] { load_sheets({}); });
            };
            if (!stale.empty()) return [this, stale] {
                for (auto i : stale) {
                    auto &source = batch_->sources[i];
                    source.rows.clear();
                    source.encoding.reset();
                    source.errors = {1, Msg::file_unavailable_or_changed_select()};
                }
                show_sources(stale.front());
            };
            auto preview = batch->render(local);
            return [this, preview = std::move(preview)]() mutable {
                batch_->preview = std::move(preview);
                sheet_preview_view(false);
            };
        }, true);
    }

    void sheet_preview_view(bool relabel) {
        const auto &preview = *batch_->preview;
        auto title = Msg::row_count(preview.result_rows) + " · " + std::to_string(preview.result_bytes) + " B · +" +
                     std::to_string(preview.rows.size());
        if (preview.skipped) title += (CalcDocument::polish() ? " · pominięte duplikaty: " : " · duplicates skipped: ") +
                                      std::to_string(preview.skipped);
        if (preview.invalid) title += " · " + Msg::invalid(preview.invalid) + Msg::exclude_invalid_sheets();
        if (preview.overflow) title = Msg::worksheet_limit_exceeded_detail() + title;
        show_review(batch_->preview_entries(), title, Msg::append(), preview.unique ? Msg::keep_duplicates() : Msg::skip_duplicates(),
                    Msg::sheets_prompt(), relabel);
        actions_[0]->set_enabled(preview.ready());
        if (batch_->preview_issue(review_->selected())) actions_[2]->set_text(Msg::problems());
    }

    void update_source(size_t row, CalcDocument::ImportSource source) {
        std::swap(source, batch_->sources[row]);
        auto limit = batch_->check_limits();
        if (!limit.empty()) {
            std::swap(source, batch_->sources[row]);
            return dialog_->present(Msg::import_limit, limit, "OK", {});
        }
        show_sources(row);
    }

    void replace_source(size_t row) {
        const auto &path = batch_->sources[row].target.path;
        picker_ = std::make_shared<FilePicker>(CalcDocument::polish() ? "Wybierz arkusz ponownie" : "Reselect worksheet",
            false, !path.empty() && path.front() == '/' ? CalcDocument::folder(path) : "", window());
        picker_->set_multiple(true);
        picker_->on_paths.connect([this, row](const auto &files) {
            if (files.size() != 1) return dialog_->present(Msg::cannot_preview,
                Msg::one_sheet, "OK", {});
            const auto &file = files.front();
            command([this, batch = batch_, row, target = CalcDocument::Target{file.path, file.parent, file.version}]
                    (CalcDocument::Draft &) -> Action {
                CalcDocument::ImportSource candidate;
                candidate.target = target;
                candidate.included = batch->sources[row].included;
                auto error = batch->replacement<Worksheet>(row, candidate);
                if (!error.empty()) return [this, error] { dialog_->present(Msg::cannot_preview, error, "OK", {}); };
                return [this, row, candidate = std::move(candidate)]() mutable { update_source(row, std::move(candidate)); };
            }, true);
        });
        picker_->show();
    }

    std::optional<CalcDocument::ImportRepair> repair_;
    std::vector<pid_t> editors_;

    void start_repair(size_t index, size_t problem = 0) {
        auto &state = repair_.emplace();
        state.index = index;
        const auto &marks = review_->selected_indices();
        state.marks.assign(marks.begin(), marks.end());
        review_->set_multiple(false);
        repair_view(false);
        review_->set_selected(problem);
    }

    void repair_view(bool relabel) {
        const auto *source = batch_ ? &batch_->sources[repair_->index] : nullptr;
        const auto &target = source ? source->target : review_->transfer->source;
        const auto &issues = source ? source->issues : review_->transfer->issues;
        auto invalid = source ? source->errors.count : review_->transfer->invalid;
        auto name = target.path.substr(target.path.rfind('/') + 1);
        if (repair_->revision) {
            const auto &data = *repair_->revision;
            const auto &rows = source ? source->rows : review_->transfer->rows;
            auto valid = source ? rows.size() : rows.size() - invalid;
            auto title = Msg::valid(valid) + " → " + Msg::valid(data.rows.size() - data.invalid) + " · " +
                         Msg::invalid(invalid) + " → " + Msg::invalid(data.invalid) + " · " + name;
            if (!CalcDocument::same(*target.version, *data.source.version))
                title = std::string(Msg::replaced_source()) + " · " + title;
            show_review(repair_->differences(rows, issues), title, Msg::accept_preview(), Msg::recheck(), "", relabel);
            actions_[2]->set_enabled(false);
            return;
        }
        std::vector<ListEntry> entries;
        for (const auto &issue : issues) entries.push_back({issue.location(), issue.reason(), {}});
        if (issues.empty()) entries.push_back({Msg::changed_import(), target.path, {}});
        auto title = Msg::invalid(invalid) + " · " + std::to_string(issues.size()) + "/" + std::to_string(invalid) + " · " + name;
        show_review(std::move(entries), title, "SzpontEdit", Msg::recheck(), source ? "Format…" : Msg::clear_selection(), relabel);
        actions_[0]->set_enabled(!issues.empty());
    }

    void recheck_source() {
        auto index = repair_->index;
        CalcDocument::TextTransfer data;
        if (batch_) {
            const auto &old = batch_->sources[index];
            data.source = old.target;
            data.encoding = *old.encoding;
            data.csv = old.csv;
            data.tsv_point = old.tsv_point;
        } else {
            const auto &old = *review_->transfer;
            data.source = old.source;
            data.encoding = old.encoding;
            data.csv = old.csv;
            data.tsv_point = old.tsv_point;
        }
        command([this, index, batch = batch_, data = std::move(data)](CalcDocument::Draft &) mutable -> Action {
            auto original = data.source;
            data.source.version.reset();
            auto error = CalcDocument::SheetImport::pin(data.source);
            if (error.empty() && !CalcDocument::same(original.parent, data.source.parent)) error = CalcDocument::failure(EAGAIN);
            if (error.empty() && batch) error = batch->check_revision(index, data.source);
            bool native = false;
            if (error.empty()) error = Worksheet::preview_file(data, &native);
            if (error.empty() && (native || !current_exchange(data.source))) error = Msg::file_unavailable_or_changed_select();
            return [this, error, data = std::move(data)]() mutable {
                if (!error.empty()) return dialog_->present(Msg::cannot_preview, error, "OK", {});
                repair_->revision = std::move(data);
                repair_view(false);
            };
        }, true);
    }

    void accept_revision() {
        const auto &target = repair_->revision->source;
        if (!current_exchange(target)) return dialog_->present(Msg::cannot_preview, Msg::changed_import,
                                                               Msg::recheck, [this] { recheck_source(); });
        if (batch_) {
            size_t row = repair_->index;
            auto candidate = batch_->sources[row];
            candidate.adopt(std::move(*repair_->revision));
            repair_->revision.reset();
            std::swap(candidate, batch_->sources[row]);
            auto error = batch_->check_limits();
            if (!error.empty()) {
                std::swap(candidate, batch_->sources[row]);
                repair_view(false);
                return dialog_->present(Msg::import_limit, error, "OK", {});
            }
            const auto &parent = batch_->sources[row].target.parent;
            for (auto &dir : batch_->directories)
                if (dir.scanned && CalcDocument::same(dir.version, parent)) dir.version = parent;
            repair_.reset();
            return show_sources(row);
        }
        auto data = std::move(*repair_->revision);
        repair_.reset();
        show_transfer(std::move(data));
    }

    void repair_action(int action) {
        if (action == 1) return recheck_source();
        if (repair_->revision) {
            if (!action) return accept_revision();
            repair_->revision.reset();
            return repair_view(false);
        }
        auto index = repair_->index;
        if (!action) {
            const auto *source = batch_ ? &batch_->sources[index] : nullptr;
            const auto &issues = source ? source->issues : review_->transfer->issues;
            auto row = static_cast<size_t>(review_->selected());
            if (row >= issues.size()) return;
            auto file = source ? source->target : review_->transfer->source;
            // A sibling save can advance the parent token. Pin again with the
            // original file version so positions never follow a replacement.
            if (!CalcDocument::SheetImport::pin(file).empty()) return dialog_->present(Msg::cannot_preview, Msg::changed_import,
                                                                  Msg::recheck, [this] { recheck_source(); });
            using Handoff = CalcDocument::Handoff;
            Handoff editor{file, {}, CalcDocument::import_suffix(file.path, ".csv") ? Handoff::Kind::Csv : Handoff::Kind::Tsv};
            auto pos = issues[row].at;
            auto pid = editor.launch(Handoff::Action::Edit, pos.line, pos.column);
            if (pid < 0) return dialog_->present(Msg::cannot_preview, Msg::edit_failed, "OK", {});
            editors_.push_back(pid);
            return;
        }
        auto marks = std::move(repair_->marks);
        repair_.reset();
        if (batch_) {
            show_sources(index);
            if (action == 2) dialog_->present(Msg::repair_source, batch_->sources[index].target.path,
                "Format…", [this, index] { source_format(index); }, Msg::choose_file, [this, index] { replace_source(index); });
            return;
        }
        review_->set_multiple(true);
        transfer_view(false);
        review_->set_selected(-1);
        if (action != 2) review_->restore_marks(marks);
        transfer_heading();
    }

    void source_format(size_t row) {
        const auto &source = batch_->sources[row];
        batch_->choosing_encoding = row;
        choose_encoding(source.target, *source.encoding, false, source.csv, source.tsv_point,
                        source.rows.empty() && source.issues.empty());
    }

    void sheet_action(int action) {
        if (batch_->choosing_encoding) {
            size_t row = *batch_->choosing_encoding;
            if (action == 3) return show_sources(row);
            if (action == 1 && row) {
                std::swap(batch_->sources[row], batch_->sources[row - 1]);
                return show_sources(row - 1);
            }
            int index = review_->selected();
            if (action || index < 0 || static_cast<size_t>(index) >= std::size(import_formats_)) return;
            command([this, row, source = batch_->sources[row], csv = review_->transfer->csv,
                     point = review_->transfer->tsv_point, encoding = import_formats_[index].encoding]
                    (CalcDocument::Draft &) mutable -> Action {
                source.csv = csv;
                source.tsv_point = point;
                auto error = source.read_text<Worksheet>(encoding);
                if (error.empty()) remember_exchange(source, encoding);
                return [this, row, error, source = std::move(source)]() mutable {
                    if (!error.empty()) return dialog_->present(Msg::cannot_preview, error, "OK", {});
                    update_source(row, std::move(source));
                };
            }, true);
            return;
        }
        if (batch_->preview) {
            if (action == 2) {
                if (auto problem = batch_->preview_issue(review_->selected()))
                    return start_repair(problem->first, problem->second);
            }
            if (action == 2) return show_sources(0);
            if (action == 1) {
                batch_->unique = !batch_->unique;
                return preview_sheets();
            }
            const auto &preview = *batch_->preview;
            if (preview.ready()) confirm_csv(preview.rows, false, preview.csv_changes, 0);
            return;
        }
        if (!action) return preview_sheets();
        auto &sources = batch_->sources;
        int row = review_->selected();
        if (row < 0 || static_cast<size_t>(row) >= sources.size()) return;
        if (action == 1) sources[row].included = !sources[row].included;
        else if (sources[row].errors.count) {
            if (!sources[row].issues.empty()) return start_repair(row);
            if (sources[row].branch) return load_sheets({});
            if (!sources[row].encoding) return replace_source(row);
            return dialog_->present(Msg::repair_source, sources[row].errors.first,
                sources[row].csv ? Msg::Message{"CSV…", "CSV…"} : Msg::encoding_prompt, [this, row] { source_format(row); },
                Msg::choose_file, [this, row] { replace_source(row); });
        } else if (sources[row].encoding) return source_format(row);
        else if (sources.size() == 1) {
            if (!sources.front().included || sources.front().errors.count || !batch_->directories.empty()) return;
            auto target = sources.front().target;
            auto manifest = batch_->manifests.empty() ? CalcDocument::Target{} : batch_->manifests.front();
            end_review();
            return confirm([this, target, manifest] { open_sheet(target, true, {}, false, manifest); });
        } else if (row > 0) {
            std::swap(sources[row], sources[row - 1]);
            --row;
        }
        show_sources(row);
    }

    using Encoding = CalcDocument::TextEncoding;
    struct Format { Encoding encoding; bool bom; };
    static constexpr Format import_formats_[]{{Encoding::Auto, false}, {Encoding::Utf8, false},
        {Encoding::Utf16LE, false}, {Encoding::Utf16BE, false}, {Encoding::Windows1250, false}, {Encoding::Iso88592, false}};
    static constexpr Format export_formats_[]{{Encoding::Utf8, false}, {Encoding::Utf8, true},
        {Encoding::Utf16LE, true}, {Encoding::Utf16BE, true}, {Encoding::Windows1250, false}, {Encoding::Iso88592, false}};

    static std::string tsv_description(char point) {
        return std::string(CalcDocument::polish() ? " · TSV · liczby: 1" : " · TSV · numbers: 1") + point + "25";
    }

    void csv_options() {
        heading_ = review_->transfer->csv->description() +
            (CalcDocument::polish() ? " · wyrażenie / wynik · wybierz kodowanie" : " · expression / result · choose encoding");
        actions_[2]->set_text(CalcDocument::polish() ? "Zmień separatory" : "Change separators");
        actions_[2]->set_enabled(true);
        update();
    }

    static auto exchange_slot(bool importing, bool csv, char point) {
        using namespace CalcDocument::Exchange;
        if (!importing) return csv ? CsvOut : TextOut;
        return csv ? CsvIn : point ? TsvIn : TextIn;
    }

    template<class Transfer>
    static void remember_exchange(const Transfer &data, Encoding encoding, std::optional<bool> export_bom = {}) {
        auto slot = exchange_slot(!export_bom.has_value(), bool(data.csv), data.tsv_point);
        CalcDocument::Exchange::Format choice{encoding, export_bom.value_or(false), data.csv ? data.csv->column : char{},
                                              data.csv ? data.csv->point : data.tsv_point};
        CalcDocument::Exchange::update([&](auto &profiles) {
            if (profiles[slot] == choice) return false;
            profiles[slot] = choice;
            return true;
        });
    }

    static void exchange_defaults(CalcDocument::TextTransfer &data) {
        CalcDocument::Exchange::Profiles profiles{};
        if (!CalcDocument::Exchange::capture(profiles)) return;
        if (auto f = profiles[exchange_slot(!data.source.path.empty(), bool(data.csv), data.tsv_point)]) {
            data.encoding = f->encoding;
            data.utf8_bom = f->bom;
            if (data.csv) data.csv = CalcDocument::CsvFormat{f->column, f->point};
            if (data.tsv_point) data.tsv_point = f->point;
        }
    }

    void choose_encoding(CalcDocument::Target source = {}, Encoding previous = Encoding::Auto, bool bom = false,
                         std::optional<CalcDocument::CsvFormat> csv = {}, char tsv_point = 0, bool defaults = false) {
        if (review_->exporting_rows()) remember_export_marks();
        auto &data = review_->transfer.emplace();
        data.source = std::move(source);
        data.csv = csv;
        if (!data.csv && CalcDocument::import_suffix(data.source.path, ".csv")) data.csv.emplace();
        if (!data.csv && (review_->launched_import || CalcDocument::import_suffix(data.source.path, ".tsv")))
            data.tsv_point = tsv_point ? tsv_point : CalcDocument::polish_numbers() ? ',' : '.';
        data.encoding = previous;
        data.utf8_bom = bom;
        if (defaults || (!csv && !tsv_point && previous == Encoding::Auto)) exchange_defaults(data);
        review_->set_multiple(false);
        encoding_view(false, data.encoding, data.utf8_bom);
    }

    void encoding_view(bool relabel, Encoding previous = Encoding::Auto, bool bom = false) {
        bool importing = review_->importing();
        std::vector<ListEntry> entries;
        int selected = 0;
        for (auto format : importing ? import_formats_ : export_formats_) {
            auto encoding = format.encoding;
            if (encoding == previous && (importing || encoding != Encoding::Utf8 || format.bom == bom))
                selected = static_cast<int>(entries.size());
            const char *detail = "";
            if (encoding == Encoding::Auto) detail = Msg::single_byte_encodings_require_manual();
            else if (!CalcDocument::code_page(encoding))
                detail = importing ? Msg::with_or_without_bom() : format.bom ? Msg::with_bom() : Msg::without_bom();
            entries.push_back({CalcDocument::encoding_name(encoding), detail, {}});
        }
        show_review(std::move(entries), importing ? Msg::import_choose_source_encoding() : Msg::export_choose_encoding(),
                    importing ? Msg::preview() : Msg::select_rows(), "", "", relabel);
        if (!relabel) review_->set_selected(selected);
        bool movable = batch_ && batch_->choosing_encoding.value_or(0) > 0;
        if (movable) actions_[1]->set_text(Msg::move_up());
        actions_[1]->set_enabled(movable);
        actions_[2]->set_enabled(false);
        if (review_->transfer->csv) csv_options();
        if (auto point = review_->transfer->tsv_point) {
            heading_ += tsv_description(point);
            actions_[2]->set_text(Msg::decimal_mark());
            actions_[2]->set_enabled(true);
        }
        if (review_->launched_import) actions_[3]->set_text(Msg::cancel());
    }

    void import_text() {
        if (busy() || review_->is_visible()) return;
        if (sheet_.edited) return report(Msg::finish_or_cancel_the_current());
        picker_ = std::make_shared<FilePicker>(Msg::import_calculations(), false, "", window(),
            std::vector<FilePicker::Filter>{{"TXT / TSV / CSV", {"txt", "tsv", "csv"}}});
        picker_->set_multiple(true);
        picker_->on_paths.connect([this](const auto &files) {
            if (files.empty()) return;
            if (files.size() != 1 || CalcDocument::import_suffix(files.front().path, ".files0")) return load_sheets(files);
            const auto &file = files.front();
            choose_encoding({file.path, file.parent, file.version});
        });
        picker_->show();
    }

    void preview_encoding() {
        int index = review_->selected();
        if (index < 0) return;
        CalcDocument::TextTransfer data;
        data.source = review_->transfer->source;
        data.csv = review_->transfer->csv;
        data.tsv_point = review_->transfer->tsv_point;
        const auto &formats = review_->importing() ? import_formats_ : export_formats_;
        if (static_cast<size_t>(index) >= std::size(formats)) return;
        data.encoding = formats[index].encoding;
        data.utf8_bom = data.encoding == Encoding::Utf8 && formats[index].bom;
        if (!review_->importing()) {
            remember_exchange(data, data.encoding, data.utf8_bom);
            return show_export(std::move(data));
        }
        command([this, data = std::move(data), launched = review_->launched_import](CalcDocument::Draft &) mutable -> Action {
            auto requested = data.encoding;
            if (launched && !current_exchange(data.source)) return [this, requested] { changed_import(requested); };
            bool native = false;
            auto error = Worksheet::preview_file(data, launched ? &native : nullptr);
            if (launched && !current_exchange(data.source)) return [this, requested] { changed_import(requested); };
            if (native) return [this, source = data.source] {
                end_review();
                open_sheet(source);
            };
            if (!error.empty()) return [this, error] { dialog_->present(Msg::cannot_preview, error, "OK", {}); };
            remember_exchange(data, requested);
            return [this, data = std::move(data)]() mutable { show_transfer(std::move(data)); };
        }, true);
    }

    static bool current_exchange(const CalcDocument::Target &file) {
        return CalcDocument::local_import_path(file.path) && CalcDocument::check_picked_target(file).empty() &&
               CalcDocument::observe(file.path).matches(file);
    }

    void changed_import(Encoding encoding) {
        const auto &data = *review_->transfer;
        dialog_->present(Msg::cannot_preview, [path = data.source.path] { return std::string(Msg::changed_import()) + "\n" + path; },
            Msg::reload, [this, path = data.source.path, encoding, csv = data.csv, point = data.tsv_point] {
                command([this, path, encoding, csv, point](CalcDocument::Draft &) -> Action {
                    CalcDocument::Target source{path, {}, {}};
                    auto error = CalcDocument::SheetImport::pin(source);
                    if (!error.empty()) return [this, error] { dialog_->present(Msg::cannot_preview, error, "OK", {}); };
                    return [this, source, encoding, csv, point] {
                        choose_encoding(source, encoding, false, csv, point);
                        preview_encoding();
                    };
                }, true);
            });
    }

    void apply_import(std::vector<CalcDocument::Record> rows, bool replace) {
        // Prepare the single history entry off the live sheet. Only expose it
        // once the corresponding recovery snapshot has been published.
        std::vector<CalcDocument::Target> sources;
        bool restoring = version_index_.has_value();
        if (restoring) sources.push_back(sheet_.target);
        else if (batch_) {
            sources = batch_->preview->sources;
            if (sheet_.target.version) sources.push_back(sheet_.target);
        }
        else if (!review_->clipboard) sources.push_back(review_->transfer->source);
        bool launched = review_->launched_import;
        command([this, batch = batch_, sources = std::move(sources), next = launched ? Worksheet{} : sheet_,
                 rows = std::move(rows), replace, restoring, launched]
                (CalcDocument::Draft &draft) mutable -> Action {
            size_t count = next.records.size();
            size_t last = rows.empty() ? 0 : (replace ? 0 : count) + rows.size() - 1;
            if (!next.history.replace(next, replace ? 0 : count, replace ? count : 0, std::move(rows), next.selection, last))
                return [this] { dialog_->present(Msg::worksheet_limit, Msg::select_fewer_calculations, "OK", {}); };
            next.input = next.records.empty() ? "" : next.records.back().result;
            bool stale = (batch && !batch->current_inputs()) || (launched && !current_exchange(sources.front()));
            auto status = stale ? CalcDocument::BindingResult::Stale : CalcDocument::commit_import(draft, next, sources);
            return [this, status, restoring, next = std::move(next)]() mutable {
                using CalcDocument::BindingResult;
                if (!batch_ && status == BindingResult::Stale && review_->transfer &&
                    CalcDocument::exchange_document(review_->transfer->source.path))
                    return dialog_->present(Msg::cannot_preview, Msg::changed_import, Msg::recheck,
                        [this] { start_repair(0); recheck_source(); });
                if (review_->launched_import && status == BindingResult::Stale)
                    return changed_import(review_->transfer->encoding);
                if (restoring && status == BindingResult::Stale) {
                    end_review();
                    return compare();
                }
                if (batch_ && status == BindingResult::Stale) show_sources(0);
                if (status == BindingResult::Stale || status == BindingResult::Failed)
                    return dialog_->present(restoring ? Msg::restore_cancelled : Msg::import_cancelled, status == BindingResult::Stale ?
                        Msg::source_or_worksheet_changed_check : Msg::cannot_store_the_recovery_draft, "OK", {});
                end_review();
                sheet_ = std::move(next);
                ++generation_;
                checkpoint_pending_ = false;
                draft_failed_ = status == BindingResult::RetrySync;
                result_ = sheet_.input;
                input_->set_text(display(result_));
                error_.clear();
                refresh_history();
            };
        }, true);
    }

    using Output = CalcDocument::Output;
    enum class Approval { Binding, Picker, SyncOnly };
    struct Publication : CalcDocument::ExportData {
        uint64_t generation{};
        Action after{};
        bool recovery_copy{};
    };
    using Image = std::shared_ptr<const Publication>;

    void keep_draft() {
        command([this, snapshot = sheet_](CalcDocument::Draft &draft) -> Action {
            std::string detail;
            if (!draft.store(snapshot, nullptr, &detail)) return [this, detail] {
                dialog_->present(Msg::cannot_keep_draft, detail.empty() ? Msg::save_a_copy_or_retry() : detail,
                    Msg::retry_launch, [this] { keep_draft(); }, Msg::save_copy_prompt, [this] { rescue_draft(); });
            };
            return [this] { closed_ = true; window()->close(); };
        }, true);
    }

    void rescue_draft() {
        auto image = std::make_shared<Publication>();
        image->generation = generation_;
        image->mode = Output::Work;
        image->recovery_copy = true;
        image->bytes = CalcDocument::Portable::encode(sheet_);
        if (image->bytes.empty()) return report(Msg::working_copy_exceeds_the_format());
        rescue(image);
    }

    Image prepare(Output mode, std::string bytes, Action after = {}) const {
        auto image = std::make_shared<Publication>();
        image->mode = mode;
        image->generation = generation_;
        image->bytes = std::move(bytes);
        image->after = std::move(after);
        return image;
    }

    void begin_export(Output mode, std::string bytes) {
        if (pending_) return pending_export();
        auto image = std::make_shared<Publication>();
        image->mode = mode;
        image->bytes = std::move(bytes);
        image->source = sheet_.target;
        if (getentropy(&image->id, sizeof(image->id))) return report(CalcDocument::failure(errno));
        if (mode == Output::Work) {
            image->marks = sheet_.marks;
            if (image->marks.empty() && sheet_.selection < sheet_.records.size())
                image->marks.push_back(sheet_.records.size() - 1 - sheet_.selection);
        } else {
            const auto &marks = review_->selected_indices();
            image->marks.assign(marks.begin(), marks.end());
            if (mode != Output::Rows) {
                const auto &format = *review_->transfer;
                image->encoding = format.encoding;
                image->bom = format.utf8_bom;
                if (format.csv) image->csv = *format.csv;
            }
            end_review();
        }
        pending_ = image;
        refresh_title();
        checkpoint_export(image);
    }

    void checkpoint_export(Image image) {
        if (image != pending_) return;
        command([this, image](CalcDocument::Draft &) {
            std::string detail;
            bool stored = journal_.store(*image, {}, {}, false, &detail);
            return [this, image, stored, detail] {
                durable_export_ = stored;
                if (!stored) return retry_write(image, detail.empty() ? Msg::journal_full() : detail,
                    [this, image] { checkpoint_export(image); });
                choose_output(image);
            };
        }, true);
    }

    void clear_export() {
        pending_.reset();
        sync_export_ = {};
        durable_export_ = false;
        refresh_title();
    }

    void remove_export(bool closing) {
        command([this, closing](CalcDocument::Draft &) -> Action {
            if (!journal_.discard()) return [this] {
                durable_export_ = false;
                report(Msg::export_cleanup());
            };
            return [this, closing] {
                clear_export();
                if (closing) window()->close();
            };
        }, true);
    }

    void pending_export(bool closing = false) {
        auto image = pending_;
        auto description = [this, image, closing] {
            auto detail = image->description() + "\n#" + std::to_string(image->id);
            if (sync_export_.version) detail += "\n" + sync_export_.path;
            if (!durable_export_) detail = Msg::volatile_export() + std::string("\n") + detail;
            if (closing) detail = Msg::close_export() + std::string("\n") + detail;
            return detail;
        };
        dialog_->present(Msg::pending_export, description,
            closing ? Msg::keep_export : sync_export_.version ? Msg::retry_sync : Msg::save_elsewhere_prompt,
            [this, image, closing] {
                if (pending_ != image) return;
                if (closing) {
                    if (durable_export_) { keeping_export_ = true; return window()->close(); }
                    return command([this, image, sync = sync_export_](CalcDocument::Draft &) -> Action {
                        if (!journal_.store(*image, sync, {}, sync.version.has_value()))
                            return [this] { pending_export(); };
                        return [this] {
                            durable_export_ = keeping_export_ = true;
                            window()->close();
                        };
                    }, true);
                }
                if (sync_export_.version) return write_export(sync_export_, image, true);
                choose_output(image);
            }, Msg::discard, [this, closing, image] {
                dialog_->present(Msg::pending_export, Msg::forget_export, Msg::discard, [this, closing, image] {
                    if (pending_ == image) remove_export(closing);
                });
            });
    }

    bool valid_image(const Image &image) {
        if (image->independent() && !image->recovery_copy) return image == pending_;
        if (generation_ == image->generation) return true;
        dialog_->present(Msg::worksheet_changed, Msg::prepare_the_save_or_export, "OK", {});
        return false;
    }

    void templates() {
        if (busy() || review_->is_visible()) return;
        dialog_->present(Msg::worksheet_templates, Msg::browse_account_templates_or_save,
            Msg::browse_prompt, [this] { pick_template(); }, Msg::save_as_template_prompt, [this] {
                if (sheet_.records.empty()) return report(Msg::calculate_a_row_before_saving());
                pick_template(prepare(Output::Template, sheet_.serialize()));
            });
    }

    void pick_template(Image image = {}) {
        command([this, image](CalcDocument::Draft &) -> Action {
            CalcDocument::TemplateFolder location;
            if (!location.resolve()) return [this] { report(Msg::account_templates_folder_disabled_or()); };
            if (image) {
                Worksheet verified;
                auto error = CalcDocument::parse_template(image->bytes, verified);
                if (!error.empty()) return [this, error] { report(error); };
            }
            return [this, image, location] {
                if (image) return choose_output(image, location);
                picker_ = std::make_shared<FilePicker>(Msg::browse_worksheet_templates(), false, location.path, window(),
                    std::vector<FilePicker::Filter>{{Msg::szpontcalc_worksheets(), {"txt"}}});
                picker_->set_multiple(true);
                picker_->on_paths.connect([this, location](const auto &files) {
                    if (files.size() != 1) return report(Msg::choose_one_template());
                    const auto &file = files.front();
                    CalcDocument::Target source{file.path, file.parent, file.version};
                    if (!location.contains(source)) return report(Msg::choose_a_file_in_the());
                    dialog_->present(Msg::use_template, [source] { return Msg::new_creates_an_untitled_copy() + source.path; },
                        Msg::new_from_template, [this, source] { use_template(source, false); },
                        Msg::edit_original, [this, source] { use_template(source, true); });
                });
                picker_->show();
            };
        });
    }

    void use_template(CalcDocument::Target source, bool edit) {
        confirm([this, source, edit] {
            command([this, source, edit](CalcDocument::Draft &draft) mutable -> Action {
                Worksheet next;
                std::string bytes;
                auto error = CalcDocument::read_sheet(source, bytes);
                if (error.empty()) error = CalcDocument::parse_template(bytes, next);
                if (!error.empty()) return [this, error] { report(error); };
                if (!CalcDocument::current_template(source)) return [this] { report(Msg::template_changed_choose_it_again()); };
                if (edit) {
                    next.target = source;
                    next.base = next.expressions();
                    next.history.reset(false);
                }
                using CalcDocument::BindingResult;
                auto result = edit ? CalcDocument::commit_binding(draft, next, source)
                                   : CalcDocument::commit_import(draft, next, {source});
                if (result == BindingResult::Stale) return [this] { report(Msg::template_changed_choose_it_again()); };
                if (result == BindingResult::Failed) return [this] { report(Msg::cannot_update_recovery_draft_worksheet()); };
                bool recorded = !edit || Recent::remember(source);
                return [this, next = std::move(next), recorded, result]() mutable {
                    recent_failed_ = !recorded;
                    display_sheet(std::move(next));
                    draft_failed_ = result == BindingResult::RetrySync;
                    refresh_title();
                };
            }, true);
        });
    }

    void choose_output(Image image, CalcDocument::TemplateFolder location = {}) {
        if (!valid_image(image)) return;
        if (image->independent() && sync_export_.version) return pending_export();
        auto mode = image->mode;
        std::string title = Msg::save_worksheet_as(), filter = Msg::szpontcalc_worksheet(), extension = "txt";
        std::string initial;
        if (mode == Output::Template) {
            title = Msg::save_as_template_choose_a();
            initial = location.path;
        } else if (mode == Output::Work) {
            title = Msg::export_working_copy_includes_history();
            filter = Msg::szpontcalc_working_copy();
            extension = "szwork";
        } else if (mode == Output::Rows) title = Msg::save_selected_calculations_as_worksheet();
        else if (mode == Output::Text || mode == Output::Tsv || mode == Output::Csv) {
            title = std::string(Msg::export_label_detail()) + image->charset();
            filter = mode == Output::Tsv ? Msg::tab_separated_values() : Msg::calculation_text();
            if (mode == Output::Tsv) extension = "tsv";
            if (mode == Output::Csv) { filter = "CSV"; extension = "csv"; }
        } else initial = sheet_.target.path;
        picker_ = std::make_shared<FilePicker>(title, true, initial, window(),
            std::vector<FilePicker::Filter>{{filter, {extension}}});
        picker_->set_save_extension(extension);
        picker_->set_save_requirements({image->bytes.size()});
        picker_->on_save().connect([this, image, location](const auto &dest) {
            if (!valid_image(image)) return;
            auto mode = image->mode;
            if (mode == Output::Template && !location.contains(dest))
                return retry_output(image, Msg::choose_a_name_in_the());
            if (mode == Output::Save && dest.path == sheet_.target.path) {
                // Both the open baseline and the picker approval must agree.
                const auto &open = sheet_.target;
                if (!open.version || !dest.version || !CalcDocument::same(open.parent, dest.parent) ||
                    !CalcDocument::same(*open.version, *dest.version) || open.version->changes != dest.version->changes)
                    return compare();
                return write_sheet(dest, image, Approval::Picker);
            }
            if (dest.version && mode != Output::Rows && mode != Output::Text && mode != Output::Tsv && mode != Output::Csv)
                return retry_output(image, Msg::name_already_in_use_choose());
            if (mode == Output::Save || mode == Output::SaveCopy) {
                if (dest.path == sheet_.target.path) return retry_output(image, Msg::choose_a_different_name_for());
                return write_sheet(dest, image, Approval::Picker);
            }
            if (dest.version && mode == Output::Rows)
                return dialog_->present(Msg::replace_existing_file, [dest] { return Msg::replace_all_contents_with_the() + dest.path; },
                    Msg::replace, [this, dest, image] { write_export(dest, image); });
            write_export(dest, image);
        });
        picker_->show();
    }

    void retry_output(Image image, const std::string &error) {
        dialog_->present(Msg::file_not_saved, error, Msg::save_elsewhere_prompt, [this, image] {
            if (!valid_image(image)) return;
            if (image->mode == Output::Template) return pick_template(image);
            choose_output(image);
        });
    }

    void retry_write(Image image, const std::string &error, Action retry) {
        dialog_->present(Msg::file_not_saved, error, Msg::retry_launch, std::move(retry),
            Msg::save_copy_prompt, [this, image] { rescue(image); });
    }

    // An escape route even when HOME is full. No replacement, account writes,
    // rebinding, clearing undo or running a pending close continuation.
    void rescue(Image image) {
        if (!valid_image(image)) return;
        auto mode = image->mode;
        std::string ext = mode == Output::Work ? "szwork" : mode == Output::Csv ? "csv" :
                          mode == Output::Tsv ? "tsv" : "txt";
        picker_ = std::make_shared<FilePicker>(Msg::rescue_copy(), true, "", window(),
            std::vector<FilePicker::Filter>{{ext, {ext}}});
        picker_->set_save_extension(ext);
        picker_->set_save_requirements({image->bytes.size()});
        picker_->on_save().connect([this, image](const auto &dest) {
            if (!valid_image(image)) return;
            if (dest.version) return dialog_->present(Msg::file_not_saved, Msg::name_already_in_use_choose,
                Msg::save_copy_prompt, [this, image] { rescue(image); });
            write_rescue(dest, image);
        });
        picker_->show();
    }

    void write_rescue(CalcDocument::Target dest, Image image, bool sync = false) {
        if (!valid_image(image)) return;
        command([this, dest, image, sync, source = sheet_.target](CalcDocument::Draft &) mutable -> Action {
            bool published = sync;
            auto error = sync ? CalcDocument::confirm_sync(dest) : CalcDocument::check_picked_target(dest);
            if (!sync && error.empty()) error = CalcDocument::check_export_target(dest, source);
            if (!sync && error.empty()) error = CalcDocument::check_export_target(dest, image->source);
            if (!sync && error.empty()) error = CalcDocument::save_sheet(dest, image->bytes, published);
            return [this, image, dest, error, published] {
                if (error.empty()) return dialog_->present(Msg::copy_saved, Msg::rescued, "OK", {});
                dialog_->present(published ? Msg::save_not_confirmed : Msg::file_not_saved,
                    (published ? std::string(Msg::file_published_but_durability_or()) : "") + error,
                    published ? Msg::retry_sync : Msg::retry_launch,
                    [this, image, dest, published] { write_rescue(dest, image, published); },
                    Msg::save_elsewhere_prompt, [this, image] { rescue(image); });
            };
        }, true);
    }

    void export_work() {
        if (busy()) return;
        if (pending_) return pending_export();
        auto bytes = CalcDocument::Portable::encode(sheet_);
        if (bytes.empty()) return dialog_->present(Msg::cannot_export, Msg::working_copy_exceeds_the_format, "OK", {});
        begin_export(Output::Work, std::move(bytes));
    }

    void select_export() {
        if (busy() || review_->is_visible()) return;
        if (pending_) return pending_export();
        if (sheet_.records.empty()) return report(Msg::no_calculations_to_export());
        CalcDocument::TextTransfer data;
        data.encoding = Encoding::Utf8;
        exchange_defaults(data);
        auto &marks = review_->export_marks;
        marks.clear();
        for (auto index : history_->selected_indices())
            if (static_cast<size_t>(index) < sheet_.records.size()) marks.push_back(sheet_.records.size() - 1 - index);
        if (marks.empty()) marks.push_back(selected_row().value_or(0));
        std::sort(marks.begin(), marks.end());
        show_export(std::move(data));
    }

    void remember_export_marks() {
        const auto &marks = review_->selected_indices();
        review_->export_marks.assign(marks.begin(), marks.end());
        std::sort(review_->export_marks.begin(), review_->export_marks.end());
    }

    void show_export(CalcDocument::TextTransfer data) {
        for (const auto &row : sheet_.records) data.add(data.rows.size() + 1, row);
        show_transfer(std::move(data));
    }

    using Published = std::shared_ptr<CalcDocument::Handoff>;
    using Kind = CalcDocument::Handoff::Kind;
    using Destination = CalcDocument::Handoff::Action;
    struct LaunchJob {
        pid_t pid;
        std::weak_ptr<CalcDocument::Handoff> publication;
        CalcDocument::Target target;
        Destination action;
    };

    Published remember_publication(const CalcDocument::Target &target, const Image &image) {
        Kind kind = Kind::Sheet;
        if (image->mode == Output::Csv) kind = Kind::Csv;
        else if (image->mode == Output::Tsv) kind = Kind::Tsv;
        else if (image->mode == Output::Text) kind = Kind::Text;
        auto file = std::make_shared<CalcDocument::Handoff>(CalcDocument::Handoff{target, image->bytes, kind});
        if (kind == Kind::Sheet) published_sheet_ = file;
        else {
            // Most recent first, with only one confirmed snapshot per format.
            for (auto it = exports_.begin(); it != exports_.end(); ++it) {
                if ((*it)->kind != kind) continue;
                exports_.erase(it);
                break;
            }
            exports_.insert(exports_.begin(), file);
        }
        return file;
    }

    void show_exports() {
        if (busy()) return;
        if (exports_.empty()) return dialog_->present(Msg::last_exports, Msg::no_exports, "OK", {});
        reviewing_exports_ = true;
        present_review([this](bool relabel) {
            std::vector<ListEntry> entries;
            for (const auto &file : exports_) entries.push_back({file->format(), file->target.path, {}});
            show_review(std::move(entries), Msg::last_exports(), "SzpontEdit", "Szponter", Msg::export_details(), relabel);
        });
    }

    void show_publication(Published file, Image completed = {}) {
        if (busy()) return;
        if (!file) return dialog_->present(Msg::saved_sheet, Msg::no_saved_sheet, "OK", {});
        auto reveal = [this, file] { handoff(file, file->target, Destination::Reveal); };
        if (file->kind == Kind::Sheet)
            return dialog_->present(Msg::saved_sheet, [file] { return std::string(Msg::saved_only()) + "\n" + file->target.path; },
                                    Msg::reveal_file, reveal);
        dialog_->present(completed ? Msg::export_complete : Msg::last_exports, [file, completed] {
            auto label = completed ? completed->description() : std::string(file->format());
            return label + "\n" + Msg::export_only() + "\n" + file->target.path;
        }, Msg::edit_file, [this, file] { handoff(file, file->target, Destination::Edit); }, Msg::reveal_file, reveal);
    }

    void changed_publication(Published file, std::string path, Destination action) {
        dialog_->present(action == Destination::Edit ? Msg::edit_file : Msg::reveal_file,
            [path] { return std::string(Msg::handoff_changed()) + "\n" + path; },
            Msg::verify_again, [this, file, path, action] { handoff(file, {path, {}, std::nullopt}, action); },
            Msg::locate_prompt, [this, file, path, action] {
                picker_ = std::make_shared<FilePicker>(Msg::locate_publication(), false, path, window());
                picker_->set_multiple(true);
                picker_->on_paths.connect([this, file, action](const auto &files) {
                    if (files.size() != 1) return changed_publication(file, file->target.path, action);
                    const auto &picked = files.front();
                    handoff(file, {picked.path, picked.parent, picked.version}, action);
                });
                picker_->show();
            });
    }

    void retry_handoff(Published file, Destination action) {
        dialog_->present(action == Destination::Edit ? Msg::edit_file : Msg::reveal_file,
            [file] { return std::string(Msg::handoff_failed()) + "\n" + file->target.path; },
            Msg::retry_launch, [this, file, action] { handoff(file, file->target, action); }, Msg::cancel, {});
    }

    void handoff(Published file, CalcDocument::Target candidate, Destination action) {
        command([this, file, action, candidate = std::move(candidate)](CalcDocument::Draft &) mutable -> Action {
            bool verified = file->verify(candidate);
            return [this, file, action, candidate = std::move(candidate), verified] {
                if (!verified) return changed_publication(file, candidate.path, action);
                // Rebinding a handoff never redirects a subsequent worksheet save.
                file->target = candidate;
                auto pid = file->launch(action);
                if (pid < 0) return retry_handoff(file, action);
                launches_.push_back({pid, file, candidate, action});
            };
        });
    }

    void check_handoffs() {
        for (auto it = launches_.begin(); it != launches_.end();) {
            int status = 0;
            auto result = waitpid(it->pid, &status, WNOHANG);
            if (!result || (result < 0 && errno == EINTR)) { ++it; continue; }
            auto file = it->publication.lock();
            auto action = it->action;
            bool active = file && CalcDocument::same_binding(file->target, it->target);
            it = launches_.erase(it);
            if (!active || result < 0 || (WIFEXITED(status) && !WEXITSTATUS(status))) continue;
            if (WIFEXITED(status) && WEXITSTATUS(status) == SzpontDesktop::DocumentLaunch::stale_result)
                return changed_publication(file, file->target.path, action);
            return retry_handoff(file, action);
        }
    }

    void open_export(const CalcDocument::Target &dest) {
        std::vector<std::string> args{"/usr/bin/szpontcalc", dest.path};
        if (!CalcDocument::current(dest) ||
            !SzpontDesktop::DocumentLaunch::attach(args, {{dest.path, *dest.version, dest.parent}}))
            return report(Msg::export_changed_or_unavailable_choose());
        char *argv[]{args[0].data(), args[1].data(), args[2].data(), nullptr};
        pid_t pid;
        if (posix_spawn(&pid, argv[0], nullptr, nullptr, argv, environ))
            return report(Msg::cannot_start_another_calculator_open());
        copies_.push_back(pid);
    }

    void finish_export(CalcDocument::Target dest, Image image, const std::string &error, bool published, bool recorded) {
        if (image->independent()) {
            if (image != pending_) return;
            if (error.empty()) clear_export();
            else if (published) sync_export_ = dest;
        }
        if (!error.empty()) {
            if (!published) return retry_write(image, error, [this, dest, image] { write_export(dest, image); });
            // The rename already happened. Never repeat it to retry a directory sync.
            return dialog_->present(Msg::export_not_confirmed, [error, dest] { return error + "\n" + Msg::file_published_but_durability_or() + dest.path; },
                Msg::retry_sync, [this, dest, image] { write_export(dest, image, true); },
                Msg::save_copy_prompt, [this, image] { rescue(image); });
        }
        if (image->mode == Output::Template)
            return dialog_->present(Msg::template_saved, [dest] { return Msg::use_templates_to_create_a() + dest.path; }, "OK", {});
        if (image->mode == Output::Work)
            return dialog_->present(Msg::working_copy_exported, Msg::open_the_copy_as_an, "OK", {});
        auto file = remember_publication(dest, image);
        if (file->kind != Kind::Sheet) return show_publication(file, image);
        if (image->mode == Output::Review || image->mode == Output::Version) {
            recent_failed_ = !recorded;
            refresh_title();
            return dialog_->present(Msg::copy_saved, image->mode == Output::Version ?
                Msg::saved_version_copied_current_worksheet :
                Msg::local_calculation_rows_exported_unfinished, "OK", {});
        }
        dialog_->present(Msg::worksheet_saved, [image, dest] { return Msg::calculations(image->marks.size()) + Msg::open_new_window() + dest.path; },
                         Msg::open, [this, dest] { open_export(dest); }, Msg::stay_here, {});
    }

    void write_export(CalcDocument::Target dest, Image image, bool sync_only = false) {
        if (!valid_image(image)) return;
        if (image->independent() && (sync_only != sync_export_.version.has_value() ||
            (sync_only && !CalcDocument::same_binding(dest, sync_export_)))) return;
        command([this, dest, source = sheet_.target, image, sync_only, durable = durable_export_](CalcDocument::Draft &) mutable -> Action {
            bool published = sync_only;
            std::string error;
            if (sync_only) {
                std::string bytes;
                error = CalcDocument::read_sheet(dest, bytes, image->bytes.size());
                if (error.empty() && bytes != image->bytes) error = CalcDocument::failure(EAGAIN);
                if (error.empty()) error = CalcDocument::confirm_sync(dest);
            } else {
                error = CalcDocument::check_picked_target(dest);
                if (error.empty() && dest.version && !CalcDocument::current(dest)) error = CalcDocument::failure(EAGAIN);
                if (!error.empty()) return [this, image, error] { retry_output(image, error); };
            }
            if (!sync_only && error.empty() && image->mode == Output::Template) {
                CalcDocument::TemplateFolder location;
                if (dest.version || !location.resolve() || !location.contains(dest))
                    error = Msg::templates_folder_changed_choose_the();
            }
            if (!sync_only && error.empty()) error = CalcDocument::check_export_target(dest, source);
            if (!sync_only && error.empty() && image->independent())
                error = CalcDocument::check_export_target(dest, image->source);
            if (!sync_only && error.empty()) {
                bool intent = false;
                CalcDocument::BeforePublish preserve;
                CalcDocument::PlanExtras extras;
                if (image->independent() && journal_.installed()) {
                    extras = [&](CalcDocument::SavePlan &plan) { return journal_.plan_intent(plan, *image, dest); };
                    preserve = [&](CalcDocument::Target next, const file_version_t &version) -> std::string {
                        auto old = next.version.value_or(file_version_t{});
                        next.version = version;
                        std::string detail;
                        intent = journal_.store(*image, next, old, false, &detail);
                        if (!intent) durable = false;
                        return !intent && detail.empty() ? Msg::journal_full() : detail;
                    };
                } else if (image->mode == Output::Review || image->mode == Output::Version) {
                    extras = [&](CalcDocument::SavePlan &plan) {
                        return Recent{}.update(Recent::Change::Remember, dest, {}, {}, &plan);
                    };
                }
                error = CalcDocument::save_sheet(dest, image->bytes, published, nullptr, nullptr, preserve, extras);
                if (intent && !published) durable = journal_.store(*image);
                if (intent && published && !error.empty()) durable = journal_.store(*image, dest, {}, true);
            }
            if (image->independent() && error.empty() && !journal_.discard()) {
                durable = false;
                error = Msg::export_cleanup();
            }
            bool recorded = error.empty() && (image->mode == Output::Review || image->mode == Output::Version) &&
                            Recent::remember(dest);
            return [this, dest, image, error, published, recorded, durable] {
                if (pending_ == image) durable_export_ = durable;
                finish_export(dest, image, error, published, recorded);
            };
        }, true);
    }

    void export_worksheet() {
        if (busy() || review_->selected_indices().empty()) return;
        const auto &selected = review_->selected_indices();
        Worksheet copy;
        for (int index : selected) {
            const auto &row = review_->transfer->rows[index];
            if (!copy.append(row.expression, row.result))
                return dialog_->present(Msg::worksheet_limit, Msg::select_fewer_calculations, "OK", {});
        }
        begin_export(Output::Rows, copy.serialize());
    }

    void export_selection(std::vector<CalcDocument::Record> rows, bool tsv) {
        const auto &format = *review_->transfer;
        std::string bytes;
        auto error = CalcDocument::prepare_text(rows, tsv, format.encoding, format.utf8_bom, bytes, format.csv);
        if (!error.empty()) return dialog_->present(Msg::cannot_export, error, "OK", {});
        begin_export(format.csv ? Output::Csv : tsv ? Output::Tsv : Output::Text, std::move(bytes));
    }

    void confirm_csv(std::vector<CalcDocument::Record> rows, bool replace, size_t changes, size_t invalid) {
        if (!changes && !invalid && !replace) return apply_import(std::move(rows), false);
        auto summary = [changes, invalid, replace, count = rows.size()] {
            std::string message;
            if (changes) message += (CalcDocument::polish() ? "Użyć obliczonych wyników zamiast pól z pliku: " :
                                    "Use calculated results instead of file fields: ") + std::to_string(changes) + "?\n";
            if (invalid) message += (CalcDocument::polish() ? "Pominąć niereprezentowalne wiersze: " :
                                    "Skip unrepresentable rows: ") + std::to_string(invalid) + "?\n";
            if (replace) message += Msg::replace_all_worksheet_rows_with() + std::to_string(count) + Msg::selected_calculations();
            return message;
        };
        dialog_->present(review_->launched_import && !review_->transfer->csv ? "TSV" : "CSV", summary,
            review_->launched_import ? Msg::import_new : replace ? Msg::replace : Msg::append,
            [this, rows = std::move(rows), replace]() mutable { apply_import(std::move(rows), replace); });
    }

    void transfer_action(int index) {
        if (review_->transfer->rows.empty()) return preview_encoding();
        if (review_->launched_import && index == 1) return end_review();
        const auto &data = *review_->transfer;
        if (!review_->importing()) {
            if (!data.csv && index == 2) return choose_encoding({}, data.encoding, data.utf8_bom, CalcDocument::CsvFormat{}, 0, true);
            if (data.csv && index == 1) {
                remember_export_marks();
                CalcDocument::TextTransfer plain;
                plain.encoding = data.encoding;
                plain.utf8_bom = data.utf8_bom;
                return show_export(std::move(plain));
            }
        }
        if (index == 2) {
            if (!data.issues.empty()) return start_repair(0);
            review_->set_selected(-1);
            review_->set_focus();
            return transfer_heading();
        }
        std::vector<CalcDocument::Record> rows;
        for (int i : review_->selected_indices()) rows.push_back(review_->transfer->rows[i]);
        if (rows.empty()) return;
        if (!review_->importing()) return export_selection(std::move(rows), index == 1);
        if (data.csv || review_->launched_import) {
            size_t changes = std::count_if(rows.begin(), rows.end(), [](const auto &row) { return row.corrected_line != 0; });
            return confirm_csv(std::move(rows), index == 1, changes, data.invalid);
        }
        if (!index) return apply_import(std::move(rows), false);
        auto message = [count = rows.size()] {
            return Msg::replace_all_worksheet_rows_with() + std::to_string(count) + Msg::selected_calculations();
        };
        dialog_->present(Msg::replace_calculations, message, Msg::replace, [this, rows = std::move(rows)]() mutable {
            apply_import(std::move(rows), true);
        });
    }

    void review_action(int index) {
        if (scanning_ && index == 3) return scanning_->store(true);
        if (busy()) return;
        if (repair_) return repair_action(index);
        if (index == 2 && review_->transfer && review_->transfer->rows.empty() && review_->transfer->tsv_point) {
            auto &point = review_->transfer->tsv_point;
            point = point == ',' ? '.' : ',';
            encoding_view(true);
            return update();
        }
        if (index == 2 && review_->transfer && review_->transfer->rows.empty() && review_->transfer->csv) {
            review_->transfer->csv->cycle();
            return csv_options();
        }
        if (index == 3) {
            if (batch_ && batch_->choosing_encoding) return sheet_action(index);
            if (deleted_preview_) {
                end_review();
                return drafts(false);
            }
            if (review_->transfer && !review_->clipboard && !review_->transfer->rows.empty()) {
                const auto &data = *review_->transfer;
                return choose_encoding(data.source, data.encoding, data.utf8_bom, data.csv, data.tsv_point);
            }
            return end_review();
        }
        if (reviewing_exports_) {
            auto row = static_cast<size_t>(review_->selected());
            if (row >= exports_.size()) return;
            auto file = exports_[row];
            end_review();
            if (index == 2) return show_publication(file);
            return handoff(file, file->target, index == 0 ? Destination::Edit : Destination::Reveal);
        }
        if (!project_roots_.empty()) return project_action(index);
        if (!versions_.empty()) return version_action(index);
        if (recent_) return recent_action(index);
        if (batch_) return sheet_action(index);
        if (review_->transfer) return transfer_action(index);
        if (locating_) {
            if (index == 1) return choose_location();
            if (index == 2) return save(true, {}, true);
            auto row = review_->selected();
            if (row < 0 || static_cast<size_t>(row) >= locations_.size())
                return dialog_->present(Msg::locate_worksheet, Msg::select_a_file_or_use, "OK", {});
            if (!locations_[row].version) {
                auto image = prepare(Output::Review, sheet_.serialize());
                dialog_->present(Msg::recreate_missing_worksheet, [path = sheet_.target.path] {
                    return std::string(Msg::save_local_rows_only_if()) + Msg::keep_unfinished_input_and_undo() + path;
                },
                    Msg::recreate, [this, image] { recreate(image); });
                return;
            }
            return inspect_location(locations_[row]);
        }
        if (stale_) {
            if (!index) return compare();
            if (index == 1) save(true, {}, true);
            return;
        }
        if (candidates_.empty() && compared_generation_ != generation_) {
            end_review();
            return compare();
        }
        if (preview_) {
            if (index == 0) return adopt_rows(*preview_, true);
            if (index == 2) return save(true, {}, true);
            review_view_ = {};
            preview_.reset();
            sheet_.review->decisions.clear();
            part_ = 0;
            return next_conflict();
        }
        if (sheet_.review && !comparing_) {
            sheet_.review->decisions.push_back({plan_[part_].identity, "LDB"[index]});
            ++part_;
            return next_conflict();
        }
        if (!candidates_.empty()) {
            if (deleted_preview_) {
                auto file = *deleted_preview_;
                if (index == 2) return dialog_->present(Msg::permanently_delete_this_draft,
                    Msg::its_unfinished_expression_and_calculation, Msg::cancel, {},
                    Msg::delete_forever, [this, file] { change_draft(file, DraftOp::Erase); });
                return change_draft(file, index ? DraftOp::Independent : DraftOp::Restore);
            }
            auto selected = review_->selected();
            if (selected < 0 || static_cast<size_t>(selected) >= candidates_.size()) return;
            auto file = candidates_[selected];
            if (static_cast<size_t>(selected) >= draft_paths_.size()) {
                if (!index) return preview_deleted(file);
                return change_draft(file, index == 1 ? DraftOp::Restore : DraftOp::Independent);
            }
            if (index == 2) {
                dialog_->present(Msg::manage_draft, Msg::repair_project_bindings_or_move,
                                 Msg::project_prompt, [this, selected] { project_roots(draft_paths_[selected]); },
                                 Msg::archive, [this, file] { change_draft(file, DraftOp::Archive); });
                return;
            }
            end_review();
            confirm([this, file, index] { recover(file, index == 1); });
            return;
        }
        if (!index) return save(true, {}, true);
        if (index == 1) {
            dialog_->present(Msg::reload_from_disk, external_change_ ?
                Msg::load_the_recalculated_disk_rows :
                Msg::load_the_disk_version_undo,
                Msg::reload, [this] { adopt_rows(external_, false); });
        } else if (unsaved() && sheet_.base && external_.target.version && !sheet_.row_input) {
            if (sheet_.review) return resume_merge(std::move(external_), std::move(plan_));
            if (sheet_.target.path != external_.target.path)
                return dialog_->present(Msg::merge_at_new_location, [path = external_.target.path] { return Msg::use_this_path_for_the() + path; },
                                        Msg::merge, [this] { merge_at_location(); });
            sheet_.review = CalcDocument::MergeReview{external_.target.parent, *external_.target.version,
                                                       std::move(*external_.base), {}, {}};
            part_ = 0;
            next_conflict();
        }
    }

    void confirm(Action proceed) {
        if (!unsaved()) return proceed();
        dialog_->present(Msg::unsaved_calculations, Msg::save_the_worksheet_before_continuing, Msg::save,
                         [this, proceed] { save(false, proceed); }, Msg::discard, proceed);
    }

    void replace(bool open, bool work_only = false) {
        if (busy()) return;
        confirm([this, open, work_only] {
            if (!open) return install({}, false);
            if (work_only)
                picker_ = std::make_shared<FilePicker>(Msg::import_working_copy(), false, "", window(),
                    std::vector<FilePicker::Filter>{{Msg::szpontcalc_working_copy(), {"szwork"}}});
            else picker_ = std::make_shared<FilePicker>(Msg::open_worksheet(), false, sheet_.target.path, window());
            picker_->set_multiple(true); // receive the picker-approved file and parent versions
            picker_->on_paths.connect([this, generation = generation_, work_only](const auto &files) {
                if (generation != generation_) return report(Msg::local_edits_kept_open_again());
                if (files.size() != 1) return report(Msg::choose_one_worksheet());
                const auto &file = files.front();
                open_sheet({file.path, file.parent, file.version}, false, {}, work_only);
            });
            picker_->show();
        });
    }

    void save(bool as, Action after = {}, bool copy = false) {
        if (busy()) return;
        if (!as && changed_ && sheet_.target.version) return compare();
        if (copy && (review_->is_visible() || changed_)) {
            if (version_index_) return choose_output(prepare(Output::Version, versions_[*version_index_].bytes));
            return choose_output(prepare(Output::Review, sheet_.serialize()));
        }
        auto commit = [this, as, after, copy] {
            auto image = prepare(copy ? Output::SaveCopy : Output::Save, sheet_.serialize(), after);
            if (!as && sheet_.target.version) return write_sheet(sheet_.target, image);
            choose_output(image);
        };
        if (!sheet_.edited) return commit();
        dialog_->present(Msg::unfinished_input, Msg::calculate_before_saving_rows_only,
                         Msg::calculate, [this, commit] {
            calculate();
            if (!sheet_.edited) commit();
        }, Msg::rows_only, commit);
    }

    void recreate(Image image, std::optional<CalcDocument::Target> sync = {}) {
        if (!valid_image(image) || sheet_.conflict != CalcDocument::BindingConflict::Missing) return;
        command([this, image, next = sheet_, sync](CalcDocument::Draft &draft) mutable -> Action {
            using CalcDocument::BindingResult;
            auto original = next.target;
            bool published = sync.has_value();
            if (sync) next.target = *sync;
            auto error = sync ? CalcDocument::confirm_sync(next.target) :
                CalcDocument::recreate_document(next.target, image->bytes, published, draft, next);
            if (!error.empty()) {
                if (published && CalcDocument::current(next.target)) return [this, target = next.target, image, error] {
                    dialog_->present(Msg::worksheet_published, error, Msg::retry_sync, [this, target, image] { recreate(image, target); },
                        Msg::save_copy_prompt, [this, image] { rescue(image); });
                };
                if (CalcDocument::observe(original.path).conflict(original) != CalcDocument::BindingConflict::Missing)
                    return [this] { compare(); };
                return [this, error, image] { retry_write(image, error, [this, image] { recreate(image); }); };
            }
            next.base = next.expressions();
            next.review.reset();
            next.pending_sync = false;
            next.conflict = CalcDocument::BindingConflict::None;
            next.history.published(next.history.position(), true);
            for (auto &row : next.records) row.corrected_line = 0;
            auto result = CalcDocument::commit_binding(draft, next, next.target);
            if (result == BindingResult::Stale) return [this] { compare(); };
            bool recorded = Recent::remember(next.target, original);
            return [this, next = std::move(next), result, recorded, image]() mutable {
                remember_publication(next.target, image);
                sheet_.review.reset();
                end_review();
                recent_failed_ = !recorded;
                display_sheet(std::move(next));
                draft_failed_ = result != BindingResult::Ready;
                refresh_title();
                if (draft_failed_) report(Msg::recreated_worksheet_retrying_recovery_checkpoint());
            };
        }, true);
    }

    void confirm_split(CalcDocument::LinkReview links, Image image) {
        if (!valid_image(image)) return;
        auto title = [count = links.metadata.st_nlink] { return Msg::hard_links(count); };
        dialog_->present(title, Msg::split_replaces_only_the_open,
            Msg::split_save, [this, links = std::move(links), image]() mutable {
                links.state = CalcDocument::LinkReview::State::Approved;
                auto target = links.target;
                write_sheet(std::move(target), image, Approval::Binding, std::move(links));
            }, Msg::save_copy_prompt, [this, image] { save(true, image->after, true); });
    }

    void write_sheet(CalcDocument::Target target, Image image, Approval approval = Approval::Binding,
                     CalcDocument::LinkReview links = {}) {
        if (!valid_image(image)) return;
        const bool active = target.path == sheet_.target.path;
        bool retry = approval == Approval::SyncOnly || (sheet_.pending_sync && active);
        auto from = active ? pending_move_ : CalcDocument::Target{};
        // Freeze edits across the ordered I/O barrier. No UI state is read by the worker.
        command([this, target = std::move(target), image, retry, from, active, approval, source = sheet_.target,
                 links = std::move(links), snapshot = sheet_](CalcDocument::Draft &draft) mutable -> Action {
            bool published = retry;
            std::string error;
            if (retry) {
                std::string bytes;
                error = CalcDocument::read_sheet(target, bytes);
                if (error.empty() && bytes != image->bytes) return [this] { compare(); };
                if (error.empty()) error = CalcDocument::confirm_sync(target);
            } else {
                if (approval == Approval::Picker) error = CalcDocument::check_picked_target(target);
                if (!active && !error.empty()) return [this, image, error] { retry_output(image, error); };
                if (!active && error.empty()) error = CalcDocument::check_export_target(target, source);
                if (error.empty()) error = CalcDocument::save_document<Worksheet>(target, image->bytes, published,
                    active ? &links : nullptr, draft, std::move(snapshot), from);
                if (links.state == CalcDocument::LinkReview::State::Ask)
                    return [this, links = std::move(links), image]() mutable {
                        confirm_split(std::move(links), image);
                    };
            }
            bool conflict = links.state == CalcDocument::LinkReview::State::Stale ||
                            (active && !error.empty() && !CalcDocument::current(target));
            bool recorded = error.empty() && Recent::remember(target, from);
            return [this, image, target = std::move(target), error, published, conflict, recorded, approval]() mutable {
                if (!valid_image(image)) return;
                if (conflict) return compare();
                if (!error.empty()) {
                    if (!published) return retry_write(image, error, [this, target, image, approval] {
                        write_sheet(target, image, approval);
                    });
                    // A cancelled sync prompt must not turn the next Save
                    // into another replacement, even after draft recovery.
                    if (target.path == sheet_.target.path && !sheet_.pending_sync) {
                        sheet_.target = target;
                        sheet_.pending_sync = true;
                        sheet_.base = sheet_.expressions();
                        bind_watch();
                        store_checkpoint();
                    }
                    return dialog_->present(Msg::save_not_confirmed, [target, error] { return Msg::file_published_but_sync_could() + target.path + "\n" + error; },
                        Msg::retry_sync, [this, target, image] { write_sheet(target, image, Approval::SyncOnly); },
                        Msg::save_copy_prompt, [this, image] { rescue(image); });
                }
                recent_failed_ = !recorded;
                pending_move_ = {};
                remember_publication(target, image);
                sheet_.target = std::move(target);
                sheet_.base = sheet_.expressions();
                sheet_.conflict = CalcDocument::BindingConflict::None;
                changed_ = false;
                bind_watch();
                sheet_.history.published(sheet_.history.position(), true);
                for (auto &row : sheet_.records) row.corrected_line = 0;
                saved(image->after);
            };
        }, true);
    }

    void saved(Action after) {
        if (sheet_.edited) {
            input_->set_text("");
            sheet_.input.clear();
        }
        sheet_.edited = sheet_.pending_sync = false;
        sheet_.row_input.reset();
        error_.clear();
        checkpoint_pending_ = false;
        ++generation_;
        refresh_history();
        saved_checkpoint(after);
    }

    void saved_checkpoint(Action after) {
        command([this, generation = generation_, snapshot = sheet_, after](CalcDocument::Draft &draft) {
            std::string detail;
            bool ok = snapshot.needs_draft() ? draft.store(snapshot, nullptr, &detail) : draft.discard();
            return [this, generation, ok, after, detail] {
                if (generation != generation_) return;
                draft_failed_ = !ok;
                refresh_title();
                if (!ok) return dialog_->present(Msg::worksheet_published,
                    std::string(Msg::saved_but_the_recovery_draft()) + "\n" + detail,
                    Msg::retry_launch, [this, generation, after] {
                        if (generation == generation_) saved_checkpoint(after);
                    }, Msg::save_copy_prompt, [this, generation] {
                        if (generation == generation_) rescue_draft();
                    });
                if (after) after();
            };
        });
    }

    void refresh_controls() {
        input_->editing = sheet_.edited;
        row_tools_[0]->set_text(sheet_.edited ? Msg::cancel() : Msg::edit());
        keys_.back()->set_text(!sheet_.row_input ? "=" : sheet_.row_input->insert ? Msg::insert_row() : Msg::apply_edit());
        const auto &marked = history_->selected_indices();
        copy_rows_->set_enabled(!working_ && !marked.empty());
        paste_rows_->set_enabled(!working_ && !sheet_.edited);
        bool rows = !working_ && !sheet_.edited && marked.size() == 1;
        row_tools_[0]->set_enabled(rows || (!working_ && sheet_.edited));
        for (int i = 1; i <= 4; ++i) row_tools_[i]->set_enabled(rows);
        row_tools_[5]->set_enabled(!working_ && !sheet_.row_input && sheet_.history.can_undo());
        row_tools_[6]->set_enabled(!working_ && !sheet_.row_input && sheet_.history.can_redo());
        row_tools_[7]->set_enabled(!working_);
    }

    std::optional<size_t> selected_row() const {
        const auto &marked = history_->selected_indices();
        if (marked.empty()) return {};
        int selected = marked.size() == 1 ? *marked.begin() : history_->selected();
        if (selected < 0 || static_cast<size_t>(selected) >= sheet_.records.size()) return {};
        return sheet_.records.size() - 1 - selected;
    }

    void cancel_input() {
        sheet_.row_input.reset();
        sheet_.edited = false;
        input_->set_text("");
        error_.clear();
        checkpoint();
        input_->set_focus();
        update();
    }

    void begin_row(bool insert) {
        if (busy() || review_->is_visible()) return;
        if (sheet_.edited) return cancel_input();
        auto index = selected_row();
        if (!index) return report(Msg::select_a_history_row_first());
        sheet_.row_input = CalcDocument::RowInput{*index, insert};
        input_->set_text(insert ? "" : display(sheet_.records[*index].expression));
        input_changed();
        input_->set_focus();
    }

    void rows_changed(size_t index) {
        sheet_.row_input.reset();
        sheet_.edited = false;
        result_ = sheet_.records.empty() ? "" : sheet_.records[std::min(index, sheet_.records.size() - 1)].result;
        input_->set_text(display(result_));
        error_.clear();
        checkpoint();
        refresh_history();
    }

    void replay(bool redo) {
        if (busy() || review_->is_visible() || sheet_.row_input) return;
        auto index = sheet_.history.replay(sheet_, redo);
        if (!index) return;
        if (!sheet_.edited) return rows_changed(*index);
        // The row toolbar can traverse history while the text box keeps
        // its own unfinished expression and keyboard undo stack.
        result_ = sheet_.records.empty() ? "" : sheet_.records[*index].result;
        checkpoint();
        refresh_history();
    }

    void change_row(int direction) {
        if (busy() || review_->is_visible() || sheet_.edited) return;
        auto selected = selected_row();
        if (!selected) return report(Msg::select_a_history_row_first());
        size_t index = *selected;
        if (!direction) {
            if (sheet_.history.replace(sheet_, index, 1, {}, index, index)) rows_changed(index);
            return;
        }
        // History is displayed newest first, opposite to the file order.
        if (direction > 0 ? index + 1 == sheet_.records.size() : index == 0) return;
        size_t first = direction > 0 ? index : index - 1;
        size_t target = direction > 0 ? index + 1 : index - 1;
        if (sheet_.history.replace(sheet_, first, 2, {sheet_.records[first + 1], sheet_.records[first]}, index, target))
            rows_changed(target);
    }

    void press(std::string symbol) {
        if (switching_) return;
        auto text = input_->text();
        if (symbol == "=") { calculate(); return; }
        if (symbol == "C") text.clear();
        else if (symbol == "⌫") { if (!text.empty()) text.resize(Utf8::previous(text, text.size())); }
        else {
            if (symbol == "×") symbol = "*";
            else if (symbol == "÷") symbol = "/";
            else if (symbol == "−") symbol = "-";
            else if (symbol == ".") symbol = display(symbol);
            text += symbol;
        }
        input_->set_text(text);
        input_->set_focus();
        input_changed();
    }

    void calculate() {
        if (switching_ || modal()) return;
        auto problem = [this](Msg::Message message) {
            report(message());
            expression_error_ = message;
        };
        auto expression = input_->text();
        expression.erase(expression.find_last_not_of(" \t") + 1);
        if (expression.empty()) return problem(Msg::enter_an_expression);
        if (!Utf8::valid(expression) || expression.find_first_of("\r\n=") != std::string::npos)
            return problem(Msg::enter_a_single_expression);
        if (!canonicalize(expression)) return problem(Msg::expected_digits_after_decimal_separator);
        Expression parser(expression);
        double value;
        if (!parser.evaluate(value)) return problem(parser.error());
        auto edit = sheet_.row_input.value_or(CalcDocument::RowInput{sheet_.records.size(), true});
        size_t before = sheet_.row_input ? edit.index : selected_row().value_or(edit.index);
        if (!sheet_.history.replace(sheet_, edit.index, edit.insert ? 0 : 1,
                            {{std::move(expression), format_result(value), 0}}, before, edit.index))
            return problem(Msg::worksheet_full_save_and_start);
        rows_changed(edit.index);
    }

    std::shared_ptr<ExpressionBox> input_{std::make_shared<ExpressionBox>()};
    std::shared_ptr<RowList> history_{std::make_shared<RowList>()};
    std::shared_ptr<Button> copy_{std::make_shared<Button>(Msg::copy_result())};
    std::shared_ptr<Button> copy_rows_{std::make_shared<Button>(Msg::copy_rows())};
    std::shared_ptr<Button> paste_rows_{std::make_shared<Button>(Msg::paste_prompt())};
    bool pasting_{};
    std::vector<std::shared_ptr<Button>> keys_, tools_, row_tools_;
    std::shared_ptr<CalcDialog> dialog_{std::make_shared<CalcDialog>()};
    std::shared_ptr<FilePicker> picker_;
    std::shared_ptr<ReviewList> review_{std::make_shared<ReviewList>()};
    std::shared_ptr<CalcDocument::SheetImport> batch_;
    std::shared_ptr<std::atomic<bool>> scanning_;
    std::vector<std::shared_ptr<Button>> actions_;
    std::vector<CalcDocument::Target> candidates_;
    std::vector<CalcDocument::Target> locations_;
    bool locating_{}, comparing_{};
    std::string heading_;
    Worksheet external_;
    CalcDocument::Merge plan_;
    size_t part_{};
    std::optional<Worksheet> preview_;
    std::vector<CalcDocument::Versions::Entry> versions_;
    std::optional<size_t> version_index_;
    std::optional<VersionRestore> restore_;
    size_t external_change_{};
    CalcDocument::WorksheetWatch watch_;
    std::optional<CalcDocument::Observation> observed_;
    uint64_t generation_{}, compared_generation_{}, operation_{};
    bool working_{}, switching_{}, checking_{}, closed_{}, close_requested_{};
    bool draft_failed_{}, checkpoint_pending_{}, changed_{}, stale_{}, startup_drafts_{};
    Worksheet sheet_;
    std::vector<pid_t> copies_;
    Published published_sheet_;
    std::vector<Published> exports_;
    bool reviewing_exports_{};
    std::vector<LaunchJob> launches_;
    std::string result_, error_;
    Msg::Message expression_error_;
    Image pending_;
    CalcDocument::Target sync_export_{};
    bool durable_export_{}, keeping_export_{};
    CalcDocument::ExportJournal journal_;
    CalcDocument::Executor io_;
};

} // namespace

int main(int argc, char **argv) {
    namespace Launch = SzpontDesktop::DocumentLaunch;
    CalcDocument::Target target{};
    if (Launch::present(argc, argv) || argc > 2) {
        std::vector<Launch::File> files;
        if (argc != 3 || !Launch::decode(argc, argv, 2, "/usr/bin/szpontcalc", files)) {
            fputs(Msg::szpontcalc_invalid_worksheet_launch_request(), stderr);
            return Launch::stale_result;
        }
        auto &file = files.front();
        target = {std::move(file.path), file.parent, file.version};
    } else if (argc == 2) {
        target.path = argv[1];
        if (CalcDocument::exchange_document(target.path)) {
            char parent[PATH_MAX];
            if (!realpath(CalcDocument::folder(target.path).c_str(), parent)) { perror(argv[1]); return 1; }
            target.path = std::string(parent) + (strcmp(parent, "/") ? "/" : "") +
                          target.path.substr(target.path.rfind('/') + 1);
            if (auto error = CalcDocument::SheetImport::pin(target); !error.empty()) {
                fprintf(stderr, "%s: %s\n", argv[1], error.c_str());
                return 1;
            }
        }
    }
    Application app(argc, argv);
    if (!X11Backend::instance().display()) return 1;
    auto window = std::make_shared<Window>(Size{ui_px(780), ui_px(480)}, Msg::calculator());
    window->set_app_id("szpontcalc");
    auto calculator = std::make_shared<Calculator>();
    window->set_root_widget(calculator);
    window->show();
    calculator->start(std::move(target));
    return app.exec();
}
