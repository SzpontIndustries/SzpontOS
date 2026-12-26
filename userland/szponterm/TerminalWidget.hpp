#pragma once

#include "TerminalSession.hpp"
#include <SzpontUI/SzpontUI.hpp>
#include <array>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace SzponTerm {

class TerminalWidget final : public SzpontUI::Widget {
public:
    TerminalWidget(SzpontUI::Window &window, std::vector<std::string> initial_exec,
                   std::string initial_title);
    ~TerminalWidget() override;

    void start();
    void add_tab(const std::vector<std::string> &exec_args = {},
                 const std::string &custom_title = {});
    void close_tab(int index);
    void switch_tab(int index);
    void toggle_search();
    void zoom(int delta);
    void reset_zoom();
    void copy_selection();
    void paste_clipboard();
    void clear_active();
    void open_preferences();
    void tick_cursor_blink();
    void check_children();
    void apply_profile();
    void arrange(SzpontUI::Rect bounds) override;

    int cell_width() const { return cell_w_; }
    int cell_height() const { return cell_h_; }
    SzpontUI::Size chrome_size() const;

protected:
    void on_paint(SzpontUI::Painter &painter) override;
    void on_mouse_down(SzpontUI::MouseEvent &event) override;
    void on_mouse_move(SzpontUI::MouseEvent &event) override;
    void on_mouse_up(SzpontUI::MouseEvent &event) override;
    void on_mouse_wheel(SzpontUI::MouseEvent &event) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;
    void on_focus_in(SzpontUI::Event &event) override;
    void on_focus_out(SzpontUI::Event &event) override;

private:
    struct TabState {
        std::shared_ptr<TerminalSession> session;
        bool has_selection{false};
        TermCoord sel_anchor;
        TermCoord sel_end;
        std::vector<SearchMatch> matches;
        int active_match{-1};
        int mouse_buttons{};
        TermCoord last_mouse{-1, -1};
        bool alternate{};
    };

    struct Palette {
        SzpontUI::Color bg;
        SzpontUI::Color fg;
        SzpontUI::Color cursor;
        SzpontUI::Color cursor_text;
        SzpontUI::Color chrome_bg;
        SzpontUI::Color chrome_border;
        SzpontUI::Color accent;
    };

    Palette current_palette() const;
    bool tab_bar_visible() const;
    void update_font_metrics();
    void update_layout_metrics();
    void sync_window_title();
    void run_search(bool advance = false, int dir = 1);
    std::shared_ptr<SzpontUI::GlyphBitmap> resolve_glyph(uint32_t codepoint);
    bool draw_special_glyph(SzpontUI::Painter &painter, uint32_t cp, SzpontUI::Rect cell,
                            SzpontUI::Color color);
    TermCoord hit_cell(SzpontUI::Point pos) const;
    void report_mouse(SzpontUI::MouseEvent &event, int code, bool release = false);
    void reset_blink();
    void show_toast(std::string text);
    void paint_tab_bar(SzpontUI::Painter &painter, const Palette &pal);
    void paint_terminal(SzpontUI::Painter &painter, const Palette &pal);
    void paint_scrollbar(SzpontUI::Painter &painter, const Palette &pal);
    void paint_status_bar(SzpontUI::Painter &painter, const Palette &pal);
    void paint_context_menu(SzpontUI::Painter &painter, const Palette &pal);

    SzpontUI::Window &window_;
    std::vector<std::string> initial_exec_;
    std::string initial_title_;
    SzpontUI::TerminalProfile profile_;
    int font_size_override_{0};

    SzpontUI::Font mono_font_{"DejaVu Sans Mono", 14, SzpontUI::FontWeight::Regular};
    int cell_w_{8};
    int cell_h_{18};
    int baseline_{14};
    std::array<std::shared_ptr<SzpontUI::GlyphBitmap>, 128> ascii_cache_{};
    std::array<bool, 128> ascii_resolved_{};
    std::map<uint32_t, std::shared_ptr<SzpontUI::GlyphBitmap>> unicode_cache_;

    std::vector<TabState> tabs_;
    int active_tab_{0};

    // Layout regions
    SzpontUI::Rect tab_bar_rect_;
    SzpontUI::Rect canvas_rect_;
    SzpontUI::Rect grid_rect_;
    SzpontUI::Rect scrollbar_rect_;
    SzpontUI::Rect status_rect_;
    SzpontUI::Rect search_bar_rect_;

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

    // Search overlay widgets
    bool search_open_{false};
    std::shared_ptr<SzpontUI::TextBox> search_box_{std::make_shared<SzpontUI::TextBox>()};
    std::shared_ptr<SzpontUI::Button> search_prev_{std::make_shared<SzpontUI::Button>("<")};
    std::shared_ptr<SzpontUI::Button> search_next_{std::make_shared<SzpontUI::Button>(">")};
    std::shared_ptr<SzpontUI::Button> search_close_{std::make_shared<SzpontUI::Button>("x")};

    // Context menu
    bool menu_open_{false};
    SzpontUI::Rect menu_rect_;
    int menu_hovered_{-1};
    std::vector<std::string> menu_items_{"Copy", "Paste", "Find", "New Tab", "Clear", "Zoom +", "Zoom -", "Preferences"};

    // Interaction state
    bool selecting_{false};
    bool dragging_scrollbar_{false};
    int sb_drag_y_{0};
    int sb_drag_offset_{0};
    int click_streak_{0};
    std::chrono::steady_clock::time_point last_click_time_{};
    SzpontUI::Point last_click_pos_{};
    bool cursor_blink_on_{true};
    bool bell_flash_{false};
    std::string toast_text_;
    std::chrono::steady_clock::time_point toast_until_{};

    SzpontUI::ConnectionId theme_conn_{0};
    SzpontUI::ConnectionId term_conn_{0};
};

} // namespace SzponTerm
