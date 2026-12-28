#pragma once

#include <SzpontUI/Core/Geometry.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <chrono>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <X11/Xlib.h>
#include <X11/extensions/sync.h>
#include "Config.hpp"
#include "WorkspacePreferences.hpp"
#include "WindowPlacementStore.hpp"
#include "Shortcuts.hpp"

namespace SzpontDesktop {

enum class WindowLayer { Lower, Normal, Upper, ActiveFullscreen };
enum class WindowKind { Normal, Dialog, Utility, Passive, Desktop, Dock };
enum WindowAction : unsigned {
    CanMove = 1, CanResize = 2, CanMinimize = 4, CanMaxX = 8, CanMaxY = 16,
    CanFullscreen = 32, CanChangeDesktop = 64, CanClose = 128, CanLayer = 256,
    CanMaximize = CanMaxX | CanMaxY,
    CanTile = 512 // Internal: a tile can accommodate a fixed axis.
};
enum class CloseRequest { Pending, Requested, Unsupported, Forced };
enum class RecoveryAction { Wait, Cancel, Force };

struct CloseWatch {
    uint64_t serial{};
    std::chrono::steady_clock::time_point deadline{};
    uint32_t ping_time{};
    unsigned long clock_request{};
    bool delete_sent{};
};

struct NormalHints {
    SzpontUI::Size minimum{1, 1};
    SzpontUI::Size maximum{65535, 65535};
    SzpontUI::Size base;
    SzpontUI::Size increment{1, 1};
    SzpontUI::Size aspect_base;
    SzpontUI::Size min_aspect, max_aspect;
    int gravity{NorthWestGravity};
    bool positioned{}, user_sized{};

    bool fixed() const { return minimum == maximum; }
};

struct Strut {
    std::array<uint32_t, 12> values{};
    bool partial{};
};

struct ClientWindow {
    Strut strut{};
    Window client{None};
    Window frame{None};
    SzpontUI::Rect geometry; // Frame origin, client dimensions.
    NormalHints hints;
    SzpontUI::Rect saved; // Last floating geometry, independent of fullscreen and visibility.
    SzpontUI::Insets extents, saved_extents;
    bool extents_published{};
    int requested_border{}; // ICCCM border, suppressed while reparented.
    Placement placement{Placement::Floating};
    WindowLayer layer{WindowLayer::Normal};
    bool fullscreen{false};
    bool minimized{false};
    // No single desktop means membership on every desktop, even when iconic.
    std::optional<unsigned> workspace{0};
    bool on_workspace(unsigned index) const { return !workspace || *workspace == index; }
    uint32_t desktop_property() const { return workspace.value_or(UINT32_MAX); }
    uint32_t startup_time{};
    bool background_map{};
    std::vector<unsigned long> pending_unmaps;
    std::string title;
    std::string app_id;
    std::string workspace_key;
    int placement_slot{-1};
    bool placement_edited{};
    Window transient_for_id{None};
    Window window_group{None}, client_leader{None};
    Window group_id{None}; // Resolved identity, never a pointer to a leader.
    bool orphaned{};
    ClientWindow *owner{nullptr};
    WindowKind kind{WindowKind::Normal};
    bool skip_taskbar{}, skip_pager{}, supports_delete{};
    unsigned actions{};
    bool actions_published{};
    bool passive() const {
        return kind == WindowKind::Passive || kind == WindowKind::Desktop || kind == WindowKind::Dock;
    }
    bool application() const {
        return !owner && (kind == WindowKind::Normal || kind == WindowKind::Dialog);
    }
    bool on_taskbar() const { return application() && !skip_taskbar; }
    bool in_switcher() const { return application() && !skip_pager; }
    bool allows(unsigned mask) const { return (actions & mask) == mask; }
    bool modal{false};
    bool attention{false};
    CloseRequest logout_request{CloseRequest::Pending};
    CloseWatch close_watch;
    XSyncCounter sync_counter{None};
    uint64_t sync_serial{};
    bool sync_supported{};
};

class WindowManager {
public:
    WindowManager(Display *display, int screen, Window root);
    ~WindowManager();
    bool initialize();
    void update_layout(SzpontUI::Size size, SzpontUI::Rect workarea, const DesktopConfig &config);
    bool handle_event(const XEvent &event);
    static constexpr unsigned workspace_count = WorkspaceRules::count;
    using Preferences = WorkspacePreferences<workspace_count>;
    const Preferences &workspaces() const { return preferences_; }
    SzpontUI::ProfileSave save_workspaces(const Preferences::Names &names, unsigned startup);
    unsigned workspace() const { return workspace_; }
    void switch_workspace(unsigned index);
    void move_family(ClientWindow &window, std::optional<unsigned> destination);
    bool can_set_workspace_rule(const ClientWindow &window) const;
    std::optional<unsigned> workspace_rule(const ClientWindow &window) const;
    void set_workspace_rule(const ClientWindow &window, bool remember);

