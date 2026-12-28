#include <SzpontUI/Platform/X11Backend.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Widgets/Window.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <SzpontSession/active_profile.h>
#include <hb.h>
#include <clocale>
#include <set>
#include <tuple>
#include <new>
#include <X11/keysym.h>
#include <X11/Xlib.h>
#include <X11/XKBlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/Xfixes.h>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <cstring>
#include <algorithm>
#include <string_view>
#include <vector>
#include <map>

// Exported by the bundled libX11; shares XIM's legacy Latin-2 and UCS tables.
extern "C" unsigned int KeySymToUcs4(KeySym);

namespace SzpontUI {

static std::string startup_field(const std::string &value) {
    std::string result;
    for (char c : value) {
        if (c == ' ' || c == '\\' || c == '"') result += '\\';
        result += c;
    }
    return result;
}

static void send_startup(Display *display, XID sender, const std::string &message) {
    XEvent event{};
    auto &m = event.xclient;
    m.type = ClientMessage;
    m.window = sender;
    m.format = 8;
    m.message_type = XInternAtom(display, "_NET_STARTUP_INFO_BEGIN", False);
    Atom more = XInternAtom(display, "_NET_STARTUP_INFO", False);
    for (size_t pos = 0; pos <= message.size(); pos += sizeof(m.data.b)) {
        memset(m.data.b, 0, sizeof(m.data.b));
        memcpy(m.data.b, message.data() + pos, std::min(sizeof(m.data.b), message.size() - pos));
        XSendEvent(display, DefaultRootWindow(display), False, PropertyChangeMask, &event);
        m.message_type = more;
    }
}

void X11Startup::announce(int pid, const std::string &program) {
    // Non-shell launchers (including xdg-open) have no WM clock or sender.
    Display *d = display ? display : XOpenDisplay(nullptr);
    if (!d) return;
    auto root = DefaultRootWindow(d);
    XID source = sender;
    if (!source) {
        source = XCreateSimpleWindow(d, root, 0, 0, 1, 1, 0, 0, 0);
        XSelectInput(d, source, PropertyChangeMask);
        XChangeProperty(d, source, XA_INTEGER, XA_INTEGER, 8, PropModeReplace, nullptr, 0);
        XEvent stamp{};
        XWindowEvent(d, source, PropertyChangeMask, &stamp);
        time = stamp.xproperty.time;
        Atom actual;
        int format;
        unsigned long count, rest;
        unsigned char *data = nullptr;
        if (XGetWindowProperty(d, root, XInternAtom(d, "_NET_CURRENT_DESKTOP", False), 0, 1, False,
                               XA_CARDINAL, &actual, &format, &count, &rest, &data) == Success &&
            actual == XA_CARDINAL && format == 32 && count == 1 && !rest && data)
            desktop = *reinterpret_cast<unsigned long *>(data);
        if (data) XFree(data);
    }
    id = "szpont/" + std::to_string(getpid()) + "-" + std::to_string(pid) + "-" +
         std::to_string(desktop) + "_TIME" + std::to_string(time);
    auto name = program.substr(program.find_last_of('/') + 1, 256);
    if (wm_class.empty()) wm_class = name;
    send_startup(d, source, "new: ID=" + id + " NAME=" + startup_field(name) +
                 " SCREEN=" + std::to_string(DefaultScreen(d)) + " PID=" + std::to_string(pid) +
                 " DESKTOP=" + std::to_string(desktop) + " TIMESTAMP=" + std::to_string(time) +
                 " WMCLASS=" + startup_field(wm_class.substr(0, 256)));
    if (!sender) XDestroyWindow(d, source);
    XSync(d, False); // Queue new: before the child can issue MapWindow.
    if (!display) XCloseDisplay(d);
}

void X11Startup::complete() const {
    if (id.empty()) return;
    Display *d = display ? display : XOpenDisplay(nullptr);
    if (!d) return;
    auto source = sender ? sender : XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
    send_startup(d, source, "remove: ID=" + startup_field(id));
    if (!sender) XDestroyWindow(d, source);
    if (!display) XCloseDisplay(d);
    else XFlush(d);
}

// Xlib's error handler is process-wide. Chain unrelated errors (including
// other displays) and only record failures here: never call Xlib recursively.
struct ShmRequest {
    ShmRequest() = default;
    ShmRequest(const ShmRequest &) = delete;
    ShmRequest &operator=(const ShmRequest &) = delete;
    ~ShmRequest() { finish(); }

    Display *display{};
    int opcode{};
    unsigned long serial{};
    bool failed{};
    ShmRequest *next{};
    static inline ShmRequest *pending{};
    static inline XErrorHandler previous{};

    static int error(Display *dpy, XErrorEvent *event) {
        for (auto *r = pending; r; r = r->next) {
            if (r->display == dpy && r->opcode == event->request_code && r->serial == event->serial) {
                r->failed = true;
                return 0;
            }
        }
        return previous(dpy, event);
    }

    void begin(Display *dpy, int major) {
        if (!pending) previous = XSetErrorHandler(error);
        display = dpy;
        opcode = major;
        serial = NextRequest(dpy);
        failed = false;
        next = pending;
        pending = this;
    }

    void finish() {
        if (!display) return;
        auto **link = &pending;
        while (*link != this) link = &(*link)->next;
        *link = next;
        display = nullptr;
        if (!pending) {
            auto current = XSetErrorHandler(previous);
            if (current != error) XSetErrorHandler(current);
        }
    }
};

struct X11WindowData::Presentation {
    using Clock = std::chrono::steady_clock;
    static constexpr auto timeout = std::chrono::milliseconds(500);
    Display *display;
    int opcode;
    Size size;
    Rect deferred{};
    struct Buffer {
        XImage *image{};
        XShmSegmentInfo info{};
        bool attached{};
        bool remove_id{};
        ShmRequest request;
        Clock::time_point deadline{};
    } buffers[2]{};

    bool attach(int screen) {
        for (auto &b : buffers) {
            b.image = XShmCreateImage(display, DefaultVisual(display, screen), DefaultDepth(display, screen),
                                      ZPixmap, nullptr, &b.info, size.width, size.height);
            if (!b.image || b.image->bits_per_pixel != 32 || b.image->byte_order != LSBFirst ||
                b.image->bytes_per_line < size.width * 4)
                return false;
            size_t bytes = size_t(b.image->bytes_per_line) * size.height;
            b.info.shmid = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
            if (b.info.shmid < 0) return false;
            b.remove_id = true;
            auto *addr = static_cast<char *>(shmat(b.info.shmid, nullptr, 0));
            if (addr == reinterpret_cast<char *>(-1)) return false;
            b.image->data = b.info.shmaddr = addr;
            b.info.readOnly = True;
            b.request.begin(display, opcode);
            bool sent = XShmAttach(display, &b.info);
            XSync(display, False);
            b.request.finish();
            b.attached = sent && !b.request.failed;
            if (!b.attached || shmctl(b.info.shmid, IPC_RMID, nullptr) < 0) return false;
            b.remove_id = false;
        }
        return true;
    }

    ~Presentation() {
        // Detaches are ordered after all puts. Keep their error traps and
        // mappings alive through the fence, even if a completion was lost.
        ShmRequest detach[2];
        int count = 0;
        for (auto &b : buffers) {
            if (!b.attached) continue;
            detach[count++].begin(display, opcode);
            XShmDetach(display, &b.info);
        }
        if (count) XSync(display, False);
        for (auto &b : buffers) {
            if (b.image) {
                b.image->data = nullptr;
                XDestroyImage(b.image);
            }
            if (b.info.shmaddr) shmdt(b.info.shmaddr);
            if (b.remove_id) shmctl(b.info.shmid, IPC_RMID, nullptr);
        }
    }

