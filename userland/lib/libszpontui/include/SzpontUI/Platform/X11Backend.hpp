#pragma once

#include <SzpontUI/Platform/PlatformBackend.hpp>
#include <map>
#include <bitset>
#include <string>
#include <vector>
#include <chrono>
#include <memory>
#include <optional>
#include <cstdint>
#include <stdio.h>
#include <string_view>

// Forward declarations for X11 types to keep header lean
typedef struct _XDisplay Display;
typedef unsigned long XID;
typedef XID Window_X11;
typedef struct _XGC *GC;
typedef struct _XImage XImage;
union _XEvent;

#include <functional>

namespace SzpontSession { struct ActiveProfile; }

namespace SzpontUI {

using RawEventFilter = std::function<bool(const void *native_event)>;

struct X11Startup {
    Display *display{};
    XID sender{};
    uint32_t time{}, desktop{};
    std::string id, wm_class;
    bool interactive{true};

    void announce(int pid, const std::string &program);
    void complete() const;
};

struct DisplayMode {
    XID output{}, crtc{}, mode{}, config_time{};
    std::string name, key, monitor_id, topology_id;
    int width{}, height{}, millihertz{};
    bool current{};
    Size framebuffer{}, millimeters{};
    Point origin{};
    unsigned short rotation{};
    std::vector<XID> outputs;
};

struct DisplayRecovery {
    std::vector<std::string> connected;
    unsigned attempts{};
    bool pending{}, snapshot_valid{};
    std::chrono::steady_clock::time_point retry_at{};
};

// ClientMessage wire values: append new outcomes without renumbering existing ones.
enum class DisplayReply { Rejected, Preview, Kept, Reverted, SaveFailed, RestoreFailed,
                          ProfileConflict, SyncUncertain, RollbackFailed };

struct X11WindowData {
    Window *ui_window{nullptr};
    Window_X11 x_win{0};
    GC gc{nullptr};
    Size size;
    struct Presentation;
    std::unique_ptr<Presentation> presentation;
    bool shm_disabled{};
    bool resize_pending{};
    void *input_context{nullptr};
    struct Composition {
        unsigned long starter{};
        std::u32string prefix;
        bool unicode{};
        unsigned value{}, digits{}, invalid_tail{};
    } compose;
    std::bitset<256> local_keys;
    std::function<bool(const std::vector<std::string> &)> file_drop;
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
    bool drag_files(void *handle, const std::vector<std::string> &paths);
    void set_file_drop_handler(void *handle, std::function<bool(const std::vector<std::string> &)> handler);
    using PasteResult = std::optional<std::string>;
    using PasteCallback = std::function<void(PasteResult)>;
    enum class Channel { Clipboard, Primary };
    bool copy_text(void *handle, const std::string &text);
    bool copy_text(void *handle, const std::string &text, Channel channel);
    void paste_text(void *handle, PasteCallback callback, const void *recipient = nullptr);
    void paste_text(void *handle, PasteCallback callback, const void *recipient, Channel channel);
    struct SelectionData {
        Window_X11 owner{};
        std::string format, bytes;
    };
    struct FileSource {
        std::string path;
        file_version_t version{};
    };
    struct FileOffer {
        unsigned long transaction{};
        bool cut{};
        std::vector<FileSource> files;
    };
    using FileFormats = std::map<std::string, std::string>;
    static FileFormats encode_files(const FileOffer &offer);
    static bool decode_files(const std::string &format, std::string_view bytes, FileOffer &offer);
    using SelectionCallback = std::function<void(std::optional<SelectionData>)>;
    static constexpr size_t clipboard_limit = 8 * 1024 * 1024;
    static constexpr const char *png_format = "image/png";
    bool copy_data(void *handle, const std::map<std::string, std::string> &formats,
                   std::function<void()> on_clear = {});
    void paste_data(void *handle, const std::vector<std::string> &preferences,
                    SelectionCallback callback, const void *recipient);
    bool selection_current(Window_X11 owner) const;
    struct ClipboardWatch {
        Window_X11 window{}, owner{};
        int event_type{-1};
        unsigned long baseline{};
        uint64_t generation{};
    };
    ClipboardWatch watch_clipboard(Window_X11 window);
    void reset_clipboard_watch(ClipboardWatch &watch);
    bool update_clipboard_watch(ClipboardWatch &watch, const union _XEvent &event);
    bool begin_cut(void *handle, Window_X11 owner);
    void end_cut(void *handle, Window_X11 owner, bool published, const FileFormats &remaining = {});
    void cancel_pastes(const void *recipient);
    int clipboard_timeout();
    void save_clipboard(void *closing_window = nullptr);
    static constexpr const char *save_property = "_SZPONT_SAVE_TARGETS";
    void pump_clipboard();
    bool saving_clipboard() const { return save_manager_ != 0; }
    using ClipboardSnapshot = std::map<XID, std::shared_ptr<const std::string>>;
    using SnapshotCallback = std::function<void(ClipboardSnapshot)>;
    void request_snapshot(XID manager, XID source, const std::vector<XID> &requested,
                          SnapshotCallback callback, const void *recipient);
    bool adopt_snapshot(XID manager, XID source, XID requestor, XID time, ClipboardSnapshot formats);
    void discard_snapshot(XID manager);
    void set_position(void *handle, Point pos) override;
    void set_override_redirect(void *handle, bool val) override;
    Size screen_size() const override;
    std::vector<DisplayMode> display_modes() const;
    bool recover_display(DisplayRecovery &recovery, std::vector<DisplayMode> *snapshot = nullptr);
    bool change_mode(const DisplayMode &target, DisplayMode &previous);
    bool restore_mode(const DisplayMode &previous);
    static constexpr const char *display_atom = "_SZPONT_DISPLAY_TRIAL";
    void request_mode(void *handle, unsigned serial, const DisplayMode &mode);
    void decide_mode(void *handle, unsigned serial, bool keep);
    std::function<void(unsigned, DisplayReply)> on_display_reply;
    std::function<void()> on_display_change;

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
    struct InputControls {
        bool repeat;
        int numerator, denominator, threshold;
        int delay_ms, interval_ms; // Preserve exact XKB timing for rollback.
    };
    bool input_controls(InputControls &out) const;
    bool set_input_controls(const InputControls &controls);
    std::string keyboard_layout() const;
    bool set_keyboard_layout(const std::string &layout);
    void notify_session_settings();
    static constexpr const char *session_settings_atom = "_SZPONT_SESSION_SETTINGS";
    void set_window_size_hints(void *handle, Size base, Size inc, Size min_sz);