    void minimize_window(ClientWindow *window);
    void activate_window(ClientWindow *window, Time time = CurrentTime);
    SzpontUI::X11Startup startup_context(bool interactive);
    void expect_launch(const SzpontUI::X11Startup &startup, int pid, const std::string &app);
    void expire_launches(int exited_pid = 0);
    void close_window(ClientWindow *window, Time timestamp = CurrentTime);
    ClientWindow *expired_close(uint64_t serial = 0);
    void resolve_close(uint64_t serial, RecoveryAction action);
    SzpontUI::Rect workarea() const { return workarea_; }
    void request_logout();
    bool flush_placements();
    PlacementSave placement_status() const;
    bool pause_placements();
    void resume_placements();
    void abandon_placements();
    bool client_changes_pending() const;
    void cancel_logout();
    uint64_t client_revision() const { return client_revision_; }
    bool force_logout(uint64_t reviewed_revision);
    ClientWindow *focused_client() const { return focused_; }
    ClientWindow *family_root(ClientWindow *window) const;
    ClientWindow *attention_target(ClientWindow *root) const;
    void activate_family(ClientWindow *root, Time time = CurrentTime);
    const std::vector<std::unique_ptr<ClientWindow>> &clients() const { return clients_; }

    std::function<void()> on_windows_changed;
    std::function<void()> on_session_exit_requested;
    std::function<void()> on_toggle_app_menu;
    std::function<void(const std::string &)> on_quick_launch;
    std::function<void()> on_pick_documents;
    std::function<bool()> on_close_popup;

private:
    Shortcuts::Reply grab_shortcuts(const Shortcuts::Profile &profile, bool publish, bool best_effort = false);
    uint32_t server_time();
    bool read_value(Window id, Atom property, Atom type, uint32_t &value, bool *missing = nullptr) const;
    Strut read_strut(Window id) const;
    void watch_panel(Window id, const XWindowAttributes &attributes);
    void update_panel(Window id);
    void sync_panels();
    void refresh_workareas(bool layout = false);
    void refit_family(ClientWindow &root, bool layout);
    SzpontUI::Rect area_for(const ClientWindow &window) const;
    void publish_workspace(const ClientWindow &window);
    void publish_workspace_names();
    void assign_workspace(ClientWindow &window, std::optional<unsigned> destination);
    void forget_window(ClientWindow &window, std::optional<unsigned> keep = std::nullopt);
    void sync_visibility(const ClientWindow &window);
    bool attached_to_frame(const ClientWindow &window) const;
    bool can_reveal(const ClientWindow &window) const;
    void release_focus();
    bool user_time(Window client, uint32_t &time) const;
    bool request_activation(ClientWindow &window, long source, uint32_t time, Window requester);
    bool show_utility(ClientWindow &window);
    void map_client(ClientWindow &window);
    ClientWindow *family_target(ClientWindow *root) const;
    struct FocusPolicy { bool direct, take_focus; };
    FocusPolicy focus_policy(Window client) const;
    bool within_client(Window child, Window client) const;
    bool focus_client(ClientWindow *window, uint32_t time, bool raise = true, Window child = None);
    ClientWindow *focus_target(ClientWindow *window, const std::vector<ClientWindow *> *live = nullptr) const;
    void set_showing_desktop(bool show, bool restore_focus = true);
    void publish_showing_desktop();
    void cycle_switcher(bool reverse, Time time);
    void prune_switcher();
    void paint_switcher();
    void finish_switcher(Time commit = CurrentTime);
    void set_attention(ClientWindow &window, bool attention);
    bool send_delete(ClientWindow &window, Time timestamp = CurrentTime, bool *ping = nullptr);
    void watch_close(ClientWindow &window, bool sent, bool ping);
    void cancel_blocked_operations();
    ClientWindow *find(Window id) const;
    ClientWindow *manage(Window id);
    void remove(ClientWindow &window, bool destroyed);
    void paint_frame(ClientWindow &window);
    void read_identity(ClientWindow &window);
    bool bind_placement(ClientWindow &window, bool restore);
    void remember_placement(ClientWindow &window, bool closing = false);
    void read_normal_hints(ClientWindow &window);
    void refresh_properties();
    bool read_stack(bool enforce_layers = false);
    WindowLayer effective_layer(ClientWindow *root) const;
    void set_family_layer(ClientWindow *root, WindowLayer layer);
    void restack(ClientWindow &window, Window sibling, long mode);
    void align_family(ClientWindow &window);
    std::vector<ClientWindow *> family_order(ClientWindow *window) const;
    void refresh_relationships();
    Window watch_leader(Window id) const;
    bool forget_leader(Window id);
    ClientWindow *group_modal(ClientWindow *root, const std::vector<ClientWindow *> *live = nullptr) const;
    ClientWindow *active_target(ClientWindow *window, const std::vector<ClientWindow *> *live = nullptr) const;
    void raise_family(ClientWindow *window);
    void set_minimized(ClientWindow *root, bool minimized);
    void map_frame(ClientWindow &window, bool client_mapped);
    void sync_family(ClientWindow &window);
    std::vector<Atom> read_atoms(Window client, Atom property) const;
    void apply_state(ClientWindow &window, long action, const std::vector<Atom> &states, bool initial);
    bool read_window_relationship(ClientWindow &window, Atom property = None);
    void read_protocols(ClientWindow &window);
    unsigned capabilities(const ClientWindow &window) const;
    void refresh_actions(ClientWindow &window);
    void request_placement(ClientWindow &window, Placement placement);
    void publish_state(const ClientWindow &window);
    void place(ClientWindow &window, Placement placement, bool fullscreen = false);
    SzpontUI::Rect placement_geometry(const ClientWindow &window, SzpontUI::Rect geometry) const;
    SzpontUI::Rect constrain(const ClientWindow &window, SzpontUI::Rect geometry,
                             SzpontUI::Point edges = {}) const;
    void configure(ClientWindow &window, SzpontUI::Rect geometry, bool follow = true);
    SzpontUI::Insets frame_extents(const ClientWindow &window) const;
    void publish_extents(Window client, SzpontUI::Insets extents);
    void reposition_transients(ClientWindow &owner, SzpontUI::Point delta);
    SzpontUI::Rect restored_geometry(const ClientWindow &window) const;
    void configure_requested(ClientWindow &window, unsigned mask, SzpontUI::Rect request, int gravity);
    void notify_geometry(const ClientWindow &window);
    void read_sync_counter(ClientWindow &window);
    void release_sync();
    void resume_resize(bool failed);
    void resize_drag(SzpontUI::Rect target, bool final = false);
    void request_sync(ClientWindow &window, bool final);
    void move(ClientWindow &window, SzpontUI::Point origin);
    void focus_previous();
    void start_drag(ClientWindow &window, const XButtonEvent &event, bool resize);
    void begin_drag(ClientWindow &window, SzpontUI::Point start, SzpontUI::Point edges,
                    unsigned button, bool keyboard);
    void detach_for_drag();
    void update_drag(SzpontUI::Point delta);
    void drag_key(KeySym key, unsigned state);
    void finish_drag(bool cancel);
    void moveresize_window(ClientWindow &window, const long *data);
    int title_height(const ClientWindow &window) const;
    int border_thickness(const ClientWindow &window) const;