    bool expired(Clock::time_point now) const {
        for (auto &b : buffers)
            if (b.request.display && (b.request.failed || now >= b.deadline)) return true;
        return false;
    }
};

X11Backend &X11Backend::instance() {
    static X11Backend instance;
    return instance;
}

X11Backend::X11Backend() {
    initialize();
}

X11Backend::~X11Backend() {
    shutdown();
}

bool X11Backend::initialize() {
    if (dpy_) return true;

    dpy_ = XOpenDisplay(nullptr);
    if (!dpy_) {
        fprintf(stderr, "[SzpontUI] Failed to open X11 Display!\n");
        return false;
    }

    screen_ = DefaultScreen(dpy_);
    root_ = RootWindow(dpy_, screen_);
    user_time_atom_ = XInternAtom(dpy_, "_NET_WM_USER_TIME", False);
    if (auto id = getenv("DESKTOP_STARTUP_ID")) {
        if (strlen(id) <= 1024) startup_id_ = id;
        unsetenv("DESKTOP_STARTUP_ID");
    }
    display_atom_ = XInternAtom(dpy_, display_atom, False);
    int rr_error, rr_major, rr_minor;
    if (XRRQueryExtension(dpy_, &randr_event_, &rr_error) &&
        XRRQueryVersion(dpy_, &rr_major, &rr_minor) && (rr_major > 1 || (rr_major == 1 && rr_minor >= 2))) {
        XRRSelectInput(dpy_, root_, RRScreenChangeNotifyMask | RRCrtcChangeNotifyMask |
                       RROutputChangeNotifyMask | RROutputPropertyNotifyMask);
    } else randr_event_ = -1;

    static const char *atom_names[] = {
        "WM_DELETE_WINDOW",
        "CLIPBOARD",
        "UTF8_STRING",
        "TARGETS",
        "_SZPONT_CLIPBOARD",
        "INCR", "MULTIPLE", "TIMESTAMP", "_SZPONT_SERVER_TIME",
        "_NET_WM_NAME",
        "_NET_WORKAREA",
        "_NET_WM_WINDOW_TYPE",
        "_NET_WM_WINDOW_TYPE_DIALOG",
        "text/plain;charset=utf-8", "text/plain", "TEXT",
        "WM_PROTOCOLS", "_NET_WM_PING",
        "x-special/gnome-copied-files", "text/uri-list", "application/x-szponter-file-v1",
        "application/x-kde-cutselection",
        "XdndAware", "XdndEnter", "XdndPosition", "XdndStatus", "XdndLeave", "XdndDrop",
        "XdndFinished", "XdndSelection", "XdndTypeList", "XdndActionCopy", png_format, "COMPOUND_TEXT"
    };
    constexpr int atom_count = sizeof(atom_names) / sizeof(atom_names[0]);
    Atom atoms[atom_count] = {};
    XInternAtoms(dpy_, const_cast<char **>(atom_names), atom_count, False, atoms);
    wm_delete_window_ = atoms[0];
    clipboard_ = atoms[1];
    manager_atom_ = XInternAtom(dpy_, "CLIPBOARD_MANAGER", False);
    save_atom_ = XInternAtom(dpy_, "SAVE_TARGETS", False);
    save_property_ = XInternAtom(dpy_, save_property, False);
    cut_lock_ = XInternAtom(dpy_, "_SZPONT_CLIPBOARD_CUT_LOCK", False);
    utf8_ = atoms[2];
    targets_ = atoms[3];
    clipboard_data_ = atoms[4];
    incr_ = atoms[5];
    multiple_ = atoms[6];
    timestamp_ = atoms[7];
    timestamp_property_ = atoms[8];
    atom_pair_ = XInternAtom(dpy_, "ATOM_PAIR", False);
    net_wm_name_ = atoms[9];
    net_workarea_ = atoms[10];
    net_wm_window_type_ = atoms[11];
    net_wm_window_type_dialog_ = atoms[12];
    mime_utf8_ = atoms[13];
    plain_ = atoms[14];
    text_atom_ = atoms[15];
    wm_protocols_ = atoms[16];
    net_wm_ping_ = atoms[17];
    gnome_files_ = atoms[18];
    uri_list_ = atoms[19];
    szponter_files_ = atoms[20];
    kde_cut_ = atoms[21];
    png_ = atoms[32];
    compound_text_ = atoms[33];
    xdnd_ = {atoms[22], atoms[23], atoms[24], atoms[25], atoms[26], atoms[27],
             atoms[28], atoms[29], atoms[30], atoms[31]};

    static const unsigned char cursor_bits[] = {
        0x01, 0x00, 0x03, 0x00, 0x07, 0x00, 0x0f, 0x00,
        0x1f, 0x00, 0x3f, 0x00, 0x7f, 0x00, 0xff, 0x00,
        0x7f, 0x00, 0x1f, 0x00, 0x3b, 0x00, 0x71, 0x00,
        0xe0, 0x00, 0xc0, 0x01, 0x80, 0x01, 0x00, 0x00
    };
    static const unsigned char cursor_mask[] = {
        0x03, 0x00, 0x07, 0x00, 0x0f, 0x00, 0x1f, 0x00,
        0x3f, 0x00, 0x7f, 0x00, 0xff, 0x00, 0xff, 0x01,
        0xff, 0x01, 0xff, 0x00, 0x7f, 0x00, 0xfb, 0x00,
        0xf1, 0x01, 0xe0, 0x03, 0xc0, 0x03, 0x80, 0x01
    };
    Pixmap c_src = XCreateBitmapFromData(dpy_, root_, reinterpret_cast<const char *>(cursor_bits), 16, 16);
    Pixmap c_msk = XCreateBitmapFromData(dpy_, root_, reinterpret_cast<const char *>(cursor_mask), 16, 16);
    if (c_src && c_msk) {
        XColor fg{}, bg{};
        fg.red = 0xffff; fg.green = 0xffff; fg.blue = 0xffff; fg.flags = DoRed | DoGreen | DoBlue;
        bg.red = 0x0000; bg.green = 0x0000; bg.blue = 0x0000; bg.flags = DoRed | DoGreen | DoBlue;
        default_cursor_ = XCreatePixmapCursor(dpy_, c_src, c_msk, &fg, &bg, 0, 0);
    }
    if (c_src) XFreePixmap(dpy_, c_src);
    if (c_msk) XFreePixmap(dpy_, c_msk);

    setlocale(LC_CTYPE, "");
    int opcode, error, major = XkbMajorVersion, minor = XkbMinorVersion;
    constexpr unsigned maps = XkbMapNotifyMask | XkbNewKeyboardNotifyMask;
    if (!XkbQueryExtension(dpy_, &opcode, &xkb_event_, &error, &major, &minor) ||
        !XkbSelectEvents(dpy_, XkbUseCoreKbd, maps, maps)) xkb_event_ = -1;
    XSetLocaleModifiers("");
    input_method_ = XOpenIM(dpy_, nullptr, nullptr, nullptr);

    int shm_base;
    has_shm_ = XShmQueryExtension(dpy_) && XQueryExtension(dpy_, "MIT-SHM", &shm_opcode_, &shm_base, &error);
    shm_event_ = has_shm_ ? shm_base + ShmCompletion : -1;
    if (has_shm_) {
        printf("[SzpontUI] MIT-SHM extension available.\n");
    } else {
        printf("[SzpontUI] MIT-SHM extension not available: falling back to standard XPutImage.\n");
    }

    return true;
}

void X11Backend::shutdown() {
    if (!dpy_) return;

    release_selection(clipboard_);
    release_selection(XA_PRIMARY);
    while (!windows_.empty()) destroy_window(windows_.begin()->second);
    if (default_cursor_) {
        XFreeCursor(dpy_, static_cast<Cursor>(default_cursor_));
        default_cursor_ = 0;
    }
    if (input_method_) XCloseIM(static_cast<XIM>(input_method_));
    input_method_ = nullptr;
    XCloseDisplay(dpy_);
    dpy_ = nullptr;
    activation_atom_ = 0;
    activation_event_ = -1;
}

bool X11Backend::read_active_profile(SzpontSession::ActiveProfile &profile) {
    if (!dpy_) return false;
    if (!activation_atom_) {
        // Subscribe before sampling so an activation during startup isn't lost.
        XWindowAttributes attrs{};
        if (!XGetWindowAttributes(dpy_, root_, &attrs)) return false;
        activation_atom_ = XInternAtom(dpy_, SzpontSession::activation_atom, False);
        if (!activation_atom_) return false;
        XSelectInput(dpy_, root_, attrs.your_event_mask | PropertyChangeMask);
        int base, error;
        if (XFixesQueryExtension(dpy_, &base, &error)) {
            activation_event_ = base + XFixesSelectionNotify;
            XFixesSelectSelectionInput(dpy_, root_, activation_atom_, XFixesSetSelectionOwnerNotifyMask |
                                       XFixesSelectionWindowDestroyNotifyMask | XFixesSelectionClientCloseNotifyMask);
        }
    }
    Atom type{};
    int format{};
    unsigned long count{}, tail{};
    unsigned char *data{};
    bool ok = XGetWindowProperty(dpy_, root_, activation_atom_, 0, (sizeof(profile) + 3) / 4,
                                 False, activation_atom_, &type, &format, &count, &tail, &data) == Success &&
              type == activation_atom_ && format == 8 && count == sizeof(profile) && !tail && data;
    if (ok) memcpy(&profile, data, sizeof(profile));
    if (data) XFree(data);
    return ok && profile.valid() && profile.owner == XGetSelectionOwner(dpy_, activation_atom_);
}

int X11Backend::connection_fd() const {
    if (!dpy_) return -1;
    return ConnectionNumber(dpy_);
}

void *X11Backend::create_window(Window *win, Size size, const std::string &title) {
    if (!dpy_ && !initialize()) return nullptr;

    int depth = DefaultDepth(dpy_, screen_);
    Visual *visual = DefaultVisual(dpy_, screen_);

    XSetWindowAttributes swa;
    swa.background_pixel = current_theme().background().to_argb() & 0xFFFFFF;
    swa.event_mask = ExposureMask | KeyPressMask | KeyReleaseMask |
                     ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                     StructureNotifyMask | FocusChangeMask | PropertyChangeMask;
    swa.cursor = static_cast<Cursor>(default_cursor_);
    unsigned long attr_mask = CWBackPixel | CWEventMask | (default_cursor_ ? CWCursor : 0);

    Window_X11 x_win = XCreateWindow(
        dpy_, root_,
        100, 100,
        size.width, size.height,
        0, depth, InputOutput, visual,
        attr_mask, &swa
    );

    if (!x_win) {
        fprintf(stderr, "[SzpontUI] XCreateWindow failed\n");
        return nullptr;
    }

    XStoreName(dpy_, x_win, title.c_str());
    unsigned long pid = getpid();
    XChangeProperty(dpy_, x_win, XInternAtom(dpy_, "_NET_WM_PID", False), XA_CARDINAL, 32,
                    PropModeReplace, reinterpret_cast<unsigned char *>(&pid), 1);
    char host[256]{};
    if (!gethostname(host, sizeof(host) - 1))
        XChangeProperty(dpy_, x_win, XA_WM_CLIENT_MACHINE, XA_STRING, 8, PropModeReplace,
                        reinterpret_cast<unsigned char *>(host), strlen(host));
    XChangeProperty(dpy_, x_win, static_cast<Atom>(net_wm_name_), static_cast<Atom>(utf8_), 8,
                    PropModeReplace, reinterpret_cast<const unsigned char*>(title.data()), title.size());

    Atom protocols[] = { wm_delete_window_, net_wm_ping_ };
    XSetWMProtocols(dpy_, x_win, protocols, 2);

    GC gc = XCreateGC(dpy_, x_win, 0, nullptr);

    auto data = new X11WindowData();
    data->ui_window = win;
    data->x_win = x_win;
    data->gc = gc;
    data->size = size;

    if (input_method_) {
        data->input_context = XCreateIC(static_cast<XIM>(input_method_),
                                        XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                                        XNClientWindow, x_win, XNFocusWindow, x_win, nullptr);
        long filter = 0;
        if (data->input_context && !XGetICValues(static_cast<XIC>(data->input_context),
                                                  XNFilterEvents, &filter, nullptr))
            XSelectInput(dpy_, x_win, swa.event_mask | filter);
    }
    windows_[x_win] = data;
    return data;
}

static void reset_input_context(X11WindowData &data) {
    if (auto ic = static_cast<XIC>(data.input_context)) {
        if (auto pending = Xutf8ResetIC(ic)) XFree(pending);
    }
}

static void reset_composition(X11WindowData &data) {
    data.compose = {};
    data.local_keys.reset();
    reset_input_context(data);
}

void X11Backend::destroy_window(void *handle) {
    auto data = static_cast<X11WindowData*>(handle);
    if (!data || !dpy_) return;
    cancel_dnd(data->x_win);
    reset_composition(*data);
    if (data->input_context) XDestroyIC(static_cast<XIC>(data->input_context));
    data->input_context = nullptr;
    cancel_window_pastes(data->x_win);
    if (primary_offer_.publisher == data->x_win) release_selection(XA_PRIMARY);
    if (clipboard_offer_.publisher == data->x_win) {
        save_clipboard();
        if (saving_clipboard()) {
            clipboard_offer_.publisher = None;
            selection_cleared_ = {}; // The callback belongs to the closing UI window.
        }
        else release_selection(clipboard_);
    }
    std::vector<TransferKey> sends;
    for (const auto &[key, transfer] : outgoing_) {
        (void)transfer;
        if (key.first == data->x_win) sends.push_back(key);
    }
    for (const auto &key : sends) stop_send(key);


    data->presentation.reset();
    windows_.erase(data->x_win);
    if (data->gc) XFreeGC(dpy_, data->gc);
    XDestroyWindow(dpy_, data->x_win);
    delete data;
}

void X11Backend::set_title(void *handle, const std::string &title) {
    auto data = static_cast<X11WindowData*>(handle);
    if (!data || !dpy_) return;
    XStoreName(dpy_, data->x_win, title.c_str());
    XChangeProperty(dpy_, data->x_win, static_cast<Atom>(net_wm_name_), static_cast<Atom>(utf8_), 8,
                    PropModeReplace, reinterpret_cast<const unsigned char*>(title.data()), title.size());
}

void X11Backend::resize_window(void *handle, Size size) {
    auto data = static_cast<X11WindowData*>(handle);
    if (!data || !dpy_) return;

    data->presentation.reset();
    data->resize_pending = true;
    data->size = size;
    XResizeWindow(dpy_, data->x_win, size.width, size.height);
}

void X11Backend::set_position(void *handle, Point pos) {
    auto data = static_cast<X11WindowData*>(handle);
    if (!data || !dpy_) return;
    XMoveWindow(dpy_, data->x_win, pos.x, pos.y);
    XFlush(dpy_);
}

void X11Backend::set_override_redirect(void *handle, bool val) {
    auto data = static_cast<X11WindowData*>(handle);
    if (!data || !dpy_) return;
    XSetWindowAttributes swa;
    swa.override_redirect = val ? True : False;
    XChangeWindowAttributes(dpy_, data->x_win, CWOverrideRedirect, &swa);
    XFlush(dpy_);
}

void X11Backend::request_mode(void *handle, unsigned serial, const DisplayMode &mode) {
    if (!handle || !dpy_) return;
    XEvent event{};
    auto &msg = event.xclient;
    msg.type = ClientMessage;
    msg.window = root_;
    msg.message_type = display_atom_;
    msg.format = 32;
    msg.data.l[0] = static_cast<X11WindowData *>(handle)->x_win;
    msg.data.l[1] = serial;
    msg.data.l[2] = mode.output;
    msg.data.l[3] = mode.mode;
    msg.data.l[4] = mode.config_time;
    XSendEvent(dpy_, root_, False, SubstructureRedirectMask, &event);
    XFlush(dpy_);
}

void X11Backend::decide_mode(void *handle, unsigned serial, bool keep) {
    DisplayMode decision{}; // A zero output denotes a decision about an existing trial.
    decision.mode = keep;
    request_mode(handle, serial, decision);
}

Size X11Backend::screen_size() const {
    if (!dpy_) return Size{1024, 768};
    return Size{DisplayWidth(dpy_, screen_), DisplayHeight(dpy_, screen_)};
}

int X11Backend::screen_depth() const {
    if (!dpy_) return 24;
    return DefaultDepth(dpy_, screen_);
}

std::string X11Backend::server_vendor() const {
    if (!dpy_) return {};
    const char *vendor = ServerVendor(dpy_);
    return vendor ? std::string(vendor) : std::string{};
}

std::string X11Backend::keyboard_layout() const {
    if (!dpy_ || xkb_event_ < 0) return {};
    auto map = XkbGetMap(dpy_, XkbAllClientInfoMask, XkbUseCoreKbd);
    if (!map) return {};
    // Check the server's actual third level on AC01 (base/pc105), not a
    // potentially stale _XKB_RULES_NAMES property or Xlib translation cache.
    unsigned consumed = 0;
    KeySym symbol = NoSymbol;
    XkbTranslateKeyCode(map, 38, Mod5Mask, &consumed, &symbol);
    XkbFreeKeyboard(map, XkbAllComponentsMask, True);
    return symbol == XK_aogonek ? "pl" : symbol == XK_a ? "us" : "";
}

bool X11Backend::set_keyboard_layout(const std::string &layout) {
    if (!dpy_ || xkb_event_ < 0 || (layout != "us" && layout != "pl")) return false;
    // Xorg compiles these xkeyboard-config components with its own xkbcomp
    // and replaces the core and attached keyboards together on success.
    char codes[] = "xfree86+aliases(qwerty)", complete[] = "complete", geometry[] = "pc(pc105)";
    char polish[] = "pc+pl", american[] = "pc+us";
    XkbComponentNamesRec names{};
    names.keycodes = codes;
    names.types = names.compat = complete;
    names.symbols = layout == "pl" ? polish : american;
    names.geometry = geometry;
    constexpr unsigned required = XkbGBN_AllComponentsMask & ~XkbGBN_GeometryMask;
    XSync(dpy_, False);
    static bool failed;
    failed = false;
    auto previous = XSetErrorHandler([](Display *, XErrorEvent *) { failed = true; return 0; });
    auto map = XkbGetKeyboardByName(dpy_, XkbUseCoreKbd, &names, XkbGBN_AllComponentsMask, required, True);
    bool applied = map && keyboard_layout() == layout;
    if (map) XkbFreeKeyboard(map, XkbAllComponentsMask, True);
    XSync(dpy_, False);
    XSetErrorHandler(previous);
    return applied && !failed;
}

void X11Backend::notify_session_settings() {
    XEvent event{};
    event.xclient.type = ClientMessage;
    event.xclient.window = root_;
    event.xclient.message_type = XInternAtom(dpy_, session_settings_atom, False);
    event.xclient.format = 32;
    XSendEvent(dpy_, root_, False, SubstructureRedirectMask, &event);
    XFlush(dpy_);
}

void X11Backend::set_window_size_hints(void *handle, Size base, Size inc, Size min_sz) {
    auto *data = static_cast<X11WindowData *>(handle);
    if (!dpy_ || !data) return;
    XSizeHints *hints = XAllocSizeHints();
    if (!hints) return;
    hints->flags = PMinSize | PResizeInc | PBaseSize;
    hints->base_width = std::max(0, base.width);
    hints->base_height = std::max(0, base.height);
    hints->width_inc = std::max(1, inc.width);
    hints->height_inc = std::max(1, inc.height);
    hints->min_width = std::max(1, min_sz.width);
    hints->min_height = std::max(1, min_sz.height);
    XSetWMNormalHints(dpy_, data->x_win, hints);
    XFree(hints);
    XFlush(dpy_);
}

void X11Backend::show_window(void *handle) {
    auto data = static_cast<X11WindowData*>(handle);
    if (!data || !dpy_) return;
    if (!startup_id_.empty()) {
        XWindowAttributes attrs{};
        Window_X11 owner{};
        Atom actual;
        int format;
        unsigned long count, rest;
        unsigned char *types = nullptr;
        if (XGetWindowAttributes(dpy_, data->x_win, &attrs) && !attrs.override_redirect &&
            !XGetTransientForHint(dpy_, data->x_win, &owner) &&
            XGetWindowProperty(dpy_, data->x_win, XInternAtom(dpy_, "_NET_WM_WINDOW_TYPE", False),
                               0, 1, False, XA_ATOM, &actual, &format, &count, &rest, &types) == Success &&
            (actual == None || (format == 32 && count && types &&
             *reinterpret_cast<Atom *>(types) == XInternAtom(dpy_, "_NET_WM_WINDOW_TYPE_NORMAL", False)))) {
            XChangeProperty(dpy_, data->x_win, XInternAtom(dpy_, "_NET_STARTUP_ID", False), utf8_, 8,
                            PropModeReplace, reinterpret_cast<const unsigned char *>(startup_id_.data()), startup_id_.size());
            startup_id_.clear();
        }
        if (types) XFree(types);
    }
    XMapWindow(dpy_, data->x_win);
    XFlush(dpy_);
}

void X11Backend::hide_window(void *handle) {
    auto data = static_cast<X11WindowData*>(handle);
    if (!data || !dpy_) return;
    cancel_dnd(data->x_win);
    if (primary_offer_.publisher == data->x_win) release_selection(XA_PRIMARY);
    XUnmapWindow(dpy_, data->x_win);
    data->presentation.reset();
    XFlush(dpy_);
    cancel_window_pastes(data->x_win);
}

void X11Backend::cancel_window_pastes(XID window, bool text_only) {
    std::vector<Window_X11> pending;
    for (const auto &[id, paste] : incoming_)
        if (paste.window == window && (!text_only || (paste.text && !paste.saving))) pending.push_back(id);
    for (auto id : pending) finish_paste(id);
}

void X11Backend::present(void *handle, const BitmapSurface &surface, const Rect &dirty_rect) {
    auto data = static_cast<X11WindowData*>(handle);
    if (!data || !dpy_ || dirty_rect.is_empty()) return;

    Rect dirty = dirty_rect.intersected(surface.rect());
    if (dirty.is_empty() || !surface.pixels()) return;
    auto &pool = data->presentation;
    if (pool && pool->size != surface.size()) {
        pool.reset();
        data->resize_pending = true;
    }
    if (data->resize_pending) {
        // Avoid allocating two new segments for every step of a resize drag.
        data->resize_pending = false;
        dirty = surface.rect();
    } else if (has_shm_ && !data->shm_disabled && data->ui_window && !pool) {
        pool.reset(new (std::nothrow) X11WindowData::Presentation{dpy_, shm_opcode_, surface.size()});
        if (!pool || !pool->attach(screen_)) {
            pool.reset();
            data->shm_disabled = true;
        }
    }

    if (pool) {
        dirty = dirty.united(pool->deferred);
        if (!pool->expired(Clock::now())) {
            auto *slot = std::find_if(std::begin(pool->buffers), std::end(pool->buffers),
                                     [](const auto &b) { return !b.request.display; });
            if (slot == std::end(pool->buffers)) {
                pool->deferred = dirty;
                return;
            }
            pool->deferred = {};
            auto *image = slot->image;
            for (int y = dirty.y; y < dirty.bottom(); ++y) {
                auto *row = image->data + size_t(y) * image->bytes_per_line;
                memcpy(row + dirty.x * 4, surface.scanline(y) + dirty.x, size_t(dirty.width) * 4);
            }
            XFlushGC(dpy_, data->gc);
            slot->deadline = Clock::now() + X11WindowData::Presentation::timeout;
            slot->request.begin(dpy_, shm_opcode_);
            if (XShmPutImage(dpy_, data->x_win, data->gc, image, dirty.x, dirty.y, dirty.x, dirty.y,
                             dirty.width, dirty.height, True)) {
                XFlush(dpy_);
                if (!slot->request.failed) return;
            }
        }
        pool.reset();
        data->shm_disabled = true;
        dirty = surface.rect();
    }

    // Borrow the backbuffer only for XPutImage. No heap image or pixel copy
    // is required here, even if the SHM pool allocation just failed.
    XImage image{};
    image.format = ZPixmap;
    image.width = surface.width();
    image.height = surface.height();
    image.data = reinterpret_cast<char *>(const_cast<uint32_t *>(surface.pixels()));
    image.depth = DefaultDepth(dpy_, screen_);
    image.byte_order = LSBFirst;
    image.bitmap_bit_order = BitmapBitOrder(dpy_);
    image.bitmap_unit = BitmapUnit(dpy_);
    image.bits_per_pixel = image.bitmap_pad = 32;
    image.bytes_per_line = surface.stride();
    if (!XInitImage(&image)) return;
    XPutImage(dpy_, data->x_win, data->gc, &image, dirty.x, dirty.y, dirty.x, dirty.y,
              dirty.width, dirty.height);
    XFlush(dpy_);
}

void X11Backend::set_app_id(void *handle, const std::string &id) {
    auto *data = static_cast<X11WindowData *>(handle);
    if (!dpy_ || !data || id.empty()) return;
    XClassHint hint{const_cast<char *>(id.c_str()), const_cast<char *>(id.c_str())};
    XSetClassHint(dpy_, data->x_win, &hint);
}

namespace {
bool png_signature(std::string_view bytes) {
    return bytes.substr(0, 8) == "\x89PNG\r\n\x1a\n";
}
constexpr size_t drag_limit = 64 * 1024;
constexpr size_t transfer_limit = 8;
constexpr auto idle_limit = std::chrono::seconds(10);

std::string_view take_line(std::string_view &input) {
    auto end = input.find('\n');
    auto line = input.substr(0, end);
    input.remove_prefix(end == input.npos ? input.size() : end + 1);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    return line;
}

// Decode only for validation and comparison. Recipients get the exact wire bytes.
bool file_path(std::string_view uri, std::string &path) {
    if (uri.substr(0, 8) == "file:///") uri.remove_prefix(7);
    else if (uri.substr(0, 17) == "file://localhost/") uri.remove_prefix(16);
    else if (uri.substr(0, 6) == "file:/" && uri.substr(0, 7) != "file://") uri.remove_prefix(5);
    else return false;
    auto hex = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    path.clear();
    for (size_t i = 0; i < uri.size(); ++i) {
        unsigned char c = uri[i];
        if (c == '%') {
            if (i + 2 >= uri.size()) return false;
            int hi = hex(uri[i + 1]), lo = hex(uri[i + 2]);
            if (hi < 0 || lo < 0) return false;
            c = hi * 16 + lo;
            if (!c || c == '/') return false;
            i += 2;
        } else if (c <= ' ' || c == 127 || c == '?' || c == '#') return false;
        path += static_cast<char>(c);
        if (path.size() > 256) return false;
    }
    if (path.back() == '/') path.pop_back();
    if (path.empty() || path.size() >= 256 || !Utf8::valid(path)) return false;
    std::string_view rest(path);
    while (!rest.empty()) {
        rest.remove_prefix(1);
        auto part = rest.substr(0, rest.find('/'));
        if (part.empty() || part == "." || part == ".." || part.size() >= 128) return false;
        rest.remove_prefix(part.size());
    }
    return true;
}

size_t chunk_size(Display *display) {
    // Reserve the ChangeProperty header and padding even without BIG-REQUESTS.
    return static_cast<size_t>(XMaxRequestSize(display) - 16) * 4;
}

// The peer can disappear between any two requests. Drain async errors while
// the temporary handler is installed, leaving the application's handler intact.
class PeerRequests {
    Display *display;
    XErrorHandler previous;
    inline static bool failed = false;
public:
    explicit PeerRequests(Display *dpy) : display(dpy) {
        XSync(display, False);
        failed = false;
        previous = XSetErrorHandler([](Display *, XErrorEvent *) { failed = true; return 0; });
    }
    bool ok() { XSync(display, False); return !failed; }
    void reset() { XSync(display, False); failed = false; }
    ~PeerRequests() { XSync(display, False); XSetErrorHandler(previous); }
};

struct ServerLock {
    Display *dpy;
    explicit ServerLock(Display *d) : dpy(d) { XGrabServer(dpy); }
    ~ServerLock() { XUngrabServer(dpy); XFlush(dpy); }
};

bool read_controls(Display *display, X11Backend::InputControls &input) {
    XKeyboardState state{};
    unsigned delay, interval;
    if (!XGetKeyboardControl(display, &state) ||
        !XkbGetAutoRepeatRate(display, XkbUseCoreKbd, &delay, &interval) || !delay || !interval ||
        !XGetPointerControl(display, &input.numerator, &input.denominator, &input.threshold)) return false;
    input.repeat = state.global_auto_repeat == AutoRepeatModeOn;
    input.delay_ms = delay;
    input.interval_ms = interval;
    return input.denominator > 0 && input.numerator >= 0 && input.threshold >= 0;
}

struct Property {
    Atom type{};
    int format{};
    unsigned long count{}, more{};
    unsigned char *data{};
    ~Property() { if (data) XFree(data); }
};
} // namespace

bool X11Backend::input_controls(InputControls &out) const {
    if (!dpy_) return false;
    PeerRequests trap(dpy_);
    InputControls current{};
    if (!read_controls(dpy_, current) || !trap.ok()) return false;
    out = current;
    return true;
}

bool X11Backend::set_input_controls(const InputControls &controls) {
    // Keep the original rational multiplier intact for rollback, even when
    // another X client selected a value outside the settings slider range.
    if (!dpy_ || controls.numerator < 0 || controls.numerator > 32767 ||
        controls.denominator < 1 || controls.denominator > 32767 ||
        controls.threshold < 0 || controls.threshold > 32767 ||
        controls.delay_ms < 1 || controls.delay_ms > 65535 ||
        controls.interval_ms < 1 || controls.interval_ms > 65535) return false;
    PeerRequests trap(dpy_);
    ServerLock lock(dpy_);
    InputControls before{};
    if (!read_controls(dpy_, before) || !trap.ok()) return false;
    auto apply = [&](const InputControls &target) {
        XKeyboardControl keyboard{};
        keyboard.auto_repeat_mode = target.repeat ? AutoRepeatModeOn : AutoRepeatModeOff;
        XChangeKeyboardControl(dpy_, KBAutoRepeatMode, &keyboard);
        XChangePointerControl(dpy_, True, True, target.numerator, target.denominator, target.threshold);
        InputControls actual{};
        return XkbSetAutoRepeatRate(dpy_, XkbUseCoreKbd, target.delay_ms, target.interval_ms) &&
               read_controls(dpy_, actual) && trap.ok() && actual.repeat == target.repeat &&
               actual.delay_ms == target.delay_ms && actual.interval_ms == target.interval_ms &&
               actual.numerator == target.numerator && actual.denominator == target.denominator &&
               actual.threshold == target.threshold;
    };
    if (apply(controls)) return true;
    trap.reset();
    if (!apply(before)) fputs("[SzpontUI] Cannot restore X11 input controls.\n", stderr);
    return false;
}

namespace {
using Resources = std::unique_ptr<XRRScreenResources, decltype(&XRRFreeScreenResources)>;
using Crtc = std::unique_ptr<XRRCrtcInfo, decltype(&XRRFreeCrtcInfo)>;
using Output = std::unique_ptr<XRROutputInfo, decltype(&XRRFreeOutputInfo)>;

// Keep exact timings, including blanking and scan flags. Mode names and XIDs
// alone are neither unique across refresh rates nor stable across logins.
std::string mode_key(const std::string &output, const XRRModeInfo &m) {
    std::string key = output;
    for (unsigned long value : std::initializer_list<unsigned long>{m.width, m.height, m.dotClock,
            m.hSyncStart, m.hSyncEnd, m.hTotal, m.hSkew, m.vSyncStart, m.vSyncEnd, m.vTotal, m.modeFlags})
        key += " " + std::to_string(value);
    return key;
}

// EDID is the only persistent identity RandR exposes for a connector.  Do not
// use the XID: it is recreated by Xorg after every hotplug and login.  Reject
// malformed blocks rather than turning a broken EDID into a profile identity.
std::string monitor_id(Display *d, XID output, const XRROutputInfo &info,
                       const XRRScreenResources &resources) {
    Atom edid = XInternAtom(d, "EDID", True);
    uint64_t hash = 14695981039346656037ULL;
    auto feed = [&](unsigned char c) { hash = (hash ^ c) * 1099511628211ULL; };
    if (edid != None) {
        Atom actual{}; int format{}; unsigned long count{}, after{}; unsigned char *data = nullptr;
        // One base block and up to 255 extensions; RandR counts 32-bit units.
        if (XRRGetOutputProperty(d, output, edid, 0, 256 * 128 / 4, False, False, XA_INTEGER,
                                 &actual, &format, &count, &after, &data) == Success &&
            data && actual == XA_INTEGER && format == 8 && !after && count >= 128 &&
            count == 128UL * (1 + data[126])) {
            bool valid = !memcmp(data, "\x00\xff\xff\xff\xff\xff\xff\x00", 8) && data[18] == 1 && data[19] <= 4;
            for (unsigned long block = 0; block < count / 128 && valid; ++block) {
                unsigned sum = 0;
                for (unsigned i = 0; i < 128; ++i) sum += data[block * 128 + i];
                valid = (sum & 255u) == 0 && (!block || data[block * 128] != 0);
            }
            if (valid) {
                for (unsigned long i = 0; i < count; ++i) feed(data[i]);
                XFree(data);
                return "E" + std::to_string(hash);
            }
        }
        if (data) XFree(data);
    }
    // Without EDID, scope the capability fingerprint to the connector.
    std::set<std::string> timings;
    for (int i = 0; i < info.nmode; ++i) {
        auto it = std::find_if(resources.modes, resources.modes + resources.nmode,
                               [&](const XRRModeInfo &m) { return m.id == info.modes[i]; });
        if (it == resources.modes + resources.nmode) continue;
        timings.insert(mode_key("", *it));
    }
    for (int i = 0; i < info.nameLen; ++i) feed(info.name[i]);
    for (auto &t : timings) for (auto c : t) feed(c);
    return "F" + std::to_string(hash);
}

struct RandRState {
    Resources resources{nullptr, XRRFreeScreenResources};
    std::vector<DisplayMode> modes;
    std::vector<DisplayMode> candidates;
    std::vector<std::string> connected;
    std::vector<XID> orphaned;
    bool active{};
    Size pixels{}, mm{};
    int min_w{}, min_h{}, max_w{}, max_h{};

