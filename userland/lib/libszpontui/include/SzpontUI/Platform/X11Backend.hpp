#pragma once

#include <SzpontUI/Platform/PlatformBackend.hpp>
#include <map>
#include <cstdint>

// Forward declarations for X11 types to keep header lean
typedef struct _XDisplay Display;
typedef unsigned long XID;
typedef XID Window_X11;
typedef struct _XGC *GC;
typedef struct _XImage XImage;

#include <functional>

namespace SzpontUI {

using RawEventFilter = std::function<bool(const void *native_event)>;

struct X11WindowData {
    Window *ui_window{nullptr};
    Window_X11 x_win{0};
    GC gc{nullptr};
    Size size;
    XImage *ximage{nullptr};
    bool use_shm{false};
    void *shm_info{nullptr};
    char *shmaddr{nullptr};
    void *input_context{nullptr};
    unsigned long dead_key{0};
};

class X11Backend : public IPlatformBackend {
public:
    static X11Backend &instance();

    bool initialize() override;
    void shutdown() override;

    void *create_window(Window *win, Size size, const std::string &title) override;
    void destroy_window(void *handle) override;
    void set_title(void *handle, const std::string &title) override;
    void resize_window(void *handle, Size size) override;
    void show_window(void *handle) override;
    void hide_window(void *handle) override;

    void present(void *handle, const BitmapSurface &surface, const Rect &dirty_rect) override;

    int connection_fd() const override;
    void pump_events() override;

    void set_app_id(void *handle, const std::string &id);
    void copy_text(void *handle, const std::string &text);
    void paste_text(void *handle, std::function<void(const std::string &)> callback);
    void set_position(void *handle, Point pos) override;
    void set_override_redirect(void *handle, bool val) override;
    Size screen_size() const override;

    Display *display() const { return dpy_; }
    Window_X11 root_window() const { return root_; }
    int screen() const { return screen_; }
    bool has_shm() const { return has_shm_; }
    unsigned long atom_net_wm_name() const { return net_wm_name_; }
    unsigned long atom_utf8() const { return utf8_; }
    unsigned long atom_net_workarea() const { return net_workarea_; }
    unsigned long atom_net_wm_window_type() const { return net_wm_window_type_; }
    unsigned long atom_net_wm_window_type_dialog() const { return net_wm_window_type_dialog_; }
    int screen_depth() const;
    std::string server_vendor() const;
    bool keyboard_repeat() const;
    std::string keyboard_layout() const;
    bool set_keyboard_layout(const std::string &layout);
    void notify_session_settings();
    static constexpr const char *session_settings_atom = "_SZPONT_SESSION_SETTINGS";
    void set_keyboard_repeat(bool enabled);
    void pointer_control(int &accel_num, int &threshold) const;
    void set_pointer_control(int accel_num, int threshold);
    void set_window_size_hints(void *handle, Size base, Size inc, Size min_sz);

    void set_raw_event_filter(RawEventFilter filter) { raw_event_filter_ = std::move(filter); }

private:
    X11Backend();
    ~X11Backend() override;

    Display *dpy_{nullptr};
    int screen_{0};
    Window_X11 root_{0};
    unsigned long wm_delete_window_{0};
    unsigned long net_wm_name_{0}, net_workarea_{0};
    unsigned long net_wm_window_type_{0}, net_wm_window_type_dialog_{0};
    unsigned long default_cursor_{0};
    bool has_shm_{false};
    void *input_method_{nullptr};
    int xkb_event_{-1};
    unsigned long clipboard_{0}, utf8_{0}, targets_{0}, clipboard_data_{0}, incr_{0};
    Window_X11 clipboard_owner_{0};
    Window_X11 clipboard_requestor_{0};
    std::string clipboard_text_;
    std::string clipboard_chunks_;
    bool clipboard_incremental_{false};
    std::function<void(const std::string &)> paste_callback_;
    std::map<Window_X11, X11WindowData*> windows_;
    RawEventFilter raw_event_filter_;
};

} // namespace SzpontUI