    Display *display_;
    int screen_;
    Window root_;
    Window check_window_{None};
    GC gc_{nullptr};
    SzpontUI::Size size_;
    SzpontUI::Rect base_workarea_, workarea_;
    std::array<SzpontUI::Rect, workspace_count> areas_;
    struct Panel {
        Strut strut{};
        uint32_t desktop{UINT32_MAX};
        bool unmanaged{}, hidden{};
        std::vector<unsigned long> pending_unmaps;
    };
    std::unordered_map<Window, Panel> panels_;
    DesktopConfig config_;
    std::unique_ptr<WindowPlacementStore> placements_;
    bool placement_review_{};
    uint64_t placement_timer_{};
    std::vector<std::unique_ptr<ClientWindow>> clients_;
    std::vector<ClientWindow *> stacking_; // Root children, bottom to top, including iconic frames.
    unsigned workspace_{};
    Preferences preferences_;
    std::vector<ClientWindow *> recent_[workspace_count];
    struct DesktopView {
        // Like stacking_, these references are pruned before freeing a client.
        struct Member { ClientWindow *window; Window owner_frame; };
        bool showing{};
        ClientWindow *focus{};
        Window input_focus{None}; // A toolkit may focus a child of the managed client.
        std::vector<Member> clients; // Visible family members in bottom-to-top order.
    } desktop_;
    struct Switcher {
        Window overlay{None};
        std::vector<Window> roots;
        size_t selected{};
        bool reverse{};
    } switcher_;
    ClientWindow *focused_{nullptr};
    uint32_t last_action_{};
    using Deadline = std::chrono::steady_clock::time_point;
    struct Launch {
        std::string id, wm_class, app;
        int pid{};
        unsigned workspace{};
        uint32_t time{};
        bool child{}, interactive{}, explicit_workspace{};
        Deadline deadline;
    };
    struct Fragment { std::string bytes; Deadline deadline; };
    std::vector<Launch> launches_;
    std::unordered_map<Window, Fragment> fragments_;
    void register_launch(Launch launch);
    void complete_launch(const Launch &launch);
    std::vector<Launch>::iterator match_launch(ClientWindow &window);
    void startup_message(const XClientMessageEvent &message);
    struct Drag {
        ClientWindow *window{};
        SzpontUI::Rect before, saved, origin;
        SzpontUI::Insets saved_extents;
        Placement placement{};
        SzpontUI::Point start, edges, key_delta;
        unsigned button{};
        bool keyboard{};
        Time time{};
        XSyncAlarm alarm{};
        uint64_t timer{};
        std::optional<SzpontUI::Rect> pending{};
    } drag_;
    bool negotiating_{false};
    uint64_t client_revision_{};
    uint64_t close_serial_{};
    uint32_t last_ping_time_{};
    bool shape_{false};
    bool sync_{false};
    int sync_event_base_{0};
    int xkb_event_{-1};
    using Grab = std::pair<unsigned, unsigned>; // keycode and exact core modifiers
    std::map<Grab, size_t> grabs_;
    Shortcuts::Profile shortcuts_;
    unsigned switch_mask_{Mod1Mask};
    unsigned lock_mask_{LockMask};
    bool super_pressed_{false};
    bool super_alone_{false};
    Time desktop_key_release_{};
    Time layer_key_release_{};
    std::array<bool, 4> direction_held_{}; // XK_Left through XK_Down during a Super grab.
    Time direction_key_release_[4]{};
    Time workspace_key_release_[workspace_count]{};
    mutable std::unordered_map<std::string, Atom> atom_cache_;
    Atom atom(const char *name) const;
};

} // namespace SzpontDesktop