    bool read(Display *d, PeerRequests &trap) {
        auto root = DefaultRootWindow(d);
        XWindowAttributes attr{};
        resources.reset(XRRGetScreenResources(d, root));
        if (!resources || !XGetWindowAttributes(d, root, &attr) ||
            !XRRGetScreenSizeRange(d, root, &min_w, &min_h, &max_w, &max_h)) return false;
        pixels = {attr.width, attr.height};
        mm = {WidthMMOfScreen(attr.screen), HeightMMOfScreen(attr.screen)};
        auto &r = *resources;
        // Read connectors independently: a newly plugged monitor need not be
        // routed, and a disconnected clone may still be listed on a CRTC.
        std::vector<Output> outputs;
        std::map<XID, std::string> identities;
        for (int i = 0; i < r.noutput; ++i) {
            Output o(XRRGetOutputInfo(d, &r, r.outputs[i]), XRRFreeOutputInfo);
            if (!o) return false;
            if (o->connection != RR_Disconnected) {
                auto &id = identities[r.outputs[i]];
                id = monitor_id(d, r.outputs[i], *o, r);
                connected.push_back(id + ":" + std::string(o->name, o->nameLen));
            }
            outputs.push_back(std::move(o));
        }
        // Group clones by their lexicographically first connector, never by
        // ephemeral CRTC IDs. Include idle connectors and exclude mode timings
        // and root size so a successful modeset preserves the topology.
        std::map<XID, std::string> routes;
        std::vector<Crtc> crtcs;
        for (int i = 0; i < r.ncrtc; ++i) {
            crtcs.emplace_back(XRRGetCrtcInfo(d, &r, r.crtcs[i]), XRRFreeCrtcInfo);
            auto &c = crtcs.back();
            if (!c) return false;
            if (!c->mode) continue;
            std::vector<XRROutputInfo *> peers;
            std::vector<XID> route;
            for (int j = 0; j < c->noutput; ++j) {
                auto id = std::find(r.outputs, r.outputs + r.noutput, c->outputs[j]);
                if (id == r.outputs + r.noutput) return false;
                auto &o = outputs[id - r.outputs];
                if (o->connection == RR_Disconnected) continue;
                if (o->crtc != r.crtcs[i]) return false;
                peers.push_back(o.get());
                route.push_back(*id);
            }
            if (peers.empty()) {
                orphaned.push_back(r.crtcs[i]);
                continue;
            }
            std::string leader(peers.front()->name, peers.front()->nameLen);
            for (auto *peer : peers) leader = std::min(leader, std::string(peer->name, peer->nameLen));
            routes[r.crtcs[i]] = std::to_string(c->x) + ":" + std::to_string(c->y) + ":" +
                                 std::to_string(c->rotation) + ":" + leader;
            const size_t start = modes.size();
            bool found = false;
            for (size_t index = 0; index < peers.size(); ++index) {
                auto &o = peers[index];
                for (int j = 0; j < o->nmode; ++j) {
                    auto id = o->modes[j];
                    if (!std::all_of(peers.begin(), peers.end(), [id](auto &p) {
                        return p->nmode && std::find(p->modes, p->modes + p->nmode, id) != p->modes + p->nmode;
                    })) continue;
                    auto *m = std::find_if(r.modes, r.modes + r.nmode, [id](auto &v) { return v.id == id; });
                    if (m == r.modes + r.nmode || !m->width || !m->height) return false;
                    DisplayMode item;
                    item.output = route[index];
                    item.crtc = r.crtcs[i];
                    item.mode = id;
                    item.config_time = r.configTimestamp;
                    item.name.assign(o->name, o->nameLen);
                    item.monitor_id = identities[item.output];
                    item.key = mode_key(item.name, *m);
                    item.width = m->width;
                    item.height = m->height;
                    if (m->hTotal && m->vTotal) {
                        double hz = double(m->dotClock) / m->hTotal / m->vTotal;
                        if (m->modeFlags & RR_Interlace) hz *= 2;
                        if (m->modeFlags & RR_DoubleScan) hz /= 2;
                        item.millihertz = int(hz * 1000 + 0.5);
                    }
                    item.current = id == c->mode;
                    found |= item.current;
                    item.origin = {c->x, c->y};
                    item.rotation = c->rotation;
                    item.outputs = route;
                    modes.push_back(std::move(item));
                }
            }
            // An unadvertised running mode still occupies framebuffer space.
            if (!found) modes.resize(start);
            else active = true;
        }
        if (!active) {
            // Keep rescue routes out of the settings/rollback mode list.
            for (bool preferred : {true, false}) for (int i = 0; i < r.noutput; ++i) {
                auto &o = outputs[i];
                if (o->connection != RR_Connected) continue;
                for (int j = 0; j < o->nmode; ++j) {
                    if ((j < o->npreferred) != preferred) continue;
                    auto *m = std::find_if(r.modes, r.modes + r.nmode, [&](auto &v) { return v.id == o->modes[j]; });
                    if (m == r.modes + r.nmode || !m->width || !m->height ||
                        m->width > unsigned(max_w) || m->height > unsigned(max_h)) continue;
                    for (int k = 0; k < o->ncrtc; ++k) {
                        auto id = std::find(r.crtcs, r.crtcs + r.ncrtc, o->crtcs[k]);
                        if (id == r.crtcs + r.ncrtc || (o->crtc && o->crtc != *id)) continue;
                        auto &c = crtcs[id - r.crtcs];
                        if (!(c->rotations & RR_Rotate_0) || !c->npossible ||
                            std::find(c->possible, c->possible + c->npossible, r.outputs[i]) == c->possible + c->npossible) continue;
                        DisplayMode item;
                        item.output = r.outputs[i];
                        item.outputs = {item.output};
                        item.crtc = *id;
                        item.rotation = RR_Rotate_0;
                        item.mode = m->id;
                        item.name.assign(o->name, o->nameLen);
                        item.monitor_id = identities[item.output];
                        item.key = mode_key(item.name, *m);
                        item.framebuffer = {std::max(min_w, int(m->width)), std::max(min_h, int(m->height))};
                        candidates.push_back(std::move(item));
                    }
                }
            }
        }
        std::vector<std::string> layout;
        for (int i = 0; i < r.noutput; ++i) {
            const auto &o = outputs[i];
            if (o->connection == RR_Disconnected) continue;
            layout.push_back(identities.at(r.outputs[i]) + ":" + std::to_string(o->nameLen) + ":" +
                             std::string(o->name, o->nameLen) + ":" + routes[o->crtc]);
        }
        std::sort(layout.begin(), layout.end());
        uint64_t fingerprint = 14695981039346656037ULL;
        for (const auto &record : layout) {
            for (unsigned char byte : record) fingerprint = (fingerprint ^ byte) * 1099511628211ULL;
            fingerprint *= 1099511628211ULL; // NUL separator
        }
        auto topology = std::to_string(fingerprint);
        for (auto &m : modes) {
            m.topology_id = topology;
            bool sideways = m.rotation & (RR_Rotate_90 | RR_Rotate_270);
            Size extent{std::max(min_w, m.origin.x + (sideways ? m.height : m.width)),
                        std::max(min_h, m.origin.y + (sideways ? m.width : m.height))};
            for (int i = 0; i < r.ncrtc; ++i) {
                auto &c = crtcs[i];
                if (!c->mode || r.crtcs[i] == m.crtc) continue;
                extent.width = std::max(extent.width, c->x + int(c->width));
                extent.height = std::max(extent.height, c->y + int(c->height));
            }
            m.framebuffer = m.current ? pixels : extent;
            m.millimeters = mm;
        }
        modes.erase(std::remove_if(modes.begin(), modes.end(), [&](auto &m) {
            return m.framebuffer.width > max_w || m.framebuffer.height > max_h;
        }), modes.end());
        return trap.ok();
    }

