#pragma once

#include <SzpontUI/SzpontUI.hpp>
#include "ViewerLocale.hpp"

namespace SzpontView {

// Signal emission snapshots its slots. A window may already have closed by
// the time its slot is reached, even after disconnecting on the UI thread.
class WindowCallbacks {
    SzpontUI::ConnectionId id_{};
    struct Lifetime {};
    std::shared_ptr<Lifetime> lifetime_ = std::make_shared<Lifetime>();
public:
    template<class Callback>
    auto while_open(Callback callback) const {
        return [weak = std::weak_ptr<Lifetime>(lifetime_), callback = std::move(callback)](auto... args) {
            if (!weak.expired()) callback(args...);
        };
    }
    explicit WindowCallbacks(std::function<void(bool)> refresh) {
        id_ = ViewerLocale::instance().changed.connect(while_open(std::move(refresh)));
    }
    void disconnect() {
        lifetime_.reset();
        if (id_) ViewerLocale::instance().changed.disconnect(std::exchange(id_, 0));
    }
    ~WindowCallbacks() { disconnect(); }
};

struct Localized {
    virtual void translate(bool pl) = 0;
    virtual ~Localized() = default;
};

template<class Control>
class Captioned : public Control, public Localized {
    Message caption_;
public:
    template<class... Args>
    explicit Captioned(Message text = {}, Args&&... args)
        : Control(text.render(), std::forward<Args>(args)...), caption_(std::move(text)) {}
    void set_text(Message text) { caption_ = std::move(text); translate(polish()); }
    void translate(bool pl) override { Control::set_text(caption_.render(pl)); }
};
using ViewButton = Captioned<SzpontUI::Button>;
using ViewLabel = Captioned<SzpontUI::Label>;
using ViewCheckBox = Captioned<SzpontUI::CheckBox>;

struct ViewEntry { Message title, detail; std::string icon; };

class ViewList : public SzpontUI::ListBox, public Localized {
    std::vector<ViewEntry> rows_;
    std::vector<SzpontUI::ListEntry> display_;
    int item_count() const override { return static_cast<int>(display_.size()); }
    const SzpontUI::ListEntry &item_at(int i) const override { return display_[i]; }
public:
    void set_entries(std::vector<ViewEntry> rows, bool preserve = false) {
        rows_ = std::move(rows);
        translate(polish());
        SzpontUI::ListBox::set_entries({}, preserve);
    }
    void translate(bool pl) override {
        display_.resize(rows_.size());
        for (size_t i = 0; i < rows_.size(); ++i)
            display_[i] = {rows_[i].title.render(pl), rows_[i].detail.render(pl), rows_[i].icon};
        update();
    }
};

class ViewDialog : public SzpontUI::DialogPanel, public Localized {
    Message title_, body_, action_, alternative_;
public:
    void present(Message title, Message body, Message action, std::function<void()> callback,
                 Message alternative = {}, std::function<void()> alternate = {}) {
        title_ = std::move(title);
        body_ = std::move(body);
        action_ = std::move(action);
        alternative_ = std::move(alternative);
        DialogPanel::present(title_.render(), body_.render(), action_.render(), std::move(callback),
                             alternative_.render(), std::move(alternate));
        translate(polish());
    }
    void translate(bool pl) override {
        if (is_visible()) set_labels(title_.render(pl), body_.render(pl), action_.render(pl),
                                     alternative_.render(pl), tr("Cancel").render(pl));
    }
};

class ViewerWindow : public SzpontUI::Window {
    Message title_;
    int design_width_{};
    struct Placement {
        std::shared_ptr<SzpontUI::Widget> widget;
        int x, y, w, h;
        void apply() const {
            using SzpontUI::ui_px;
            widget->set_bounds({ui_px(viewer_span(x)), ui_px(y), ui_px(viewer_span(w)), ui_px(h)});
        }
    };
    std::vector<Placement> placements_;
protected:
    // Only closing the window invalidates pending deliveries. A presentation
    // change must not cancel a job or resubmit its publication callback.
    WindowCallbacks callbacks_{[this](bool pl) {
        Window::set_title(title_.render(pl));
        for (auto &child : children())
            if (auto *control = dynamic_cast<Localized *>(child.get())) control->translate(pl);
        language_changed(pl);
        update();
    }};
    virtual void language_changed(bool) {
        if (design_width_) resize({SzpontUI::ui_px(viewer_span(design_width_)), height()});
        for (auto &placement : placements_) placement.apply();
        for (auto &child : children())
            if (auto *dialog = dynamic_cast<ViewDialog *>(child.get())) dialog->arrange({0, 0, width(), height()});
    }
    void set_title(Message title) {
        title_ = std::move(title);
        Window::set_title(title_.render());
    }
public:
    ViewerWindow(int w, int h, Message title)
        : ViewerWindow({SzpontUI::ui_px(viewer_span(w)), SzpontUI::ui_px(h)}, std::move(title)) {
        design_width_ = w;
    }
    void place_control(std::shared_ptr<SzpontUI::Widget> widget, int x, int y, int w, int h) {
        add_child(widget);
        placements_.push_back({std::move(widget), x, y, w, h});
        placements_.back().apply();
    }
    ViewerWindow(SzpontUI::Size size, Message title)
        : Window(size, title.render()), title_(std::move(title)) {
        on_close.connect([this] { callbacks_.disconnect(); });
    }
};

class ViewPicker : public SzpontUI::FilePicker {
    Message title_;
    WindowCallbacks callbacks_{[this](bool pl) { set_title(title_.render(pl)); }};
public:
    template<class... Args>
    ViewPicker(Message title, Args&&... args)
        : FilePicker(title.render(), std::forward<Args>(args)...), title_(std::move(title)) {
        on_close.connect([this] { callbacks_.disconnect(); });
    }
};

} // namespace SzpontView
