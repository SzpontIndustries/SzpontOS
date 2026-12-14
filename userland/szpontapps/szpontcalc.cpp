/*
 * SzpontOS calculator
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <SzpontUI/SzpontUI.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cctype>

using namespace SzpontUI;

namespace {

std::string format_result(double value) {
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
    return mantissa + exponent;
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
            char *end = nullptr;
            const char *start = text_.c_str() + position_;
            errno = 0;
            result = strtod(start, &end);
            if (end == start) error_ = "Enter a valid number.";
            else if (errno == ERANGE) error_ = "The number is outside the supported range.";
            position_ += static_cast<size_t>(end - start);
        } else error_ = "Enter a valid expression.";
        while (error_.empty() && peek() == '%') { ++position_; result /= 100; }
        return result;
    }

    std::string text_, error_;
    size_t position_{0};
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
            input_->set_text(results_[index].second);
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
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int pad = ui_px(13), gap = ThemeManager::instance().spacing(), row = ThemeManager::instance().control_height();
        int history_width = width() >= ui_px(490) ? ui_px(170) : 0;
        int left_width = width() - 2 * pad - (history_width ? history_width + gap : 0);
        int cell = (left_width - gap * 3) / 4;
        input_->set_bounds({pad, pad, width() - 2 * pad, row});
        int start = pad + row + ui_px(37);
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
    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        int pad = ui_px(13);
        Rect state{pad, input_->bounds().bottom() + ui_px(3), width() - 2 * pad, ui_px(30)};
        painter.draw_text(state, error_.empty() ? result_ : error_,
                          error_.empty() ? theme.title_font() : theme.caption_font(),
                          error_.empty() ? theme.text_primary() : theme.danger(), TextAlignment::Right);
        if (history_->is_visible())
            painter.draw_text({history_->pos().x, history_->pos().y - ui_px(35), history_->width(), ui_px(28)},
                              "History", theme.default_font(), theme.text_secondary());
    }

private:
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
        auto expression = input_->text();
        if (expression.empty()) return;
        Expression parser(expression);
        double value;
        if (!parser.evaluate(value)) {
            error_ = parser.error();
            update();
            return;
        }
        result_ = format_result(value);
        error_.clear();
        copy_->set_enabled(true);
        input_->set_text(result_);
        input_->set_focus();
        results_.insert(results_.begin(), {std::move(expression), result_});
        if (results_.size() > 40) results_.pop_back();
        std::vector<ListEntry> rows;
        for (const auto &item : results_) rows.push_back({item.second, item.first, {}});
        history_->set_entries(std::move(rows));
        update();
    }

    std::shared_ptr<TextBox> input_{std::make_shared<TextBox>()};
    std::shared_ptr<ListBox> history_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> copy_{std::make_shared<Button>("Copy result")};
    std::vector<std::shared_ptr<Button>> keys_;
    std::vector<std::pair<std::string, std::string>> results_;
    std::string result_, error_;
};

} // namespace

int main(int argc, char **argv) {
    Application app(argc, argv);
    if (!X11Backend::instance().display()) return 1;
    auto window = std::make_shared<Window>(Size{ui_px(512), ui_px(360)}, "Calculator");
    window->set_app_id("szpontcalc");
    window->set_root_widget(std::make_shared<Calculator>());
    window->show();
    window->focus_next();
    return app.exec();
}