    bool apply(Display *d, PeerRequests &trap, DisplayMode target, bool restoring, bool rescue = false) {
        auto match = [&](const DisplayMode &m) {
            return (rescue || m.topology_id == target.topology_id) &&
                   m.monitor_id == target.monitor_id && m.key == target.key &&
                   m.crtc == target.crtc && m.outputs == target.outputs;
        };
        auto &choices = rescue ? candidates : modes;
        auto it = std::find_if(choices.begin(), choices.end(), match);
        if (it == choices.end()) return false;
        auto desired = target.framebuffer;
        auto resize = [&](Size size, bool exact) {
            if (pixels == size) return true;
            auto scale = [](int n, int old, int physical) {
                return std::max(1, int((long(n) * (physical > 0 ? physical : old * 254 / 960) + old / 2) / old));
            };
            Size physical = exact ? target.millimeters : Size{scale(size.width, pixels.width, mm.width),
                                                             scale(size.height, pixels.height, mm.height)};
            XRRSetScreenSize(d, DefaultRootWindow(d), size.width, size.height,
                             std::max(1, physical.width), std::max(1, physical.height));
            if (!trap.ok()) return false;
            pixels = size;
            mm = physical;
            auto *screen = DefaultScreenOfDisplay(d);
            screen->width = size.width;
            screen->height = size.height;
            screen->mwidth = physical.width;
            screen->mheight = physical.height;
            return true;
        };
        // A mixed-axis change needs an intermediate root containing both CRTCs.
        Size envelope{std::max(pixels.width, desired.width), std::max(pixels.height, desired.height)};
        if (!resize(envelope, restoring && envelope == desired)) return false;
        if (!it->current || !(it->origin == target.origin) || it->rotation != target.rotation) {
            // Resizing can invalidate the timestamp and mode IDs. Resolve the
            // requested timings again against the new output/CRTC assignment.
            RandRState fresh;
            if (!fresh.read(d, trap) || fresh.pixels != envelope) return false;
            auto &routes = rescue ? fresh.candidates : fresh.modes;
            auto next = std::find_if(routes.begin(), routes.end(), match);
            if (next == routes.end() || XRRSetCrtcConfig(d, fresh.resources.get(), target.crtc, CurrentTime,
                    target.origin.x, target.origin.y, next->mode, target.rotation, target.outputs.data(),
                    target.outputs.size()) != RRSetConfigSuccess || !trap.ok()) return false;
        }
        if (!resize(desired, restoring)) return false;
        RandRState check;
        return check.read(d, trap) && check.pixels == desired &&
            std::any_of(check.modes.begin(), check.modes.end(), [&](auto &m) {
                return match(m) && m.current && m.origin == target.origin && m.rotation == target.rotation;
            });
    }
};

bool rollback(Display *d, PeerRequests &trap, const DisplayMode &previous) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        trap.reset();
        RandRState state;
        if (state.read(d, trap) && state.apply(d, trap, previous, true)) return true;
    }
    return false;
}
} // namespace

std::vector<DisplayMode> X11Backend::display_modes() const {
    if (!dpy_ || randr_event_ < 0) return {};
    PeerRequests trap(dpy_);
    RandRState state;
    if (!state.read(dpy_, trap)) return {};
    return std::move(state.modes);
}

bool X11Backend::recover_display(DisplayRecovery &recovery, std::vector<DisplayMode> *snapshot) {
    recovery.snapshot_valid = false;
    if (!dpy_ || randr_event_ < 0) return false;
    PeerRequests trap(dpy_);
    RandRState state;
    if (!state.read(dpy_, trap)) return false;
    if (snapshot) *snapshot = std::move(state.modes);
    if (state.active) {
        recovery = {};
        recovery.snapshot_valid = true;
        return false;
    }
    // Our own resize and CRTC notifications can change configTimestamp.
    // Only a real connector change or a working screen renews the budget.
    std::sort(state.connected.begin(), state.connected.end());
    if (state.connected != recovery.connected) {
        recovery = {};
        recovery.connected = state.connected;
    }
    recovery.snapshot_valid = true;
    recovery.pending = !state.candidates.empty() && recovery.attempts < 3;
    auto now = std::chrono::steady_clock::now();
    if (!recovery.pending || now < recovery.retry_at) return false;
    recovery.retry_at = now + std::chrono::seconds(1);
    unsigned attempt = recovery.attempts++;
    ServerLock lock(dpy_);
    // A disconnected CRTC can still constrain the final root size. Recheck
    // before each write; never disable a route that regained a live peer.
    for (auto crtc : state.orphaned) {
        RandRState current;
        if (!current.read(dpy_, trap) || current.active || current.candidates.empty()) return false;
        if (std::find(current.orphaned.begin(), current.orphaned.end(), crtc) == current.orphaned.end()) continue;
        if (XRRSetCrtcConfig(dpy_, current.resources.get(), crtc, CurrentTime, 0, 0, None,
                             RR_Rotate_0, nullptr, 0) != RRSetConfigSuccess || !trap.ok()) return false;
    }
    RandRState fresh;
    if (!fresh.read(dpy_, trap) || fresh.active || fresh.candidates.empty()) return false;
    auto &target = fresh.candidates[attempt % fresh.candidates.size()];
    if (!fresh.apply(dpy_, trap, target, false, true)) return false;
    recovery = {};
    if (snapshot) {
        RandRState restored;
        recovery.snapshot_valid = restored.read(dpy_, trap);
        if (recovery.snapshot_valid) *snapshot = std::move(restored.modes);
    }
    return true;
}

bool X11Backend::change_mode(const DisplayMode &target, DisplayMode &previous) {
    if (!dpy_ || randr_event_ < 0) return false;
    PeerRequests trap(dpy_);
    ServerLock lock(dpy_);
    RandRState state;
    if (!state.read(dpy_, trap)) return false;
    auto next = std::find_if(state.modes.begin(), state.modes.end(), [&](auto &m) {
        return target.output == m.output && target.mode == m.mode && target.key == m.key &&
               target.monitor_id == m.monitor_id && target.topology_id == m.topology_id &&
               target.config_time == m.config_time;
    });
    if (next == state.modes.end()) return false;
    for (auto &m : state.modes) if (m.output == next->output && m.current) {
        previous = m;
        if (next->current || state.apply(dpy_, trap, *next, false)) return true;
        if (!rollback(dpy_, trap, previous)) fprintf(stderr, "[RandR] Could not restore %s\n", previous.key.c_str());
        return false;
    }
    return false;
}

bool X11Backend::restore_mode(const DisplayMode &previous) {
    if (!dpy_ || randr_event_ < 0) return false;
    PeerRequests trap(dpy_);
    ServerLock lock(dpy_);
    return rollback(dpy_, trap, previous);
}

X11Backend::Offer &X11Backend::offer(XID selection) {
    if (selection == xdnd_.selection) return drag_offer_;
    return selection == XA_PRIMARY ? primary_offer_ : clipboard_offer_;
}

bool X11Backend::copy_text(void *handle, const std::string &text) {
    return copy_text(handle, text, Channel::Clipboard);
}

bool X11Backend::copy_text(void *handle, const std::string &text, Channel channel) {
    auto *data = static_cast<X11WindowData *>(handle);
    if (!dpy_ || !data || text.size() > clipboard_limit || !publish(
            channel == Channel::Primary ? XA_PRIMARY : clipboard_, data->x_win, text_formats(text))) return false;
    if (channel == Channel::Clipboard) {
        save_targets_ = {utf8_};
        if (clipboard_offer_.formats.count(compound_text_)) save_targets_.push_back(compound_text_);
    }
    return true;
}

bool X11Backend::adopt_snapshot(XID manager, XID source, XID requestor, XID time, ClipboardSnapshot formats) {
    return manager && source && requestor && publish(clipboard_, manager, std::move(formats), source, requestor, time);
}

void X11Backend::discard_snapshot(XID manager) {
    if (manager && clipboard_offer_.publisher == manager) release_selection(clipboard_);
}

namespace {
// The minimal rootfs installs only the C XLC_LOCALE. Keep the default
// ASCII/Latin-1 and Polish Latin-2 designations usable even when Xlib
// cannot open the user's UTF-8 locale. GL stays ASCII across GR changes.
constexpr std::u32string_view latin2 =
    U"\u00a0Ą˘Ł¤ĽŚ§¨ŠŞŤŹ\u00adŽŻ°ą˛ł´ľśˇ¸šşťź˝žż"
    U"ŔÁÂĂÄĹĆÇČÉĘËĚÍÎĎĐŃŇÓÔŐÖ×ŘŮÚŰÜÝŢß"
    U"ŕáâăäĺćçčéęëěíîďđńňóôőö÷řůúűüýţ˙";
static_assert(latin2.size() == 96);

bool compound_control(unsigned char c) {
    return (c < 0x20 && c != '\t' && c != '\n') || (c >= 0x7f && c < 0xa0);
}

// Check framing before handing other registered sets to Xlib: some
// converters silently skip unknown designations or incomplete characters.
enum class CompoundResult { Invalid, Decoded, UseXlib };
CompoundResult read_compound(std::string_view wire, std::string &out) {
    bool polish = false, xlib = false, wide_gl = false, wide_gr = false;
    constexpr auto limit = X11Backend::clipboard_limit;
    while (!wire.empty()) {
        unsigned char c = wire.front();
        wire.remove_prefix(1);
        if (c == 0x1b) {
            if (wire.size() < 2) return CompoundResult::Invalid;
            auto code = wire.substr(0, 2);
            wire.remove_prefix(2);
            if (code == "(B") wide_gl = false;
            else if (code == "-A" || code == "-B") {
                polish = code == "-B";
                wide_gr = false;
            } else if (code == "%G") {
                auto end = wire.find('\033');
                if (end == wire.npos || wire.substr(end, 3) != "\033%@" || end > limit - out.size())
                    return CompoundResult::Invalid;
                auto run = wire.substr(0, end);
                if (!Utf8::valid(run)) return CompoundResult::Invalid;
                if (!xlib) out.append(run);
                wire.remove_prefix(end + 3);
            } else if (code == "$(" || code == "$)") {
                if (wire.empty() || wire.front() < 'A' || wire.front() > 'M' || wire.front() == 'F')
                    return CompoundResult::Invalid;
                (code == "$(" ? wide_gl : wide_gr) = true;
                wire.remove_prefix(1);
                xlib = true;
            } else if (code == "(J") {
                wide_gl = false;
                xlib = true;
            } else if (code == ")I" || (code[0] == '-' && std::strchr("CDLGFHMVTY_bf", code[1]))) {
                wide_gr = false;
                xlib = true;
            } else return CompoundResult::Invalid;
            continue;
        }
        if (compound_control(c)) return CompoundResult::Invalid;
        if (c > 0x20 && (c < 128 ? wide_gl : wide_gr)) {
            if (wire.empty()) return CompoundResult::Invalid;
            unsigned char second = wire.front();
            if ((c ^ second) & 0x80 || (c & 127) < 33 || (c & 127) > 126 ||
                (second & 127) < 33 || (second & 127) > 126) return CompoundResult::Invalid;
            wire.remove_prefix(1);
        }
        if (xlib) continue;
        if (out.size() + (c < 128 ? 1 : 2) > limit) return CompoundResult::Invalid;
        if (c < 128) out += static_cast<char>(c);
        else out += Utf8::encode(polish ? latin2[c - 0xa0] : c);
    }
    return xlib ? CompoundResult::UseXlib : CompoundResult::Decoded;
}

// Input was checked by text_formats. Use ISO-8859-2 for legacy readers
// rather than requiring support for the newer ESC % G UTF-8 extension.
std::optional<std::string> latin_compound(std::string_view text) {
    std::string wire;
    bool polish = false;
    for (size_t i = 0; i < text.size();) {
        unsigned char lead = text[i++];
        if (lead < 128) {
            if (compound_control(lead) || wire.size() == X11Backend::clipboard_limit) return std::nullopt;
            wire += static_cast<char>(lead);
            continue;
        }
        if (lead >= 0xe0) return std::nullopt;
        unsigned cp = ((lead & 31) << 6) | (text[i++] & 63);
        if (cp < 0xa0) return std::nullopt;
        auto index = latin2.find(cp);
        if (cp > 255 && index == latin2.npos) return std::nullopt;
        bool next = cp > 255 || (polish && index != latin2.npos);
        if (wire.size() + (next == polish ? 1 : 4) > X11Backend::clipboard_limit) return std::nullopt;
        if (next != polish) wire += next ? "\033-B" : "\033-A";
        polish = next;
        wire += static_cast<char>(polish ? 0xa0 + index : cp);
    }
    return wire;
}
} // namespace

X11Backend::PasteResult X11Backend::decode_text(XID type, std::string bytes) const try {
    if (bytes.size() > clipboard_limit) return std::nullopt;
    if (type == compound_text_) {
        // A clipboard selection is one string, not a NUL-separated Xlib list.
        if (bytes.empty()) return bytes;
        if (bytes.find('\0') != bytes.npos) return std::nullopt;
        std::string latin;
        switch (read_compound(bytes, latin)) {
        case CompoundResult::Invalid: return std::nullopt;
        case CompoundResult::Decoded: return latin;
        case CompoundResult::UseXlib: break;
        }
        XTextProperty property{reinterpret_cast<unsigned char *>(bytes.data()), type, 8, bytes.size()};
        char **list = nullptr;
        int count = 0;
        int status = Xutf8TextPropertyToTextList(dpy_, &property, &list, &count);
        std::unique_ptr<char *, decltype(&XFreeStringList)> strings(list, XFreeStringList);
        if (status != Success || count != 1 || !list || !list[0]) return std::nullopt;
        std::string_view decoded(list[0]);
        // Xlib can pass an incomplete escape sequence through as literal text.
        if (decoded.size() > clipboard_limit || decoded.find('\033') != decoded.npos || !Utf8::valid(decoded))
            return std::nullopt;
        return std::string(decoded);
    }
    if (type == XA_STRING) {
        std::string utf8;
        for (unsigned char c : bytes) {
            if (utf8.size() + (c < 128 ? 1 : 2) > clipboard_limit) return std::nullopt;
            if (c < 128) utf8 += static_cast<char>(c);
            else utf8 += Utf8::encode(c);
        }
        bytes = std::move(utf8);
    }
    if (!Utf8::valid(bytes)) return std::nullopt;
    return bytes;
} catch (const std::bad_alloc &) {
    return std::nullopt;
}

X11Backend::Snapshot X11Backend::compound_format(const Snapshot &text) const try {
    if (!compound_text_) return {};
    if (auto wire = latin_compound(*text)) {
        if (*wire == *text) return text;
        auto decoded = decode_text(compound_text_, *wire);
        if (decoded && *decoded == *text) return std::make_shared<const std::string>(std::move(*wire));
    }
    char *input = const_cast<char *>(text->c_str()); // Xlib's list parameter predates const.
    XTextProperty property{};
    int status = Xutf8TextListToTextProperty(dpy_, &input, 1, XCompoundTextStyle, &property);
    std::unique_ptr<unsigned char, decltype(&XFree)> value(property.value, XFree);
    if (status != Success || !value || property.encoding != compound_text_ || property.format != 8 ||
        property.nitems > clipboard_limit) return {};
    std::string bytes(reinterpret_cast<const char *>(value.get()), property.nitems);
    value.reset();
    // Some converters silently truncate or substitute even on Success.
    auto decoded = decode_text(compound_text_, bytes);
    if (!decoded || *decoded != *text) return {};
    return bytes == *text ? text : std::make_shared<const std::string>(std::move(bytes));
} catch (const std::bad_alloc &) {
    return {};
}

X11Backend::ClipboardSnapshot X11Backend::text_formats(std::string text) const {
    if (text.size() > clipboard_limit || !Utf8::valid(text)) return {};
    auto snapshot = std::make_shared<const std::string>(std::move(text));
    const auto &contents = *snapshot;
    // STRING is ISO-8859-1. Advertise it only for lossless conversions.
    Snapshot latin;
    if (std::none_of(contents.begin(), contents.end(), [](unsigned char c) { return c >= 0xc4; })) {
        std::string bytes;
        for (size_t i = 0; i < contents.size();) {
            unsigned char c = contents[i++];
            if (c >= 0xc2) c = ((c & 3) << 6) | (contents[i++] & 63);
            bytes += static_cast<char>(c);
        }
        latin = bytes.size() == contents.size() ? snapshot : std::make_shared<const std::string>(std::move(bytes));
    }
    ClipboardSnapshot formats{{utf8_, snapshot}, {mime_utf8_, snapshot}, {plain_, snapshot}, {text_atom_, snapshot}};
    if (latin) formats[XA_STRING] = std::move(latin);
    if (auto compound = compound_format(snapshot)) formats[compound_text_] = std::move(compound);
    return formats;
}

bool X11Backend::publish(XID selection, XID publisher, ClipboardSnapshot formats, XID source, XID requestor, XID time) {
    if (!dpy_ || !publisher || formats.empty()) return false;
    // A distinct identity even for successive snapshots from the same manager.
    XID id = XCreateSimpleWindow(dpy_, root_, 0, 0, 1, 1, 0, 0, 0);
    if (!id) return false;
    XSelectInput(dpy_, id, PropertyChangeMask);
    XChangeProperty(dpy_, id, timestamp_property_, XA_INTEGER, 32, PropModeReplace,
                    nullptr, 0);
    XFlush(dpy_);
    XEvent stamp_event{};
    XWindowEvent(dpy_, id, PropertyChangeMask, &stamp_event);
    XID offer_time = static_cast<XID>(stamp_event.xproperty.time);
    if (source) {
        PeerRequests peer(dpy_);
        ServerLock lock(dpy_);
        XWindowAttributes attrs{};
        if (selection_current(source) && XGetSelectionOwner(dpy_, manager_atom_) == publisher &&
            XGetWindowAttributes(dpy_, requestor, &attrs))
            XSetSelectionOwner(dpy_, clipboard_, id, time ? time : offer_time);
    } else {
        XSetSelectionOwner(dpy_, selection, id, offer_time);
    }
    if (XGetSelectionOwner(dpy_, selection) != id) {
        XDestroyWindow(dpy_, id);
        return false;
    }
    release_selection(selection);
    offer(selection) = {id, publisher, time ? time : offer_time, std::move(formats)};
    return true;
}

