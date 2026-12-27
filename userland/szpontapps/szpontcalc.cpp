/*
 * SzpontOS calculator
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <SzpontUI/SzpontUI.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <X11/keysym.h>
#include "szpontcalc_document.hpp"
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cctype>

using namespace SzpontUI;

namespace {

std::string format_result(double value) {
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

// Validate before strtod: the native converter also accepts bare dots and
// incomplete exponents, and performs work proportional to the exponent.
bool decimal(const char *start, const char *&end, double &value) {
    auto p = start;
    if (*p == '+' || *p == '-') ++p;
    auto digit = [&] { return *p >= '0' && *p <= '9'; };
    bool digits = digit();
    while (digit()) ++p;
    if (*p == '.') {
        ++p;
        digits = digits || digit();
        while (digit()) ++p;
    }
    if (!digits) return false;
    if (*p == 'e' || *p == 'E') {
        ++p;
        if (*p == '-' || *p == '+') ++p;
        if (!digit()) return false;
        int exponent = 0;
        while (digit()) {
            exponent = exponent * 10 + (*p++ - '0');
            if (exponent > 324) return false;
        }
    }
    char *tail = nullptr;
    errno = 0;
    value = strtod(start, &tail);
    end = tail;
    return tail == p && errno != ERANGE && std::isfinite(value);
}

class Expression {
public:
    explicit Expression(std::string text) : text_(std::move(text)) {
        for (auto &c : text_) if (c == ',') c = '.';
    }

    bool evaluate(double &result) {
        result = sum(0);
        spaces();
        if (error_.empty() && (position_ != text_.size() || !std::isfinite(result)))
            error_ = "Enter a valid expression.";
        return error_.empty();
    }

    const std::string &error() const { return error_; }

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
            if (op == '/' && next == 0 && error_.empty()) error_ = "Cannot divide by zero.";
            if (!error_.empty()) return 0;
            value = op == '*' ? value * next : value / next;
        }
        return value;
    }

    double factor(int depth) {
        if (depth > 48 || !error_.empty()) {
            if (error_.empty()) error_ = "The expression is nested too deeply.";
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
            if (peek() != ')') { if (error_.empty()) error_ = "A closing parenthesis is missing."; }
            else ++position_;
        } else if (isdigit(static_cast<unsigned char>(first)) || first == '.') {
            const char *start = text_.c_str() + position_;
            const char *end = start;
            if (!decimal(start, end, result)) error_ = "Invalid or out-of-range number.";
            position_ += static_cast<size_t>(end - start);
        } else error_ = "Enter a valid expression.";
        while (error_.empty() && peek() == '%') { ++position_; result /= 100; }
        return result;
    }

    std::string text_, error_;
    size_t position_{0};
};

struct Record {
    std::string expression, result;
    size_t corrected_line{};
};

struct Worksheet {
    CalcDocument::Target target{};
    std::vector<Record> records;
    size_t size = sizeof(CalcDocument::header); // header plus LF

    bool append(std::string expression, std::string result, size_t corrected = 0) {
        auto length = expression.size() + result.size() + 4;
        if (records.size() >= CalcDocument::max_rows || length > CalcDocument::max_bytes - size) return false;
        records.push_back({std::move(expression), std::move(result), corrected});
        size += length;
        return true;
    }

    std::string serialize() const {
        std::string bytes = CalcDocument::header;
        bytes.reserve(size);
        bytes += '\n';
        for (const auto &row : records) bytes += row.expression + " = " + row.result + "\n";
        return bytes;
    }

    // One expression = displayed result per line, oldest first. Accept text
    // editor BOM, CRLF and a missing final newline without changing row order.
    std::string load(size_t &first_change) {
        std::string bytes;
        auto error = CalcDocument::read_sheet(target, bytes);
        if (!error.empty()) return error;
        size_t start = bytes.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
        for (size_t line = 1; ; ++line) {
            auto end = bytes.find('\n', start);
            auto text = bytes.substr(start, end - start);
            if (!text.empty() && text.back() == '\r') text.pop_back();
            auto where = "Line " + std::to_string(line) + ": ";
            if (!Utf8::valid(text) || text.find('\r') != std::string::npos) return where + "Invalid UTF-8 text.";
            if (line == 1) {
                if (text != CalcDocument::header) return "Expected SzpontCalc 1 on line 1.";
            } else if (!text.empty()) {
                auto split = text.find('=');
                if (split == std::string::npos) return where + "Expected expression = result.";
                auto expression = text.substr(0, split);
                expression.erase(expression.find_last_not_of(" \t") + 1);
                Expression parser(expression);
                double value;
                if (!parser.evaluate(value)) return where + parser.error();
                auto saved = text.substr(split + 1);
                saved.erase(0, saved.find_first_not_of(" \t"));
                saved.erase(saved.find_last_not_of(" \t") + 1);
                const char *tail = nullptr;
                double number;
                if (!decimal(saved.c_str(), tail, number) || *tail) return where + "Invalid saved result.";
                auto result = format_result(value);
                bool changed = result != saved && result != format_result(number);
                if (changed && !first_change) first_change = line;
                if (!append(std::move(expression), std::move(result), changed ? line : 0))
                    return where + "Worksheet limit exceeded.";
            }
            if (end == std::string::npos || end + 1 == bytes.size()) break;
            start = end + 1;
        }
        return {};
    }
};

class Calculator final : public Widget {
public:
    Calculator() : Widget("Calculator") {
        add_child(input_);
        add_child(history_);
        add_child(copy_);
        input_->set_placeholder("Enter an expression");
        input_->on_return_pressed.connect([this](const std::string &) { calculate(); });
        input_->on_text_changed.connect([this](const std::string &) { error_.clear(); update(); });
        history_->on_activated.connect([this](int index) {
            if (index < 0 || static_cast<size_t>(index) >= sheet_.records.size()) return;
            result_ = sheet_.records[sheet_.records.size() - 1 - index].result;
            input_->set_text(result_);
            input_->set_focus();
            error_.clear();
            update();
        });
        copy_->on_click.connect([this]() {
            if (!result_.empty() && window()) X11Backend::instance().copy_text(window()->backend_handle(), result_);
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
        for (auto label : {"New", "Open…", "Save", "Save As…"}) {
            tools_.push_back(std::make_shared<Button>(label));
            add_child(tools_.back());
        }
        tools_[0]->on_click.connect([this] { replace(false); });
        tools_[1]->on_click.connect([this] { replace(true); });
        tools_[2]->on_click.connect([this] { save(false); });
        tools_[3]->on_click.connect([this] { save(true); });
        add_child(dialog_);
        dialog_->on_dismissed.connect([this] { input_->set_focus(); });
    }

    void start(const char *path) {
        input_->set_focus();
        window()->set_close_guard([this] {
            if (busy()) return false;
            if (!dirty_) return true;
            confirm([this] { dirty_ = false; window()->close(); });
            return false;
        });
        if (path) open_sheet({path, {}, std::nullopt});
        refresh_title();
        auto timer = Application::instance()->set_interval(2000, [this] {
            if (sheet_.target.version) refresh_title();
        });
        window()->on_close.connect([timer] { Application::instance()->cancel_timer(timer); });
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int pad = ui_px(13), gap = ThemeManager::instance().spacing(), row = ThemeManager::instance().control_height();
        dialog_->arrange({0, 0, width(), height()});
        int tool_width = (width() - 2 * pad - 3 * gap) / 4;
        for (int i = 0; i < 4; ++i)
            tools_[i]->set_bounds({pad + i * (tool_width + gap), pad, tool_width, row});
        int history_width = width() >= ui_px(490) ? width() / 3 : 0;
        int left_width = width() - 2 * pad - (history_width ? history_width + gap : 0);
        int cell = (left_width - gap * 3) / 4;
        input_->set_bounds({pad, pad + row + gap, width() - 2 * pad, row});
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
        keys_.back()->set_bounds({pad, start + 5 * (button_height + gap), left_width, button_height});
        history_->set_visible(history_width > 0);
        copy_->set_visible(true);
        if (history_width > 0) {
            int history_x = pad + left_width + gap;
            history_->set_bounds({history_x, start + row, history_width, height() - start - row * 2 - pad - gap});
            copy_->set_bounds({history_x, height() - row - pad, history_width, row});
        } else {
            copy_->set_bounds({pad, start + 6 * (button_height + gap), left_width, copy_height});
        }
    }

protected:
    void on_key_down(KeyEvent &event) override {
        if (busy() || !event.modifiers().ctrl) return;
        switch (event.keysym()) {
        case XK_n: case XK_N: replace(false); break;
        case XK_o: case XK_O: replace(true); break;
        case XK_s: case XK_S: save(event.modifiers().shift); break;
        default: return;
        }
        event.accept();
    }

    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        int pad = ui_px(13);
        Rect state{pad, input_->bounds().bottom() + ui_px(3), width() - 2 * pad, ui_px(30)};
        painter.draw_text(state, error_.empty() ? result_ : error_,
                          error_.empty() ? theme.title_font() : theme.caption_font(),
                          error_.empty() ? theme.text_primary() : theme.danger(), TextAlignment::Right);
        if (history_->is_visible())
            painter.draw_text({history_->pos().x, history_->pos().y - ui_px(35), history_->width(), ui_px(28)},
                              "History · " + std::to_string(sheet_.records.size()), theme.default_font(), theme.text_secondary());
    }

private:
    bool busy() const { return dialog_->is_visible() || (picker_ && picker_->is_visible()); }

    void refresh_title() {
        auto &target = sheet_.target;
        auto name = target.path.empty() ? "Untitled" : target.path.substr(target.path.rfind('/') + 1);
        if (target.version && !CalcDocument::current(target)) name += " [changed or unavailable]";
        auto title = (dirty_ ? "* " : "") + name + " — Calculator";
        if (window()->title() != title) window()->set_title(title);
    }

    void refresh_history() {
        std::vector<ListEntry> rows;
        rows.reserve(sheet_.records.size());
        for (auto it = sheet_.records.rbegin(); it != sheet_.records.rend(); ++it) {
            auto prefix = it->corrected_line ? "! L" + std::to_string(it->corrected_line) + " · " : "";
            rows.push_back({prefix + it->result, it->expression, {}});
        }
        history_->set_entries(std::move(rows));
        copy_->set_enabled(!result_.empty());
        input_->set_focus();
        refresh_title();
        update();
    }

    void report(std::string message) {
        error_ = std::move(message);
        input_->set_focus();
        update();
    }

    void install(Worksheet next, bool corrected) {
        if (next.target.version && !CalcDocument::current(next.target)) return report("File changed. Open again.");
        sheet_ = std::move(next);
        dirty_ = corrected;
        result_ = sheet_.records.empty() ? "" : sheet_.records.back().result;
        input_->set_text("");
        error_.clear();
        refresh_history();
    }

    void open_sheet(CalcDocument::Target target) {
        Worksheet next;
        next.target = std::move(target);
        size_t line = 0;
        auto error = next.load(line);
        if (!error.empty()) return report(error);
        if (!line) return install(std::move(next), false);
        dialog_->present("Saved results differ", "First difference on line " + std::to_string(line) +
                         ".\nOpen with recalculated results marked !?", "Recalculate",
                         [this, next = std::move(next)]() mutable { install(std::move(next), true); });
    }

    using Action = std::function<void()>;

    void confirm(Action proceed) {
        if (!dirty_) return proceed();
        dialog_->present("Unsaved calculations", "Save the worksheet before continuing?", "Save",
                         [this, proceed] { save(false, proceed); }, "Discard", proceed);
    }

    void replace(bool open) {
        if (busy()) return;
        confirm([this, open] {
            if (!open) return install({}, false);
            picker_ = std::make_shared<FilePicker>("Open worksheet", false, sheet_.target.path, window());
            picker_->set_multiple(true); // receive the picker-approved file and parent versions
            picker_->on_paths.connect([this](const auto &files) {
                if (files.size() != 1) return report("Choose one worksheet.");
                const auto &file = files.front();
                open_sheet({file.path, file.parent, file.version});
            });
            picker_->show();
        });
    }

    void write_sheet(CalcDocument::Target target, Action after) {
        auto error = CalcDocument::save_sheet(target, sheet_.serialize());
        if (!error.empty()) {
            // A successful rename followed by failed directory sync still
            // establishes the version to guard on the next Save.
            if (target.version) sheet_.target = target;
            refresh_title();
            return report(error);
        }
        sheet_.target = std::move(target);
        dirty_ = false;
        error_.clear();
        for (auto &row : sheet_.records) row.corrected_line = 0;
        refresh_history();
        if (after) after();
    }

    void save(bool as, Action after = {}) {
        if (busy()) return;
        if (!as && sheet_.target.version) return write_sheet(sheet_.target, after);
        picker_ = std::make_shared<FilePicker>("Save worksheet as", true, sheet_.target.path, window(),
            std::vector<FilePicker::Filter>{{"Text worksheet", {"txt"}}});
        picker_->set_save_extension("txt");
        picker_->on_save().connect([this, after](const auto &target) {
            if (target.path == sheet_.target.path) return write_sheet(sheet_.target, after);
            if (target.version) return report("Name already in use. Choose a new name.");
            write_sheet(target, after);
        });
        picker_->show();
    }

    void press(std::string symbol) {
        auto text = input_->text();
        if (symbol == "=") { calculate(); return; }
        if (symbol == "C") text.clear();
        else if (symbol == "⌫") { if (!text.empty()) text.resize(Utf8::previous(text, text.size())); }
        else {
            if (symbol == "×") symbol = "*";
            else if (symbol == "÷") symbol = "/";
            else if (symbol == "−") symbol = "-";
            text += symbol;
        }
        input_->set_text(text);
        input_->set_focus();
        error_.clear();
        update();
    }

    void calculate() {
        if (busy()) return;
        auto expression = input_->text();
        if (expression.empty()) return;
        if (!Utf8::valid(expression) || expression.find_first_of("\r\n") != std::string::npos)
            return report("Enter a single expression.");
        Expression parser(expression);
        double value;
        if (!parser.evaluate(value)) {
            error_ = parser.error();
            update();
            return;
        }
        auto result = format_result(value);
        if (!sheet_.append(std::move(expression), result)) return report("Worksheet full. Save and start a new one.");
        dirty_ = true;
        result_ = std::move(result);
        error_.clear();
        input_->set_text(result_);
        refresh_history();
    }

    std::shared_ptr<TextBox> input_{std::make_shared<TextBox>()};
    std::shared_ptr<ListBox> history_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> copy_{std::make_shared<Button>("Copy result")};
    std::vector<std::shared_ptr<Button>> keys_, tools_;
    std::shared_ptr<DialogPanel> dialog_{std::make_shared<DialogPanel>()};
    std::shared_ptr<FilePicker> picker_;
    Worksheet sheet_;
    bool dirty_{};
    std::string result_, error_;
};

} // namespace

int main(int argc, char **argv) {
    Application app(argc, argv);
    if (!X11Backend::instance().display()) return 1;
    auto window = std::make_shared<Window>(Size{ui_px(580), ui_px(420)}, "Calculator");
    window->set_app_id("szpontcalc");
    auto calculator = std::make_shared<Calculator>();
    window->set_root_widget(calculator);
    window->show();
    calculator->start(argc > 1 ? argv[1] : nullptr);
    return app.exec();
}
