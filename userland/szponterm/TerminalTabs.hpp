#pragma once

#include <SzpontTerminal/TerminalWidget.hpp>

namespace SzponTerm {

class TerminalTabs final : public SzpontUI::Widget {
public:
    explicit TerminalTabs(SzpontUI::Window &window);
    ~TerminalTabs() override;
    bool add_tab(const std::vector<std::string> &command = {}, const std::string &title = {});
    void arrange(SzpontUI::Rect bounds) override;

private:
    void close_tab(int index);
    void switch_tab(int index);
    void open_preferences();
    void shortcut(SzpontUI::KeyEvent &event, bool application);
    void sync_window_title();
    void update_hints();
    bool tab_bar_visible() const;
    void on_paint(SzpontUI::Painter &painter) override;
    void on_mouse_down(SzpontUI::MouseEvent &event) override;

    SzpontUI::Window &window_;
    SzpontUI::ConnectionId profile_connection_{};
    std::vector<std::shared_ptr<SzpontTerminal::TerminalWidget>> tabs_;
    int active_tab_{};
    SzpontUI::Rect tab_bar_rect_;
    struct TabHit {
        SzpontUI::Rect box;
        SzpontUI::Rect close_box;
    };
    std::vector<TabHit> tab_hits_;
    SzpontUI::Rect new_tab_btn_;
    SzpontUI::Rect find_btn_;
    SzpontUI::Rect zoom_out_btn_;
    SzpontUI::Rect zoom_in_btn_;
    SzpontUI::Rect clear_btn_;
    SzpontUI::Rect prefs_btn_;

    // Standalone terminal preferences dialog
    std::shared_ptr<SzpontUI::Window> prefs_win_;
};

} // namespace SzponTerm