void X11Backend::save_clipboard(void *closing_window) {
    if (closing_window && static_cast<X11WindowData *>(closing_window)->x_win != clipboard_offer_.publisher) return;
    if (save_targets_.empty() || saving_clipboard() || !selection_current(clipboard_offer_.owner)) return;
    auto manager = XGetSelectionOwner(dpy_, manager_atom_);
    if (!manager) return;
    save_manager_ = manager;
    save_deadline_ = Clock::now() + std::chrono::seconds(3);
    XChangeProperty(dpy_, clipboard_offer_.owner, save_property_, XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(save_targets_.data()), save_targets_.size());
    XConvertSelection(dpy_, manager_atom_, save_atom_, save_property_, clipboard_offer_.owner, CurrentTime);
    XFlush(dpy_);
}

bool X11Backend::copy_data(void *handle, const std::map<std::string, std::string> &formats,
                           std::function<void()> on_clear) {
    auto *data = static_cast<X11WindowData *>(handle);
    if (!dpy_ || !data || formats.empty() || formats.size() > 255) return false;
    std::map<Atom, Snapshot> snapshots;
    size_t remaining = clipboard_limit;
    for (const auto &[name, bytes] : formats) {
        if (name.empty() || name.find('\0') != std::string::npos || bytes.size() > remaining) return false;
        Atom type = XInternAtom(dpy_, name.c_str(), False);
        if (!type || type == targets_ || type == incr_) return false;
        if (type == compound_text_ && !decode_text(type, bytes)) return false;
        if (type == png_ && !png_signature(bytes)) return false;
        snapshots[type] = std::make_shared<const std::string>(bytes);
        remaining -= bytes.size();
    }
    if (!publish(clipboard_, data->x_win, std::move(snapshots))) return false;
    selection_cleared_ = std::move(on_clear);
    // Never ask even an external manager to persist a move as a URI list.
    if (file_copy(clipboard_offer_.formats)) {
        save_targets_ = {gnome_files_, uri_list_};
        if (clipboard_offer_.formats.count(szponter_files_)) save_targets_.push_back(szponter_files_);
    } else if (clipboard_offer_.formats.size() == 1 && clipboard_offer_.formats.count(png_)) {
        save_targets_ = {png_};
    } else if (clipboard_offer_.formats.size() == 1 && clipboard_offer_.formats.count(compound_text_)) {
        save_targets_ = {compound_text_};
    }
    return true;
}

bool X11Backend::selection_current(Window_X11 owner) const {
    return dpy_ && owner && XGetSelectionOwner(dpy_, clipboard_) == owner;
}

X11Backend::ClipboardWatch X11Backend::watch_clipboard(Window_X11 window) {
    ClipboardWatch watch;
    watch.window = window;
    int base, error;
    if (XFixesQueryExtension(dpy_, &base, &error)) {
        watch.event_type = base + XFixesSelectionNotify;
        // The subscription ends when the manager window is destroyed.
        XFixesSelectSelectionInput(dpy_, window, clipboard_, XFixesSetSelectionOwnerNotifyMask |
                                    XFixesSelectionWindowDestroyNotifyMask | XFixesSelectionClientCloseNotifyMask);
    }
    reset_clipboard_watch(watch);
    return watch;
}

void X11Backend::reset_clipboard_watch(ClipboardWatch &watch) {
    // Events queued before this round trip describe the discarded baseline.
    watch.baseline = NextRequest(dpy_);
    watch.owner = XGetSelectionOwner(dpy_, clipboard_);
    ++watch.generation;
}

bool X11Backend::update_clipboard_watch(ClipboardWatch &watch, const XEvent &event) {
    if (event.type != watch.event_type || event.xany.send_event || event.xany.window != watch.window)
        return false;
    const auto &change = reinterpret_cast<const XFixesSelectionNotifyEvent &>(event);
    if (change.selection != clipboard_) return false;
    // Still report the event to independent SAVE_TARGETS transfers, which
    // are not reset when the user clears or pauses history.
    if (change.serial < watch.baseline) return true;
    watch.owner = change.subtype == XFixesSetSelectionOwnerNotify ? change.owner : None;
    // Even the same XID and millisecond can represent distinct acquisitions.
    ++watch.generation;
    return true;
}

// Serialize consumers across processes. Only the compare-and-set needs a
// server grab; the auxiliary selection disappears if the consumer exits.
bool X11Backend::begin_cut(void *handle, Window_X11 owner) {
    if (!handle || !dpy_) return false;
    auto id = static_cast<X11WindowData *>(handle)->x_win;
    ServerLock lock(dpy_);
    if (!selection_current(owner) || XGetSelectionOwner(dpy_, cut_lock_)) return false;
    XSetSelectionOwner(dpy_, cut_lock_, id, CurrentTime);
    return XGetSelectionOwner(dpy_, cut_lock_) == id;
}

void X11Backend::end_cut(void *handle, Window_X11 owner, bool published, const FileFormats &remaining) {
    if (!handle || !dpy_) return;
    auto id = static_cast<X11WindowData *>(handle)->x_win;
    ServerLock lock(dpy_);
    if (XGetSelectionOwner(dpy_, cut_lock_) == id) {
        if (published && selection_current(owner) && (remaining.empty() || !copy_data(handle, remaining)))
            XSetSelectionOwner(dpy_, clipboard_, None, CurrentTime);
        XSetSelectionOwner(dpy_, cut_lock_, None, CurrentTime);
    }
}

X11Backend::Preferences X11Backend::text_preferences() const {
    return {{utf8_, {}}, {mime_utf8_, {}}, {plain_, {}}, {compound_text_, {}}, {text_atom_, {}}, {XA_STRING, {}}};
}

namespace {
constexpr char native_files[] = "application/x-szponter-file-v1";
constexpr char gnome_files[] = "x-special/gnome-copied-files";
constexpr char uri_files[] = "text/uri-list";
constexpr size_t max_files = 16384;

bool distinct_sources(const std::vector<X11Backend::FileSource> &files) {
    std::set<std::string> paths;
    std::set<std::tuple<unsigned long, unsigned long, unsigned long>> objects;
    for (const auto &[path, v] : files) {
        if (!paths.insert(path).second) return false;
        if (v.filesystem && !objects.emplace(v.filesystem, v.inode, v.generation).second) return false;
    }
    for (const auto &path : paths) {
        auto prefix = path + "/";
        auto child = paths.lower_bound(prefix);
        if (child != paths.end() && child->compare(0, prefix.size(), prefix) == 0) return false;
    }
    return true;
}
}

X11Backend::FileFormats X11Backend::encode_files(const FileOffer &offer) {
    if (offer.files.empty() || offer.files.size() > max_files || !distinct_sources(offer.files)) return {};
    std::string action = offer.cut ? "cut" : "copy", list, native;
    // Keep the original single-file wire format. A nonnumeric prefix makes
    // old readers reject groups rather than applying one version to many URIs.
    if (offer.files.size() > 1) native = "group\n" + std::to_string(offer.files.size()) + "\n";
    native += std::to_string(offer.transaction) + "\n";
    for (const auto &[path, v] : offer.files) {
        std::string uri = "file://";
        constexpr char hex[] = "0123456789ABCDEF";
        for (unsigned char c : path) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                (c && strchr("/-._~", c))) uri += c;
            else { uri += '%'; uri += hex[c >> 4]; uri += hex[c & 15]; }
        }
        std::string decoded;
        if (!file_path(uri, decoded) || decoded != path || (offer.transaction && !v.filesystem)) return {};
        action += "\n" + uri;
        list += uri + "\r\n";
        for (auto n : {v.filesystem, v.inode, v.generation, v.changes}) native += std::to_string(n) + "\n";
        if (action.size() + list.size() + (offer.transaction ? native.size() + action.size() : 0) > clipboard_limit) return {};
    }
    FileFormats formats;
    if (offer.transaction) formats[native_files] = native + action;
    formats[gnome_files] = std::move(action);
    formats[uri_files] = std::move(list);
    return formats;
}

bool X11Backend::decode_files(const std::string &format, std::string_view bytes, FileOffer &offer) {
    if (bytes.size() > clipboard_limit || bytes.find('\0') != bytes.npos) return false;
    FileOffer parsed;
    if (format == native_files) {
        auto number = [&](unsigned long &value) {
            auto digits = take_line(bytes);
            if (digits.empty() || digits.size() > 20) return false;
            value = 0;
            for (char c : digits) {
                unsigned digit = c - '0';
                if (digit > 9 || value > (~0UL - digit) / 10) return false;
                value = value * 10 + digit;
            }
            return true;
        };
        unsigned long count = 1;
        if (bytes.substr(0, 6) == "group\n") {
            bytes.remove_prefix(6);
            if (!number(count) || count < 2 || count > max_files) return false;
        }
        if (!number(parsed.transaction) || !parsed.transaction) return false;
        parsed.files.resize(count);
        for (auto &file : parsed.files) {
            auto &v = file.version;
            if (!number(v.filesystem) || !v.filesystem || !number(v.inode) || !number(v.generation) || !number(v.changes)) return false;
        }
    } else if (format != gnome_files && format != uri_files) return false;
    if (format != uri_files) {
        auto action = take_line(bytes);
        if (action != "copy" && action != "cut") return false;
        parsed.cut = action == "cut";
    }
    size_t index = 0;
    while (!bytes.empty()) {
        auto uri = take_line(bytes);
        if (format == uri_files && (uri.empty() || uri.front() == '#')) continue;
        if (index >= max_files) return false;
        if (!parsed.transaction) parsed.files.emplace_back();
        if (index >= parsed.files.size() || !file_path(uri, parsed.files[index].path)) return false;
        ++index;
    }
    if (!index || index != parsed.files.size() || !distinct_sources(parsed.files)) return false;
    offer = std::move(parsed);
    return true;
}

void X11Backend::set_file_drop_handler(void *handle, std::function<bool(const std::vector<std::string> &)> handler) {
    auto *data = static_cast<X11WindowData *>(handle);
    if (!data || !dpy_) return;
    if (drop_.window == data->x_win) end_drop();
    data->file_drop = std::move(handler);
    unsigned long version = 5;
    if (data->file_drop)
        XChangeProperty(dpy_, data->x_win, xdnd_.aware, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<unsigned char *>(&version), 1);
    else XDeleteProperty(dpy_, data->x_win, xdnd_.aware);
    XFlush(dpy_);
}

bool X11Backend::dnd_message(XID window, XID type, XID sender, XID a, XID b, XID c, XID d) {
    XEvent event{};
    auto &msg = event.xclient;
    msg.type = ClientMessage;
    msg.window = window;
    msg.message_type = type;
    msg.format = 32;
    msg.data.l[0] = sender;
    msg.data.l[1] = a;
    msg.data.l[2] = b;
    msg.data.l[3] = c;
    msg.data.l[4] = d;
    PeerRequests peer(dpy_);
    return XSendEvent(dpy_, window, False, NoEventMask, &event) && peer.ok();
}

bool X11Backend::drag_files(void *handle, const std::vector<std::string> &paths) {
    auto *data = static_cast<X11WindowData *>(handle);
    if (!dpy_ || !data || drag_offer_.owner || !motion_ || motion_->xmotion.window != data->x_win ||
        !(motion_->xmotion.state & Button1Mask) || paths.empty() || paths.size() > max_files) return false;
    FileOffer offer;
    size_t remaining = drag_limit;
    for (const auto &path : paths) {
        if (path.size() >= 256 || path.size() + 9 > remaining) return false;
        remaining -= path.size() + 9;
        offer.files.push_back({path, {}});
    }
    auto formats = encode_files(offer);
    if (formats.empty() || formats.at(uri_files).size() > drag_limit) return false;
    auto bytes = std::make_shared<const std::string>(std::move(formats.at(uri_files)));
    auto id = data->x_win;
    const auto &m = motion_->xmotion;
    if (XGrabPointer(dpy_, id, False, PointerMotionMask | ButtonReleaseMask | ButtonPressMask,
                     GrabModeAsync, GrabModeAsync, None, None, m.time) != GrabSuccess) return false;
    if (XGrabKeyboard(dpy_, id, False, GrabModeAsync, GrabModeAsync, m.time) != GrabSuccess) {
        XUngrabPointer(dpy_, CurrentTime);
        return false;
    }
    XSetSelectionOwner(dpy_, xdnd_.selection, id, m.time);
    if (XGetSelectionOwner(dpy_, xdnd_.selection) != id) {
        XUngrabPointer(dpy_, CurrentTime);
        XUngrabKeyboard(dpy_, CurrentTime);
        return false;
    }
    drag_offer_ = {id, id, m.time, {{uri_list_, std::move(bytes)}}};
    drag_.deadline = Clock::now() + idle_limit;
    drag_position({m.x_root, m.y_root}, m.time);
    return true;
}

void X11Backend::end_drag() {
    if (!drag_offer_.owner) return;
    if (!drag_.released) {
        XUngrabPointer(dpy_, CurrentTime);
        XUngrabKeyboard(dpy_, CurrentTime);
    }
    if (drag_.target && !drag_.dropped) dnd_message(drag_.target, xdnd_.leave, drag_offer_.owner);
    if (XGetSelectionOwner(dpy_, xdnd_.selection) == drag_offer_.owner)
        XSetSelectionOwner(dpy_, xdnd_.selection, None, drag_offer_.timestamp);
    release_selection(xdnd_.selection);
    drag_ = {};
    XFlush(dpy_);
}

void X11Backend::end_drop() {
    if (drop_.converting) cancel_pastes(&drop_);
    drop_ = {};
}

void X11Backend::cancel_dnd(XID window) {
    if (drag_offer_.owner == window || drag_.target == window) end_drag();
    if (drop_.window == window || drop_.source == window) end_drop();
}

void X11Backend::drag_position(Point point, XID time) {
    XID target = None, version = 0;
    // Traverse the reparenting WM's frames using the event coordinates, not
    // the current pointer (which may have moved by the time we dispatch).
    {
        PeerRequests peer(dpy_);
        XID parent = root_;
        for (int depth = 0; depth < 32; ++depth) {
            int x, y;
            XID child;
            if (!XTranslateCoordinates(dpy_, root_, parent, point.x, point.y, &x, &y, &child) || !child) break;
            Property p;
            if (XGetWindowProperty(dpy_, child, xdnd_.aware, 0, 1, False, XA_ATOM, &p.type, &p.format,
                                   &p.count, &p.more, &p.data) != Success) break;
            if (p.type == XA_ATOM && p.format == 32 && p.count == 1 && !p.more && p.data) {
                version = std::min(5UL, *reinterpret_cast<unsigned long *>(p.data));
                if (version >= 3) target = child;
                break;
            }
            parent = child;
        }
    }
    drag_.point = point;
    drag_.time = time;
    if (target != drag_.target) {
        if (drag_.target) dnd_message(drag_.target, xdnd_.leave, drag_offer_.owner);
        drag_.target = target;
        drag_.waiting = drag_.answered = drag_.accepted = false;
        if (target && !dnd_message(target, xdnd_.enter, drag_offer_.owner, version << 24, uri_list_))
            return end_drag();
    }
    advance_drag();
}

void X11Backend::advance_drag() {
    // Coalesce motion while awaiting Status. A reply covers the reported
    // point and, unless the peer asks for every motion, its status rectangle.
    if (drag_.waiting) return;
    drag_.deadline = Clock::now() + idle_limit;
    if (!drag_.target) {
        if (drag_.released) end_drag();
        return;
    }
    auto point = drag_.point;
    bool same = point.x == drag_.sent.x && point.y == drag_.sent.y;
    if (!drag_.answered || (!same && !drag_.status_area.contains(point))) {
        drag_.sent = point;
        drag_.waiting = true;
        XID packed = (XID(uint16_t(point.x)) << 16) | uint16_t(point.y);
        if (!dnd_message(drag_.target, xdnd_.position, drag_offer_.owner, 0, packed, drag_.time, xdnd_.copy)) end_drag();
        return;
    }
    if (!drag_.released) return;
    if (!drag_.accepted) return end_drag();
    drag_.dropped = true;
    if (!dnd_message(drag_.target, xdnd_.drop, drag_offer_.owner, 0, drag_.time)) end_drag();
}

static bool valid_document_uris(std::string_view bytes) {
    // The clipboard decoder also accepts directory URIs and literal UTF-8.
    // Document drops require URI syntax and must not strip a trailing slash.
    while (!bytes.empty()) {
        auto line = take_line(bytes);
        if (line.empty() || line.front() == '#') continue;
        if (line.back() == '/') return false;
        for (unsigned char c : line)
            if (c >= 127 || strchr("\"<>[]\\^`{|}", c)) return false;
    }
    return true;
}