    void set_raw_event_filter(RawEventFilter filter) { raw_event_filter_ = std::move(filter); }

private:
    friend class ThemeManager;
    bool read_active_profile(SzpontSession::ActiveProfile &profile);
    XID activation_atom_{};
    int activation_event_{-1};
    X11Backend();
    ~X11Backend() override;

    Display *dpy_{nullptr};
    std::string startup_id_;
    XID user_time_atom_{};
    int screen_{0};
    Window_X11 root_{0};
    unsigned long wm_delete_window_{0}, wm_protocols_{0}, net_wm_ping_{0};
    unsigned long net_wm_name_{0}, net_workarea_{0};
    unsigned long net_wm_window_type_{0}, net_wm_window_type_dialog_{0};
    unsigned long default_cursor_{0};
    bool has_shm_{false};
    int shm_event_{-1}, shm_opcode_{};
    bool presentation_event(const union _XEvent &event);
    int presentation_timeout();
    void *input_method_{nullptr};
    int xkb_event_{-1};
    int randr_event_{-1};
    XID display_atom_{};
    unsigned long clipboard_{0}, utf8_{0}, targets_{0}, clipboard_data_{0}, incr_{0};
    unsigned long multiple_{0}, timestamp_{0}, timestamp_property_{0}, atom_pair_{0};
    unsigned long mime_utf8_{0}, plain_{0}, text_atom_{0}, compound_text_{0};
    using Clock = std::chrono::steady_clock;
    using Snapshot = std::shared_ptr<const std::string>;
    struct Offer {
        Window_X11 owner{}, publisher{};
        XID timestamp{};
        ClipboardSnapshot formats;
    } clipboard_offer_, primary_offer_, drag_offer_;
    struct {
        XID aware, enter, position, status, leave, drop, finished, selection, types, copy;
    } xdnd_{};
    struct Drag {
        XID target{}, time{};
        Point point{}, sent{};
        Rect status_area{};
        bool waiting{}, answered{}, accepted{}, released{}, dropped{};
        Clock::time_point deadline{}, check{};
    } drag_;
    struct Drop {
        XID source{}, window{};
        bool supported{}, accepted{}, converting{};
        Clock::time_point deadline{}, check{};
    } drop_;
    const union _XEvent *motion_{};
    bool drag_event(const union _XEvent &event);
    void drag_position(Point point, XID time);
    void advance_drag();
    void end_drag();
    void end_drop();
    void cancel_dnd(XID window);
    bool dnd_message(XID window, XID type, XID sender, XID a = 0, XID b = 0, XID c = 0, XID d = 0);
    Offer &offer(XID selection);
    void release_selection(XID selection);
    std::function<void()> selection_cleared_;
    XID cut_lock_{};
    XID manager_atom_{}, save_atom_{}, save_manager_{}, save_property_{};
    std::vector<XID> save_targets_;
    Clock::time_point save_deadline_{};
    XID gnome_files_{}, uri_list_{}, szponter_files_{}, kde_cut_{}, png_{};
    bool file_copy(const ClipboardSnapshot &formats) const;
    ClipboardSnapshot text_formats(std::string text) const;
    Snapshot compound_format(const Snapshot &text) const;
    PasteResult decode_text(XID type, std::string bytes) const;
    bool publish(XID selection, XID publisher, ClipboardSnapshot formats,
                 XID source = 0, XID requestor = 0, XID time = 0);
    using Preferences = std::vector<std::pair<XID, std::string>>;
    Preferences text_preferences() const;
    void request_data(XID selection, XID window, Preferences preferences, SelectionCallback callback,
                      const void *recipient, bool text, XID source = 0, SnapshotCallback saving = {}, XID time = 0);
    struct Incoming {
        XID selection;
        Window_X11 window, owner;
        const void *recipient;
        SelectionCallback callback;
        Preferences preferences;
        bool text;
        SnapshotCallback saving;
        unsigned long target, type{0};
        bool incremental{false};
        size_t minimum{0};
        std::string bytes;
        Clock::time_point deadline;
        ClipboardSnapshot staged;
        size_t remaining;
    };
    struct Outgoing {
        XID selection;
        Snapshot bytes;
        unsigned long type;
        size_t offset;
        Clock::time_point deadline;
    };
    using TransferKey = std::pair<Window_X11, unsigned long>;
    std::map<TransferKey, Outgoing> outgoing_;
    std::map<Window_X11, long> added_masks_;
    std::map<Window_X11, Incoming> incoming_;
    Clock::time_point owner_check_{};
    void finish_paste(Window_X11 id, PasteResult result = std::nullopt);
    void retry_text(Window_X11 id);
    void cancel_window_pastes(XID window, bool text_only = false);
    void receive_property(Window_X11 id);
    void stop_send(TransferKey key);
    bool clipboard_event(const union _XEvent &event);
    std::map<Window_X11, X11WindowData*> windows_;
    RawEventFilter raw_event_filter_;
};

} // namespace SzpontUI
