#pragma once

#include <SzpontUI/SzpontUI.hpp>
#include "ViewerLocale.hpp"

namespace SzpontView {

// Signal emission snapshots its slots. A window may already have closed by
// the time its slot is reached, even after disconnecting on the UI thread.
class RegionObserver {
    SzpontUI::ConnectionId id_{};
    std::shared_ptr<bool> language_ = std::make_shared<bool>(polish());
public:
    explicit RegionObserver(std::function<void()> refresh) {
        id_ = SzpontUI::ThemeManager::instance().region_changed.connect(
            [weak = std::weak_ptr<bool>(language_), refresh = std::move(refresh)](auto region) {
                auto current = weak.lock();
                const bool pl = region && region->messages == "pl_PL.UTF-8";
                if (current && std::exchange(*current, pl) != pl) refresh();
            });
    }
    void disconnect() {
        language_.reset();
        if (id_) SzpontUI::ThemeManager::instance().region_changed.disconnect(std::exchange(id_, 0));
    }
    ~RegionObserver() { disconnect(); }
};

struct Localized {
    virtual void translate() = 0;
    virtual ~Localized() = default;
};

template<class Control>
class Captioned : public Control, public Localized {
    Message caption_;
public:
    template<class... Args>
    explicit Captioned(Message text = {}, Args&&... args)
        : Control(text.render(), std::forward<Args>(args)...), caption_(std::move(text)) {}
    void set_text(Message text) { caption_ = std::move(text); translate(); }
    void translate() override { Control::set_text(caption_.render()); }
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
        translate();
        SzpontUI::ListBox::set_entries({}, preserve);
    }
    void translate() override {
        display_.resize(rows_.size());
        for (size_t i = 0; i < rows_.size(); ++i)
            display_[i] = {rows_[i].title.render(), rows_[i].detail.render(), rows_[i].icon};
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
        translate();
    }
    void translate() override {
        if (is_visible()) set_labels(title_.render(), body_.render(), action_.render(),
                                     alternative_.render(), tr("Cancel").render());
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
    RegionObserver region_{[this] {
        Window::set_title(title_.render());
        for (auto &child : children())
            if (auto *control = dynamic_cast<Localized *>(child.get())) control->translate();
        language_changed();
        update();
    }};
protected:
    virtual void language_changed() {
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
        on_close.connect([this] { region_.disconnect(); });
    }
};

class ViewPicker : public SzpontUI::FilePicker {
    Message title_;
    RegionObserver region_{[this] { set_title(title_.render()); }};
public:
    template<class... Args>
    ViewPicker(Message title, Args&&... args)
        : FilePicker(title.render(), std::forward<Args>(args)...), title_(std::move(title)) {
        on_close.connect([this] { region_.disconnect(); });
    }
};

} // namespace SzpontView