bool X11Backend::drag_event(const XEvent &event) {
    if (event.type == DestroyNotify || event.type == UnmapNotify) {
        cancel_dnd(event.type == DestroyNotify ? event.xdestroywindow.window : event.xunmap.window);
        return false;
    }
    if (event.type == SelectionClear && event.xselectionclear.selection == xdnd_.selection) {
        if (XGetSelectionOwner(dpy_, xdnd_.selection) != drag_offer_.owner) end_drag();
        return true;
    }
    if (drag_offer_.owner && !drag_.released && event.xany.window == drag_offer_.owner) {
        if (event.type == KeyPress || event.type == KeyRelease) {
            if (event.type == KeyPress && event.xkey.keycode == XKeysymToKeycode(dpy_, XK_Escape)) end_drag();
            return true;
        }
        if (event.type == MotionNotify) {
            drag_position({event.xmotion.x_root, event.xmotion.y_root}, event.xmotion.time);
            return true;
        }
        if (event.type == ButtonRelease && event.xbutton.button == Button1) {
            XUngrabPointer(dpy_, CurrentTime);
            XUngrabKeyboard(dpy_, CurrentTime);
            drag_.released = true;
            drag_position({event.xbutton.x_root, event.xbutton.y_root}, event.xbutton.time);
            return true;
        }
        if (event.type == ButtonPress || event.type == ButtonRelease) return true;
    }
    if (event.type != ClientMessage || event.xclient.format != 32) return false;
    const auto &msg = event.xclient;
    auto word = [&](int i) -> XID { return uint32_t(msg.data.l[i]); };
    XID sender = word(0), window = msg.window, type = msg.message_type;
    if (!sender || !windows_.count(window)) return false;
    if (type == xdnd_.status || type == xdnd_.finished) {
        if (window != drag_offer_.owner || sender != drag_.target) return true;
        if (type == xdnd_.finished && drag_.dropped) end_drag();
        else if (type == xdnd_.status && drag_.waiting) {
            drag_.waiting = false;
            drag_.answered = true;
            drag_.status_area = (word(1) & 2) ? Rect{} :
                Rect{int16_t(word(2) >> 16), int16_t(word(2)), uint16_t(word(3) >> 16), uint16_t(word(3))};
            drag_.accepted = (word(1) & 1) && word(4) == xdnd_.copy;
            advance_drag();
        }
        return true;
    }
    auto *data = windows_.at(window);
    if (!data->file_drop || !data->ui_window->is_visible()) return false;
    if (type == xdnd_.enter) {
        if (XGetSelectionOwner(dpy_, xdnd_.selection) != sender) return true;
        end_drop();
        auto version = word(1) >> 24;
        bool uri = word(2) == uri_list_ || word(3) == uri_list_ || word(4) == uri_list_;
        if (word(1) & 1) {
            PeerRequests peer(dpy_);
            Property p;
            uri = false;
            if (XGetWindowProperty(dpy_, sender, xdnd_.types, 0, 256, False, XA_ATOM, &p.type, &p.format,
                                   &p.count, &p.more, &p.data) == Success && p.type == XA_ATOM &&
                p.format == 32 && !p.more && p.data) {
                auto types = reinterpret_cast<Atom *>(p.data);
                uri = std::find(types, types + p.count, uri_list_) != types + p.count;
            }
        }
        drop_ = {sender, window, uri && version >= 3 && version <= 5, false, false, Clock::now() + idle_limit, {}};
        return true;
    }
    if (window != drop_.window || sender != drop_.source) return false;
    if (type == xdnd_.leave) end_drop();
    else if (type == xdnd_.position && !drop_.converting) {
        drop_.deadline = Clock::now() + idle_limit;
        drop_.accepted = drop_.supported && word(4) == xdnd_.copy;
        if (!dnd_message(sender, xdnd_.status, window, drop_.accepted ? 3 : 2, 0, 0,
                         drop_.accepted ? xdnd_.copy : None)) end_drop();
    } else if (type == xdnd_.drop && !drop_.converting) {
        if (!drop_.accepted) {
            dnd_message(sender, xdnd_.finished, window);
            end_drop();
            return true;
        }
        drop_.converting = true;
        request_data(xdnd_.selection, window, {{uri_list_, uri_files}}, [this, sender, window](auto result) {
            drop_ = {};
            FileOffer files;
            bool accepted = false;
            if (result && windows_.count(window) && valid_document_uris(result->bytes) &&
                decode_files(uri_files, result->bytes, files)) {
                std::vector<std::string> paths;
                for (auto &file : files.files) paths.push_back(std::move(file.path));
                auto handler = windows_.at(window)->file_drop;
                accepted = handler && handler(paths);
            }
            dnd_message(sender, xdnd_.finished, window, accepted, accepted ? xdnd_.copy : None);
        }, &drop_, false, sender, {}, word(2));
    } else return false;
    return true;
}

bool X11Backend::file_copy(const ClipboardSnapshot &formats) const {
    if (!formats.count(gnome_files_) || !formats.count(uri_list_) || formats.count(kde_cut_)) return false;
    FileOffer reference;
    if (!decode_files(gnome_files, *formats.at(gnome_files_), reference) || reference.cut) return false;
    auto matches = [&](const char *name, Atom atom) {
        FileOffer other;
        if (!decode_files(name, *formats.at(atom), other) || other.cut || other.files.size() != reference.files.size()) return false;
        for (size_t i = 0; i < other.files.size(); ++i)
            if (other.files[i].path != reference.files[i].path) return false;
        return true;
    };
    return matches(uri_files, uri_list_) && (!formats.count(szponter_files_) || matches(native_files, szponter_files_));
}

void X11Backend::request_snapshot(XID manager, XID source, const std::vector<XID> &requested,
                                  SnapshotCallback callback, const void *recipient) {
    if (!callback) return;
    if (!manager || !selection_current(source)) return callback({});
    auto choices = text_preferences();
    choices.emplace_back(png_, png_format);
    for (auto file : {gnome_files_, uri_list_, szponter_files_}) choices.emplace_back(file, "");
    if (!requested.empty()) {
        choices.erase(std::remove_if(choices.begin(), choices.end(), [&](const auto &choice) {
            return std::find(requested.begin(), requested.end(), choice.first) == requested.end();
        }), choices.end());
    }
    if (choices.empty()) return callback({});
    request_data(clipboard_, manager, std::move(choices), {}, recipient, true, source, std::move(callback));
}

void X11Backend::paste_text(void *handle, PasteCallback callback, const void *recipient) {
    paste_text(handle, std::move(callback), recipient, Channel::Clipboard);
}

void X11Backend::paste_text(void *handle, PasteCallback callback, const void *recipient, Channel channel) {
    if (!callback) return;
    auto *window = static_cast<X11WindowData *>(handle);
    request_data(channel == Channel::Primary ? XA_PRIMARY : clipboard_, window ? window->x_win : None,
        text_preferences(),
        [cb = std::move(callback)](std::optional<SelectionData> data) {
            if (data) cb(std::move(data->bytes));
            else cb(std::nullopt);
        }, recipient, true);
}

void X11Backend::paste_data(void *handle, const std::vector<std::string> &preferences,
                            SelectionCallback callback, const void *recipient) {
    Preferences choices;
    if (dpy_) for (const auto &name : preferences)
        choices.emplace_back(XInternAtom(dpy_, name.c_str(), False), name);
    auto *window = static_cast<X11WindowData *>(handle);
    request_data(clipboard_, window ? window->x_win : None, std::move(choices), std::move(callback), recipient, false);
}

void X11Backend::request_data(XID selection, XID window, Preferences choices, SelectionCallback callback,
                              const void *recipient, bool text, XID source, SnapshotCallback saving, XID time) {
    if (!callback && !saving) return;
    auto fail = [&] {
        if (saving) saving({});
        else callback(std::nullopt);
    };
    auto owner = dpy_ && window ? XGetSelectionOwner(dpy_, selection) : None;
    if (!owner || (source && owner != source)) return fail();
    const auto &local = offer(selection);
    if (!saving && owner == local.owner) {
        for (const auto &[atom, name] : choices) {
            auto entry = local.formats.find(atom);
            if (entry == local.formats.end()) continue;
            if (!text && atom != text_atom_) return callback(SelectionData{owner, name, *entry->second});
            auto decoded = decode_text(atom, *entry->second);
            if (decoded) return callback(SelectionData{owner, name, std::move(*decoded)});
        }
        return callback(std::nullopt);
    }
    if (incoming_.size() >= transfer_limit) return fail();

    // Even a failed SelectionNotify (property=None) identifies its requestor.
    // A private window per operation also isolates late chunks after cancellation.
    auto id = XCreateSimpleWindow(dpy_, root_, 0, 0, 1, 1, 0, 0, 0);
    if (!id) return fail();
    XSelectInput(dpy_, id, PropertyChangeMask);
    // XDND already negotiated the target in Enter/Position. Convert at Drop time.
    bool drop = selection == xdnd_.selection;
    auto target = drop ? uri_list_ : targets_;
    auto deadline = Clock::now() + (saving || drop ? std::chrono::seconds(5) : idle_limit);
    incoming_.emplace(id, Incoming{selection, window, owner, recipient, std::move(callback),
                                   std::move(choices), text, std::move(saving), target, None, false, 0, {},
                                   deadline, {}, drop ? drag_limit : clipboard_limit});
    XConvertSelection(dpy_, selection, target, clipboard_data_, id, time);
    XFlush(dpy_);
}

void X11Backend::finish_paste(Window_X11 id, PasteResult result) {
    auto it = incoming_.find(id);
    if (it == incoming_.end()) return;
    auto &in = it->second;
    if (in.saving) {
        ClipboardSnapshot formats;
        if (result && in.text) formats = text_formats(std::move(*result));
        else if (result) {
            in.remaining -= result->size();
            in.staged.emplace(in.target, std::make_shared<const std::string>(std::move(*result)));
            in.preferences.erase(in.preferences.begin());
            if (!in.preferences.empty() && in.remaining && Clock::now() < in.deadline) {
                in.target = in.preferences.front().first;
                in.type = None;
                in.incremental = false;
                in.minimum = 0;
                in.bytes.clear();
                XConvertSelection(dpy_, in.selection, in.target, clipboard_data_, id, CurrentTime);
                XFlush(dpy_);
                return;
            }
            if (in.preferences.empty() && ((in.staged.size() == 1 && in.staged.count(png_)) || file_copy(in.staged)))
                formats = std::move(in.staged);
        }
        auto saved = std::move(in.saving);
        auto deadline = in.deadline;
        incoming_.erase(it);
        XDestroyWindow(dpy_, id);
        XFlush(dpy_);
        if (Clock::now() >= deadline) formats.clear();
        return saved(std::move(formats));
    }
    auto callback = std::move(it->second.callback);
    std::optional<SelectionData> data;
    if (result) for (const auto &[atom, name] : it->second.preferences) {
        if (atom != it->second.target) continue;
        data = SelectionData{it->second.owner, name, std::move(*result)};
        break;
    }
    incoming_.erase(it);
    XDestroyWindow(dpy_, id);
    XFlush(dpy_);
    callback(std::move(data));
}

void X11Backend::cancel_pastes(const void *recipient) {
    std::vector<Window_X11> pending;
    for (const auto &[id, paste] : incoming_)
        if (paste.recipient == recipient) pending.push_back(id);
    for (auto id : pending) finish_paste(id);
}

void X11Backend::stop_send(TransferKey key) {
    outgoing_.erase(key);
    auto next = outgoing_.lower_bound({key.first, None});
    if (next != outgoing_.end() && next->first.first == key.first) return;
    auto mask = added_masks_.find(key.first);
    if (mask == added_masks_.end()) return;
    if (mask->second) {
        PeerRequests peer(dpy_);
        XWindowAttributes attrs{};
        if (XGetWindowAttributes(dpy_, key.first, &attrs))
            XSelectInput(dpy_, key.first, attrs.your_event_mask & ~mask->second);
    }
    added_masks_.erase(mask);
}

void X11Backend::release_selection(XID selection) {
    auto &current = offer(selection);
    if (current.owner && current.owner != current.publisher) XDestroyWindow(dpy_, current.owner);
    current = {};
    if (selection == clipboard_) {
        save_manager_ = None;
        save_targets_.clear();
        selection_cleared_ = {};
    }
    // The same requestor can read both selections on different properties.
    for (auto it = outgoing_.begin(); it != outgoing_.end();) {
        auto send = it++;
        if (send->second.selection == selection) stop_send(send->first);
    }
}

bool X11Backend::presentation_event(const XEvent &event) {
    if (event.type != shm_event_) return false;
    const auto &done = reinterpret_cast<const XShmCompletionEvent &>(event);
    if (done.send_event || done.display != dpy_ || done.major_code != shm_opcode_ || done.offset) return true;
    auto it = windows_.find(done.drawable);
    if (it == windows_.end() || !it->second->presentation) return true;
    auto &pool = *it->second->presentation;
    for (auto &b : pool.buffers) {
        // The expanded X request serial identifies the exact submission,
        // even across image generations that reuse the same segment XID.
        if (!b.request.display || b.request.failed || b.info.shmseg != done.shmseg ||
            b.request.serial != done.serial) continue;
        b.request.finish();
        if (!pool.deferred.is_empty()) {
            // Repaint from current window state; never retain a borrowed surface.
            it->second->ui_window->invalidate_window(pool.deferred);
            pool.deferred = {};
        }
        break;
    }
    return true;
}

int X11Backend::presentation_timeout() {
    if (!has_shm_) return -1;
    auto now = Clock::now();
    int wait = -1;
    for (auto &[id, data] : windows_) {
        auto &pool = data->presentation;
        if (pool && pool->expired(now)) {
            pool.reset();
            data->shm_disabled = true;
            data->ui_window->invalidate_window(Rect{{0, 0}, data->size});
            wait = 0;
        }
        if (data->shm_disabled || !data->ui_window) continue;
        // Application computes the poll timeout *before* rendering. Include
        // the first submission even when no request is outstanding yet.
        if (data->ui_window->needs_redraw() && data->ui_window->is_visible() && wait < 0)
            wait = X11WindowData::Presentation::timeout.count();
        if (!pool) continue;
        for (const auto &b : pool->buffers) {
            if (!b.request.display) continue;
            int ms = std::chrono::duration_cast<std::chrono::milliseconds>(b.deadline - now).count() + 1;
            if (wait < 0 || ms < wait) wait = ms;
        }
    }
    return wait;
}

int X11Backend::clipboard_timeout() {
    auto now = Clock::now();
    // Check peers without changing their event masks (also used by INCR).
    if (drag_offer_.owner && now >= drag_.check) {
        drag_.check = now + std::chrono::milliseconds(250);
        bool alive = XGetSelectionOwner(dpy_, xdnd_.selection) == drag_offer_.owner;
        if (alive && drag_.target) {
            PeerRequests peer(dpy_);
            XWindowAttributes attrs{};
            alive = XGetWindowAttributes(dpy_, drag_.target, &attrs) && attrs.map_state == IsViewable;
        }
        if (!alive) end_drag();
    }
    if (drag_offer_.owner && now >= drag_.deadline) end_drag();
    if (drop_.source && !drop_.converting && now >= drop_.check) {
        drop_.check = now + std::chrono::milliseconds(250);
        if (XGetSelectionOwner(dpy_, xdnd_.selection) != drop_.source) end_drop();
    }
    if (drop_.source && !drop_.converting && now >= drop_.deadline) end_drop();
    for (auto it = outgoing_.begin(); it != outgoing_.end();) {
        auto current = it++;
        if (current->second.deadline <= now) stop_send(current->first);
    }
    bool check = (!incoming_.empty() || saving_clipboard()) && now >= owner_check_;
    std::optional<XID> clipboard_owner, primary_owner;
    auto owner_for = [&](XID selection) {
        if (selection == xdnd_.selection) return XGetSelectionOwner(dpy_, selection);
        auto &cached = selection == XA_PRIMARY ? primary_owner : clipboard_owner;
        if (!cached) cached = XGetSelectionOwner(dpy_, selection);
        return *cached;
    };
    if (saving_clipboard()) {
        auto owner = check ? owner_for(clipboard_) : None;
        // A manager may take CLIPBOARD with a fresh XID before replying.
        // Retain the requestor until SAVE_TARGETS completes or times out.
        bool replaced = check && (!owner || XGetSelectionOwner(dpy_, manager_atom_) != save_manager_);
        if (replaced || now >= save_deadline_) release_selection(clipboard_);
    }
    if (check) owner_check_ = now + std::chrono::milliseconds(250);
    std::vector<Window_X11> expired;
    for (const auto &[id, paste] : incoming_) {
        if (paste.deadline <= now || (check && paste.owner != owner_for(paste.selection)))
            expired.push_back(id);
    }
    for (auto id : expired) finish_paste(id);
    int wait = presentation_timeout();
    // Synchronous Xlib calls may already have consumed the fd's readable bytes.
    if (XPending(dpy_)) return 0;
    if (incoming_.empty() && outgoing_.empty() && !saving_clipboard() && !drag_offer_.owner && !drop_.source) return wait;
    return wait < 0 ? 25 : std::min(wait, 25);
}

void X11Backend::retry_text(Window_X11 id) {
    auto &in = incoming_.at(id);
    // A manager must see TARGETS before deciding whether this is a file
    // offer. Only retry after a refusal or the last chunk, never mid-INCR.
    if (!in.text || (in.saving && in.target == targets_) || Clock::now() >= in.deadline ||
        XGetSelectionOwner(dpy_, in.selection) != in.owner) return finish_paste(id);
    if (in.target != targets_) in.preferences.erase(in.preferences.begin());
    if (in.preferences.empty()) return finish_paste(id);
    in.target = in.preferences.front().first;
    in.type = None;
    in.incremental = false;
    in.minimum = 0;
    in.bytes.clear();
    XConvertSelection(dpy_, in.selection, in.target, clipboard_data_, id, CurrentTime);
    XFlush(dpy_);
}

void X11Backend::receive_property(Window_X11 id) {
    auto &in = incoming_.at(id);
    Property p;
    const bool targets = in.target == targets_;
    const size_t words = targets ? 256 : (in.remaining - in.bytes.size() + 3) / 4;
    if (XGetWindowProperty(dpy_, id, clipboard_data_, 0, words, True, AnyPropertyType,
                           &p.type, &p.format, &p.count, &p.more, &p.data) != Success ||
        p.more || (p.count && !p.data)) return finish_paste(id);
    if (in.saving || in.selection == xdnd_.selection) {
        if (Clock::now() >= in.deadline) return finish_paste(id);
    } else in.deadline = Clock::now() + idle_limit;
    if (targets) {
        if (p.type != XA_ATOM || p.format != 32 || !p.count) return finish_paste(id);
        auto atoms = reinterpret_cast<const Atom *>(p.data);
        auto offered = [&](Atom type) { return std::find(atoms, atoms + p.count, type) != atoms + p.count; };
        if (in.text && !in.saving) {
            in.preferences.erase(std::remove_if(in.preferences.begin(), in.preferences.end(),
                [&](const auto &choice) { return !offered(choice.first); }), in.preferences.end());
        }
        if (in.saving) {
            if (offered(kde_cut_)) return finish_paste(id);
            const bool files = offered(gnome_files_) || offered(uri_list_) || offered(szponter_files_);
            // Inspect the complete TARGETS even for restricted SAVE_TARGETS.
            // Never downgrade a partial file offer to plain text or URI alone.
            in.preferences.erase(std::remove_if(in.preferences.begin(), in.preferences.end(), [&](const auto &choice) {
                auto type = choice.first;
                bool file = type == gnome_files_ || type == uri_list_ || type == szponter_files_;
                return files != file || !offered(type);
            }), in.preferences.end());
            if (files && in.preferences.size() != (offered(szponter_files_) ? 3u : 2u)) return finish_paste(id);
            // PNG is a standalone binary representation, never a text alias.
            const bool image = !files && std::any_of(in.preferences.begin(), in.preferences.end(),
                [&](const auto &choice) { return choice.first == png_; });
            if (image) in.preferences = {{png_, png_format}};
            in.text = !files && !image;
        }
        for (const auto &choice : in.preferences) {
            Atom target = choice.first;
            if (!offered(target)) continue;
            in.target = target;
            XConvertSelection(dpy_, in.selection, target, clipboard_data_, id, CurrentTime);
            XFlush(dpy_);
            return;
        }
        return finish_paste(id);
    }
    if (p.type == incr_ && !in.incremental) {
        if (p.format != 32 || p.count != 1) return finish_paste(id);
        in.minimum = *reinterpret_cast<unsigned long *>(p.data);
        if (in.minimum > in.remaining) return finish_paste(id);
        in.incremental = true;
        return;
    }
    const bool compatible = in.target == text_atom_ ?
        (p.type == utf8_ || p.type == mime_utf8_ || p.type == plain_ || p.type == compound_text_ || p.type == XA_STRING) :
        p.type == in.target;
    if (!compatible || (in.type && in.type != p.type) || p.format != 8) {
        if (!in.incremental && p.type != incr_) return retry_text(id);
        return finish_paste(id);
    }
    if (p.count > in.remaining - in.bytes.size()) return finish_paste(id);
    in.type = p.type;
    if (p.count) {
        try {
            if (in.target == png_ && in.bytes.empty() && in.minimum) in.bytes.reserve(in.minimum);
            in.bytes.append(reinterpret_cast<const char *>(p.data), p.count);
        } catch (const std::bad_alloc &) {
            return finish_paste(id);
        }
        if (in.incremental) return;
    }
    if (in.bytes.size() < in.minimum || XGetSelectionOwner(dpy_, in.selection) != in.owner)
        return finish_paste(id);
    if (in.target == png_ && !png_signature(in.bytes)) return finish_paste(id);
    if (in.saving && in.target == gnome_files_) {
        std::string_view action(in.bytes);
        if (take_line(action) != "copy") return finish_paste(id);
    }
    // INCR can split a character or a COMPOUND_TEXT charset designation.
    if (in.text || in.target == text_atom_) {
        auto decoded = decode_text(in.type, std::move(in.bytes));
        if (!decoded) return retry_text(id);
        if (XGetSelectionOwner(dpy_, in.selection) != in.owner) return finish_paste(id);
        return finish_paste(id, std::move(decoded));
    }
    finish_paste(id, std::move(in.bytes));
}

void X11Backend::pump_clipboard() {
    for (int budget = 256; budget && saving_clipboard() && XPending(dpy_); --budget) {
        XEvent event;
        XNextEvent(dpy_, &event);
        if (!presentation_event(event)) clipboard_event(event);
    }
}

bool X11Backend::clipboard_event(const XEvent &event) {
    if (event.type == SelectionClear && event.xselectionclear.selection == XA_PRIMARY) {
        if (event.xselectionclear.window == primary_offer_.owner &&
            XGetSelectionOwner(dpy_, XA_PRIMARY) != primary_offer_.owner) release_selection(XA_PRIMARY);
        return true;
    }
    if (event.type == SelectionClear && event.xselectionclear.selection == clipboard_) {
        if (event.xselectionclear.window == clipboard_offer_.owner && !selection_current(clipboard_offer_.owner)) {
            // Taking CLIPBOARD precedes the SAVE_TARGETS reply. Keep the
            // requestor alive for that last event, bounded by save_deadline_.
            if (saving_clipboard()) return true;
            auto cleared = std::move(selection_cleared_);
            release_selection(clipboard_);
            if (cleared) cleared();
        }
        return true;
    }
    if (event.type == DestroyNotify) {
        auto id = event.xdestroywindow.window;
        std::vector<TransferKey> sends;
        for (const auto &[key, transfer] : outgoing_) {
            (void)transfer;
            if (key.first == id) sends.push_back(key);
        }
        added_masks_.erase(id);
        for (const auto &key : sends) stop_send(key);
        return false;
    }
    if (event.type == SelectionNotify) {
        const auto &s = event.xselection;
        if (saving_clipboard() && s.requestor == clipboard_offer_.owner && s.selection == manager_atom_ &&
            s.target == save_atom_ && (!s.property || s.property == save_property_)) {
            release_selection(clipboard_);
            return true;
        }
        auto it = incoming_.find(s.requestor);
        if (it == incoming_.end()) return false;
        auto &in = it->second;
        if (in.incremental || s.selection != in.selection || s.target != in.target ||
            XGetSelectionOwner(dpy_, in.selection) != in.owner) finish_paste(s.requestor);
        else if (!s.property) retry_text(s.requestor);
        else if (s.property == clipboard_data_) receive_property(s.requestor);
        else finish_paste(s.requestor);
        return true;
    }
    if (event.type == PropertyNotify) {
        const auto &p = event.xproperty;
        auto in = incoming_.find(p.window);
        // A local SAVE_TARGETS conversion can be both sender and receiver.
        if (in != incoming_.end() && p.state != PropertyDelete) {
            if (!in->second.incremental && p.atom == clipboard_data_) return true;
            if (in->second.incremental && p.atom == clipboard_data_ && p.state == PropertyNewValue)
                receive_property(p.window);
            return true;
        }
        TransferKey key{p.window, p.atom};
        auto it = outgoing_.find(key);
        if (it == outgoing_.end() || p.state != PropertyDelete) return false;
        auto &out = it->second;
        if (out.offset == out.bytes->size()) {
            bool ok;
            {
                PeerRequests peer(dpy_);
                XChangeProperty(dpy_, p.window, p.atom, out.type, 8, PropModeReplace, nullptr, 0);
                ok = peer.ok();
            }
            if (ok) stop_send(key);
            else stop_send(key);
            return true;
        }
        size_t n = std::min(chunk_size(dpy_), out.bytes->size() - out.offset);
        bool ok;
        {
            PeerRequests peer(dpy_);
            XChangeProperty(dpy_, p.window, p.atom, out.type, 8, PropModeReplace,
                            reinterpret_cast<const unsigned char *>(out.bytes->data() + out.offset), n);
            ok = peer.ok();
        }
        if (!ok) stop_send(key);
        else {
            out.offset += n;
            out.deadline = Clock::now() + idle_limit;
        }
        return true;
    }
    if (event.type != SelectionRequest) return false;
    const auto &r = event.xselectionrequest;
    if (r.selection != clipboard_ && r.selection != XA_PRIMARY && r.selection != xdnd_.selection) return false;
    const auto &published = offer(r.selection);
    Atom property = r.property ? r.property : r.target;
    XEvent reply{};
    reply.xselection = {SelectionNotify, 0, True, dpy_, r.requestor, r.selection, r.target, None, r.time};
    bool ok;
    std::vector<TransferKey> started;
    auto request_time_valid = [&] {
        if (r.time == CurrentTime || !published.timestamp) return true;
        return static_cast<int32_t>(static_cast<uint32_t>(r.time) -
                                    static_cast<uint32_t>(published.timestamp)) >= 0;
    };
    auto convert = [&](Atom target, Atom destination) {
        if (!destination || outgoing_.count({r.requestor, destination})) return false;
        if (target == targets_) {
            std::vector<Atom> types{targets_ , multiple_, timestamp_};
            for (const auto &entry : published.formats) types.push_back(entry.first);
            XChangeProperty(dpy_, r.requestor, destination, XA_ATOM, 32, PropModeReplace,
                            reinterpret_cast<const unsigned char *>(types.data()), types.size());
            return true;
        }
        if (target == timestamp_) {
            unsigned long value = published.timestamp;
            XChangeProperty(dpy_, r.requestor, destination, XA_INTEGER, 32, PropModeReplace,
                            reinterpret_cast<const unsigned char *>(&value), 1);
            return true;
        }
        if (!published.formats.count(target)) return false;
        Atom type = target;
        auto bytes = published.formats.at(target);
        if (target == text_atom_) {
            type = utf8_;
            auto compound = published.formats.find(compound_text_);
            if (compound != published.formats.end()) {
                type = compound_text_;
                bytes = compound->second;
            }
        }
        unsigned long length = bytes->size();
        if (length <= chunk_size(dpy_)) {
            XChangeProperty(dpy_, r.requestor, destination, type, 8, PropModeReplace,
                            reinterpret_cast<const unsigned char *>(bytes->data()), length);
            return true;
        }
        if (outgoing_.size() >= transfer_limit) return false;
        if (!added_masks_.count(r.requestor)) {
            XWindowAttributes attrs{};
            if (XGetWindowAttributes(dpy_, r.requestor, &attrs)) {
                long extra = (PropertyChangeMask | StructureNotifyMask) & ~attrs.your_event_mask;
                added_masks_[r.requestor] = extra;
                if (extra) XSelectInput(dpy_, r.requestor, attrs.your_event_mask | extra);
            }
        }
        if (!added_masks_.count(r.requestor)) return false;
        TransferKey key{r.requestor, destination};
        outgoing_.emplace(key, Outgoing{r.selection, bytes, type, 0, Clock::now() + idle_limit});
        started.push_back(key);
        XChangeProperty(dpy_, r.requestor, destination, incr_, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(&length), 1);
        return true;
    };
    {
        PeerRequests peer(dpy_);
        bool owner_ok = r.owner == published.owner && !published.formats.empty() && request_time_valid();
        if (owner_ok && r.target == multiple_) {
            Property pairs;
            if (r.property && XGetWindowProperty(dpy_, r.requestor, r.property, 0, 512, False,
                                                 static_cast<Atom>(atom_pair_), &pairs.type, &pairs.format, &pairs.count,
                                                 &pairs.more, &pairs.data) == Success &&
                !pairs.more && pairs.type == atom_pair_ && pairs.format == 32 &&
                pairs.count >= 2 && !(pairs.count & 1) && pairs.count <= 512) {
                auto atoms = reinterpret_cast<const Atom *>(pairs.data);
                std::set<Atom> properties;
                bool valid = true;
                for (unsigned long i = 0; i < pairs.count; i += 2)
                    if (!atoms[i + 1] || !properties.insert(atoms[i + 1]).second ||
                        atoms[i] == multiple_) valid = false;
                if (valid) {
                    for (unsigned long i = 0; i < pairs.count; i += 2)
                        if (!convert(atoms[i], atoms[i + 1])) const_cast<Atom *>(atoms)[i + 1] = None;
                    XChangeProperty(dpy_, r.requestor, r.property, static_cast<Atom>(atom_pair_), 32, PropModeReplace,
                                    reinterpret_cast<const unsigned char *>(atoms), pairs.count);
                    reply.xselection.property = r.property;
                }
            }
        } else if (owner_ok && r.target != multiple_ && convert(r.target, property)) {
            reply.xselection.property = property;
        }
        if (!peer.ok()) reply.xselection.property = None;
        XSendEvent(dpy_, r.requestor, False, NoEventMask, &reply);
        ok = peer.ok();
    }
    if (!ok) for (const auto &key : started) stop_send(key);
    return true;
}

static KeyModifiers modifiers(unsigned int state) {
    return {(state & ShiftMask) != 0, (state & ControlMask) != 0,
            (state & Mod1Mask) != 0, (state & Mod4Mask) != 0};
}

static KeyModifiers lookup_key(XKeyEvent &event, KeySym &symbol) {
    unsigned consumed = 0;
    if (event.keycode)
        XkbLookupKeySym(event.display, event.keycode, event.state, &consumed, &symbol);
    // Only remove modifiers used by this key's XKB type. Keep Shift for selection.
    return modifiers(event.state & ~(consumed & (ControlMask | Mod1Mask | Mod4Mask)));
}

static char32_t symbol_character(KeySym symbol) {
    if (IsModifierKey(symbol)) return 0;
    unsigned cp = KeySymToUcs4(symbol);
    if (symbol >= XK_KP_0 && symbol <= XK_KP_9) cp = '0' + symbol - XK_KP_0;
    if (symbol >= XK_KP_Multiply && symbol <= XK_KP_Divide) cp = symbol & 0x7f;
    if (symbol == XK_KP_Space) cp = ' ';
    if (symbol == XK_KP_Equal) cp = '=';
    return cp >= 32 && cp != 127 ? cp : 0;
}

struct Accent {
    KeySym key;
    char32_t spacing, combining;
    std::u32string_view aliases;
};

static constexpr Accent accents[] = {
    {XK_dead_acute,       U'´', 0x0301, U"'"},
    {XK_dead_grave,       U'`', 0x0300, U""},
    {XK_dead_circumflex,  U'^', 0x0302, U""},
    {XK_dead_tilde,       U'~', 0x0303, U""},
    {XK_dead_diaeresis,   U'¨', 0x0308, U"\""},
    {XK_dead_abovedot,    U'˙', 0x0307, U"."},
    {XK_dead_ogonek,      U'˛', 0x0328, U";,"},
    {XK_dead_cedilla,     U'¸', 0x0327, U","},
    {XK_dead_stroke,      U'/', 0,      U""},
    {XK_dead_caron,       U'ˇ', 0x030c, U"v"},
    {XK_dead_macron,      U'¯', 0x0304, U"-_"},
    {XK_dead_breve,       U'˘', 0x0306, U"U"},
    {XK_dead_abovering,   U'˚', 0x030a, U"o°"},
    {XK_dead_doubleacute, U'˝', 0x030b, U"="},
    {XK_dead_belowdot,    U'.', 0x0323, U"!"},
};

static const Accent *dead_accent(KeySym symbol) {
    for (const auto &accent : accents)
        if (symbol == accent.key) return &accent;
    return nullptr;
}

static char32_t accented(const Accent &accent, char32_t base) {
    if (base == U' ') return accent.spacing;
    // Stroke letters have no canonical decomposition in Unicode.
    if (accent.key == XK_dead_stroke) {
        constexpr std::u32string_view bases = U"LlOoDdHhTt";
        auto at = bases.find(base);
        return at == bases.npos ? 0 : U"ŁłØøĐđĦħŦŧ"[at];
    }
    hb_codepoint_t result;
    return hb_unicode_compose(hb_unicode_funcs_get_default(), base, accent.combining, &result)
        ? result : 0;
}

static char32_t compose_pair(char32_t mark, char32_t base) {
    for (const auto &accent : accents) {
        if (mark != accent.spacing && accent.aliases.find(mark) == accent.aliases.npos) continue;
        if (auto cp = accented(accent, base)) return cp;
    }
    return 0;
}

static std::string literal_prefix(const X11WindowData::Composition &state) {
    std::string text;
    if (auto accent = dead_accent(state.starter)) text = Utf8::encode(accent->spacing);
    for (auto cp : state.prefix) text += Utf8::encode(cp);
    return text;
}

static std::string compose_text(X11WindowData::Composition &state, KeySym symbol) {
    const auto *dead = dead_accent(symbol);
    if (symbol == XK_Multi_key || !state.starter) {
        auto text = literal_prefix(state);
        state = {symbol, {}};
        return text;
    }
    if (auto accent = dead_accent(state.starter)) {
        state = {};
        if (dead == accent) return Utf8::encode(accent->spacing);
        if (dead) {
            state.starter = symbol;
            return Utf8::encode(accent->spacing);
        }
        auto base = symbol_character(symbol);
        if (auto cp = accented(*accent, base)) return Utf8::encode(cp);
        return Utf8::encode(accent->spacing) + Utf8::encode(base);
    }

    state.prefix += dead ? dead->spacing : symbol_character(symbol);
    if (state.prefix.size() == 1) return {};
    static constexpr struct { std::u32string_view keys; char32_t result; } sequences[] = {
        {U"..", U'…'}, {U"--.", U'–'}, {U"---", U'—'}, {U"<<", U'«'}, {U">>", U'»'},
        {U",\"", U'„'}, {U"\",", U'„'}, {U"<\"", U'“'}, {U"\"<", U'“'},
        {U">\"", U'”'}, {U"\">", U'”'}, {U"<'", U'‘'}, {U"'>", U'’'},
        {U"'<", U'‘'}, {U">'", U'’'}, {U",'", U'‚'}, {U"  ", U'\u00a0'},
        {U"oc", U'©'}, {U"co", U'©'}, {U"or", U'®'}, {U"ro", U'®'}, {U"tm", U'™'},
        {U"=e", U'€'}, {U"e=", U'€'}, {U"C=", U'€'}, {U"+-", U'±'}, {U"xx", U'×'},
        {U"->", U'→'}, {U"<-", U'←'}, {U"!=", U'≠'}, {U"<=", U'≤'}, {U">=", U'≥'},
        {U"12", U'½'}, {U"14", U'¼'}, {U"34", U'¾'}, {U"oo", U'°'}, {U"ss", U'ß'},
        {U"ae", U'æ'}, {U"AE", U'Æ'}, {U"oe", U'œ'}, {U"OE", U'Œ'},
    };
    for (const auto &seq : sequences) {
        if (seq.keys.substr(0, state.prefix.size()) != state.prefix) continue;
        if (seq.keys.size() > state.prefix.size()) return {};
        state = {};
        return Utf8::encode(seq.result);
    }
    char32_t cp = 0;
    if (state.prefix.size() == 2) {
        auto a = state.prefix[0], b = state.prefix[1];
        cp = compose_pair(a, b);
        if (!cp) cp = compose_pair(b, a);
    }
    auto text = cp ? Utf8::encode(cp) : literal_prefix(state);
    state = {};
    return text;
}

static int hex_digit(KeySym symbol) {
    if (symbol >= XK_0 && symbol <= XK_9) return symbol - XK_0;
    if (symbol >= XK_KP_0 && symbol <= XK_KP_9) return symbol - XK_KP_0;
    if (symbol >= XK_a && symbol <= XK_f) return symbol - XK_a + 10;
    if (symbol >= XK_A && symbol <= XK_F) return symbol - XK_A + 10;
    return -1;
}

static std::string unicode_text(X11WindowData::Composition &state, XKeyEvent &event, KeySym symbol) {
    if (symbol == XK_Escape) {
        state = {};
    } else if (symbol == XK_BackSpace) {
        if (state.invalid_tail) --state.invalid_tail;
        else if (state.digits) {
            state.value >>= 4;
            --state.digits;
        }
    } else if (symbol == XK_Return || symbol == XK_KP_Enter || symbol == XK_space || symbol == XK_KP_Space) {
        const auto cp = state.value;
        const bool complete = state.digits && !state.invalid_tail;
        state = {};
        // Reject invalid scalars before encode() substitutes U+FFFD, and
        // never inject terminal controls such as CR or ESC as text.
        if (complete && cp >= 0x20 && !(cp >= 0x7f && cp <= 0x9f) &&
            !(cp >= 0xd800 && cp <= 0xdfff) && cp <= 0x10ffff)
            return Utf8::encode(cp);
    } else {
        int digit = hex_digit(symbol);
        if (digit < 0 && (event.state & ShiftMask)) {
            // The user may still be holding Ctrl+Shift on the number row.
            auto plain = event;
            plain.state &= ~(ShiftMask | ControlMask);
            KeySym base = NoSymbol;
            lookup_key(plain, base);
            digit = hex_digit(base);
        }
        // Keep consuming malformed input through the terminator. Backspace
        // can repair it without ever committing a truncated prefix.
        if (state.invalid_tail || digit < 0 || state.digits == 6) ++state.invalid_tail;
        else {
            state.value = (state.value << 4) | digit;
            ++state.digits;
        }
    }
    return {};
}

enum class KeyRoute { Normal, Local, Unicode, Consumed };

// Reserve supported sequences before XIM can consume the starter or discard
// a failed prefix. Synthetic XIM commits (keycode 0) always go through Xlib.
static KeyRoute route_key(XKeyEvent &event, X11WindowData &data) {
    auto code = event.keycode;
    if (!code || code >= data.local_keys.size()) return KeyRoute::Normal;
    bool local = data.local_keys[code];
    data.local_keys.reset(code);
    if (event.type == KeyRelease) return local ? KeyRoute::Consumed : KeyRoute::Normal;

    KeySym symbol = NoSymbol;
    auto mods = lookup_key(event, symbol);
    auto &state = data.compose;
    if (IsModifierKey(symbol)) return KeyRoute::Normal;
    if (mods.ctrl && mods.shift && !mods.alt && !mods.meta && !(event.state & Mod5Mask) &&
        (symbol == XK_u || symbol == XK_U)) {
        reset_input_context(data);
        state = {};
        state.unicode = true;
        data.local_keys.set(code);
        return KeyRoute::Consumed;
    }
    if (state.unicode) {
        data.local_keys.set(code);
        return KeyRoute::Unicode;
    }
    if (state.starter && (symbol == XK_Escape || symbol == XK_BackSpace)) {
        state = {};
        data.local_keys.set(code);
        return KeyRoute::Consumed;
    }
    if (mods.ctrl || mods.meta || mods.alt) {
        state = {};
        return KeyRoute::Normal;
    }
    if (symbol == XK_Multi_key || dead_accent(symbol) || (state.starter && symbol_character(symbol))) {
        data.local_keys.set(code);
        return KeyRoute::Local;
    }
    if (state.starter) {
        // Commit the prefix before a navigation or function key.
        auto text = literal_prefix(state);
        state = {};
        if (!text.empty() && data.ui_window) {
            KeyEvent commit(EventType::KeyDown, 0, NoSymbol, std::move(text), {});
            data.ui_window->handle_backend_event(commit);
        }
    }
    return KeyRoute::Normal;
}

static std::string key_text(XKeyEvent &event, X11WindowData &data, KeySym &symbol, KeyRoute route) {
    if (route == KeyRoute::Local || route == KeyRoute::Unicode) {
        auto text = route == KeyRoute::Unicode ? unicode_text(data.compose, event, symbol)
                                               : compose_text(data.compose, symbol);
        symbol = NoSymbol; // A text commit, never an application accelerator.
        return text;
    }
    // A legacy XIM can discard Latin-2 keysyms under the C locale even
    // though XKB resolved the AltGr level. These are direct Unicode input.
    if ((event.state & Mod5Mask) && KeySymToUcs4(symbol) >= 0x80)
        return Utf8::encode(symbol_character(symbol));
    if (auto ic = static_cast<XIC>(data.input_context)) {
        std::string buffer(64, '\0');
        for (;;) {
            Status status = XLookupNone;
            KeySym result = NoSymbol;
            int n = Xutf8LookupString(ic, &event, buffer.data(), static_cast<int>(buffer.size()), &result, &status);
            if (status == XBufferOverflow && n > static_cast<int>(buffer.size()) && n <= 1024 * 1024) {
                buffer.resize(n);
                continue;
            }
            if (status == XLookupNone || status == XBufferOverflow) {
                symbol = NoSymbol;
                return {};
            }
            if (status == XLookupChars) symbol = NoSymbol;
            else if (result != NoSymbol) symbol = result;
            if ((status == XLookupChars || status == XLookupBoth) && n > 0 &&
                static_cast<size_t>(n) <= buffer.size()) {
                buffer.resize(n);
                if (Utf8::valid(buffer)) {
                    if (Utf8::next(buffer, 0) < buffer.size()) symbol = NoSymbol;
                    return buffer;
                }
            }
            break;
        }
    }
    auto cp = symbol_character(symbol);
    return cp ? Utf8::encode(cp) : std::string{};
}

void X11Backend::pump_events() {
    if (!dpy_) return;

    bool display_changed = false;
    bool activation_changed = false;
    for (int budget = 256; budget && XPending(dpy_) > 0; --budget) {
        XEvent xev;
        XNextEvent(dpy_, &xev);
        if (activation_atom_ && xev.xany.window == root_ &&
            ((xev.type == PropertyNotify && xev.xproperty.atom == activation_atom_) ||
             (xev.type == activation_event_ &&
              reinterpret_cast<const XFixesSelectionNotifyEvent &>(xev).selection == activation_atom_)))
            activation_changed = true;
        if (presentation_event(xev)) continue;

        if (randr_event_ >= 0 && (xev.type == randr_event_ + RRScreenChangeNotify ||
                                  xev.type == randr_event_ + RRNotify)) {
            if (xev.type == randr_event_ + RRScreenChangeNotify) XRRUpdateConfiguration(&xev);
            display_changed = true;
            continue;
        }
        if (xev.type == ClientMessage && xev.xclient.message_type == display_atom_ &&
            xev.xclient.format == 32 && windows_.count(xev.xclient.window)) {
            if (on_display_reply) on_display_reply(xev.xclient.data.l[0], DisplayReply(xev.xclient.data.l[1]));
            continue;
        }

        if (xev.type == MappingNotify || xev.type == xkb_event_) {
            if (xev.type == MappingNotify) XRefreshKeyboardMapping(&xev.xmapping);
            else {
                auto &xkb = *reinterpret_cast<XkbEvent *>(&xev);
                if (xkb.any.xkb_type == XkbStateNotify) {
                    if (raw_event_filter_ && (xkb.state.changed & XkbGroupStateMask)) raw_event_filter_(&xev);
                    continue;
                }
                XkbRefreshKeyboardMapping(&xkb.map);
            }
            if (xev.type == MappingNotify && xev.xmapping.request == MappingPointer) continue;
            for (auto &entry : windows_) reset_composition(*entry.second);
            // Passive shortcut grabs use keycodes. Let the window manager
            // replace them after Xlib has updated its keysym cache.
            if (raw_event_filter_) raw_event_filter_(&xev);
            continue;
        }

        if (!xev.xany.send_event && (xev.type == KeyPress || xev.type == ButtonPress) &&
            windows_.count(xev.xany.window)) {
            unsigned long stamp = xev.type == KeyPress ? xev.xkey.time : xev.xbutton.time;
            XChangeProperty(dpy_, xev.xany.window, user_time_atom_, XA_CARDINAL, 32, PropModeReplace,
                            reinterpret_cast<unsigned char *>(&stamp), 1);
        }
        if (drag_event(xev) || clipboard_event(xev)) continue;
        KeyRoute route = KeyRoute::Normal;
        if (xev.type == KeyPress || xev.type == KeyRelease || xev.type == FocusOut || xev.type == DestroyNotify) {
            auto id = xev.type == DestroyNotify ? xev.xdestroywindow.window : xev.xany.window;
            if (auto target = windows_.find(id); target != windows_.end()) {
                if (xev.type == FocusOut || xev.type == DestroyNotify) reset_composition(*target->second);
                else route = route_key(xev.xkey, *target->second);
            }
        }
        if (route == KeyRoute::Consumed) continue;
        if (route == KeyRoute::Normal) {
            if (XFilterEvent(&xev, None)) continue;
            if (raw_event_filter_ && raw_event_filter_(&xev)) continue;
        }

        auto it = windows_.find(xev.xany.window);
        if (it == windows_.end() || !it->second || !it->second->ui_window) {
            continue;
        }

        X11WindowData *data = it->second;
        Window *ui_win = data->ui_window;

        switch (xev.type) {
            case Expose: {
                PaintEvent pe(Rect{xev.xexpose.x, xev.xexpose.y, xev.xexpose.width, xev.xexpose.height});
                ui_win->handle_backend_event(pe);
                break;
            }
            case ConfigureNotify: {
                if (xev.xconfigure.width != data->size.width || xev.xconfigure.height != data->size.height) {
                    data->presentation.reset();
                    data->resize_pending = true;
                    data->size = Size{xev.xconfigure.width, xev.xconfigure.height};
                    ResizeEvent re(data->size);
                    ui_win->handle_backend_event(re);
                }
                break;
            }
            case MotionNotify: {
                MouseEvent me(EventType::MouseMove, Point{xev.xmotion.x, xev.xmotion.y},
                              MouseButton{}, modifiers(xev.xmotion.state));
                motion_ = &xev;
                ui_win->handle_backend_event(me);
                motion_ = nullptr;
                break;
            }
            case ButtonPress: {
                if (xev.xbutton.button == Button4 || xev.xbutton.button == Button5) {
                    MouseEvent wheel(EventType::MouseWheel, Point{xev.xbutton.x, xev.xbutton.y},
                                     MouseButton{}, modifiers(xev.xbutton.state),
                                     xev.xbutton.button == Button4 ? -1 : 1);
                    ui_win->handle_backend_event(wheel);
                    break;
                }
                MouseButton btn = MouseButton::Left;
                if (xev.xbutton.button == Button2) btn = MouseButton::Middle;
                else if (xev.xbutton.button == Button3) btn = MouseButton::Right;

                MouseEvent me(EventType::MouseDown, Point{xev.xbutton.x, xev.xbutton.y}, btn, modifiers(xev.xbutton.state));
                ui_win->handle_backend_event(me);
                break;
            }
            case ButtonRelease: {
                if (xev.xbutton.button > Button3) break;
                MouseButton btn = MouseButton::Left;
                if (xev.xbutton.button == Button2) btn = MouseButton::Middle;
                else if (xev.xbutton.button == Button3) btn = MouseButton::Right;

                MouseEvent me(EventType::MouseUp, Point{xev.xbutton.x, xev.xbutton.y}, btn, modifiers(xev.xbutton.state));
                ui_win->handle_backend_event(me);
                break;
            }
            case KeyPress: {
                KeySym symbol = NoSymbol;
                auto mods = lookup_key(xev.xkey, symbol);
                auto contents = key_text(xev.xkey, *data, symbol, route);
                if (symbol == NoSymbol && contents.empty()) break;
                if (symbol == NoSymbol) mods = {};
                KeyEvent ke(EventType::KeyDown, route == KeyRoute::Unicode ? 0 : xev.xkey.keycode, static_cast<uint32_t>(symbol),
                            std::move(contents), mods);
                ui_win->handle_backend_event(ke);
                break;
            }
            case KeyRelease: {
                KeySym symbol = NoSymbol;
                auto mods = lookup_key(xev.xkey, symbol);
                KeyEvent ke(EventType::KeyUp, xev.xkey.keycode, symbol, {}, mods);
                ui_win->handle_backend_event(ke);
                break;
            }
            case FocusIn: {
                if (data->input_context) XSetICFocus(static_cast<XIC>(data->input_context));
                Event fe(EventType::GainedFocus);
                ui_win->handle_backend_event(fe);
                break;
            }
            case FocusOut: {
                if (xev.xfocus.mode == NotifyNormal) cancel_window_pastes(data->x_win, true);
                if (data->input_context) XUnsetICFocus(static_cast<XIC>(data->input_context));
                Event fe(EventType::LostFocus);
                ui_win->handle_backend_event(fe);
                break;
            }
            case ClientMessage: {
                const auto &message = xev.xclient;
                if (message.message_type != wm_protocols_ || message.format != 32) break;
                const Atom protocol = message.data.l[0];
                if (protocol == net_wm_ping_ && message.data.l[1] != CurrentTime &&
                    static_cast<unsigned int>(message.data.l[2]) == message.window) {
                    // EWMH: echo all five words, changing only the destination.
                    xev.xclient.window = root_;
                    XSendEvent(dpy_, root_, False, SubstructureRedirectMask | SubstructureNotifyMask, &xev);
                    XFlush(dpy_);
                } else if (protocol == wm_delete_window_) {
                    Event ce(EventType::Close);
                    ui_win->handle_backend_event(ce);
                }
                break;
            }
            default:
                break;
        }
    }
    if (activation_changed) ThemeManager::instance().reconcile_region();
    if (display_changed && on_display_change) on_display_change();
}

} // namespace SzpontUI
