#include <SzpontUI/Platform/X11Backend.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Widgets/Window.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <clocale>
#include <X11/keysym.h>
#include <X11/Xlib.h>
#include <X11/XKBlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <X11/extensions/XShm.h>
#include <cstdio>
#include <cstring>

// Exported by the bundled libX11; shares XIM's legacy Latin-2 and UCS tables.
extern "C" unsigned int KeySymToUcs4(KeySym);

namespace SzpontUI {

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

    static const char *atom_names[] = {
        "WM_DELETE_WINDOW",
        "CLIPBOARD",
        "UTF8_STRING",
        "TARGETS",
        "_SZPONT_CLIPBOARD",
        "INCR",
        "_NET_WM_NAME",
        "_NET_WORKAREA",
        "_NET_WM_WINDOW_TYPE",
        "_NET_WM_WINDOW_TYPE_DIALOG"
    };
    Atom atoms[10] = {};
    XInternAtoms(dpy_, const_cast<char **>(atom_names), 10, False, atoms);
    wm_delete_window_ = atoms[0];
    clipboard_ = atoms[1];
    utf8_ = atoms[2];
    targets_ = atoms[3];
    clipboard_data_ = atoms[4];
    incr_ = atoms[5];
    net_wm_name_ = atoms[6];
    net_workarea_ = atoms[7];
    net_wm_window_type_ = atoms[8];
    net_wm_window_type_dialog_ = atoms[9];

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

    has_shm_ = (XShmQueryExtension(dpy_) == True);
    if (has_shm_) {
        printf("[SzpontUI] MIT-SHM extension is active: using zero-copy shared memory backend.\n");
    } else {
        printf("[SzpontUI] MIT-SHM extension not available: falling back to standard XPutImage.\n");
    }

    return true;
}

void X11Backend::shutdown() {
    if (!dpy_) return;

    while (!windows_.empty()) destroy_window(windows_.begin()->second);
    if (default_cursor_) {
        XFreeCursor(dpy_, static_cast<Cursor>(default_cursor_));
        default_cursor_ = 0;
    }
    if (input_method_) XCloseIM(static_cast<XIM>(input_method_));
    input_method_ = nullptr;
    XCloseDisplay(dpy_);
    dpy_ = nullptr;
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
    XChangeProperty(dpy_, x_win, static_cast<Atom>(net_wm_name_), static_cast<Atom>(utf8_), 8,
                    PropModeReplace, reinterpret_cast<const unsigned char*>(title.data()), title.size());

    Atom protocols[] = { static_cast<Atom>(wm_delete_window_) };
    XSetWMProtocols(dpy_, x_win, protocols, 1);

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

void X11Backend::destroy_window(void *handle) {
    auto data = static_cast<X11WindowData*>(handle);
    if (!data || !dpy_) return;
    if (data->input_context) XDestroyIC(static_cast<XIC>(data->input_context));
    if (clipboard_requestor_ == data->x_win) {
        clipboard_requestor_ = 0;
        paste_callback_ = {};
        clipboard_chunks_.clear();
        clipboard_incremental_ = false;
    }
    if (clipboard_owner_ == data->x_win) clipboard_owner_ = 0;


    if (data->use_shm) {
        auto *shminfo = reinterpret_cast<XShmSegmentInfo*>(data->shm_info);
        if (shminfo) {
            XShmDetach(dpy_, shminfo);
            delete shminfo;
            data->shm_info = nullptr;
        }
        if (data->ximage) {
            XDestroyImage(data->ximage);
            data->ximage = nullptr;
        }
        if (data->shmaddr) {
            shmdt(data->shmaddr);
            data->shmaddr = nullptr;
        }
        data->use_shm = false;
    } else if (data->ximage) {
        data->ximage->data = nullptr;
        XDestroyImage(data->ximage);
        data->ximage = nullptr;
    }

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

    if (data->use_shm) {
        auto *shminfo = reinterpret_cast<XShmSegmentInfo*>(data->shm_info);
        if (shminfo) {
            XShmDetach(dpy_, shminfo);
            delete shminfo;
            data->shm_info = nullptr;
        }
        if (data->ximage) {
            XDestroyImage(data->ximage);
            data->ximage = nullptr;
        }
        if (data->shmaddr) {
            shmdt(data->shmaddr);
            data->shmaddr = nullptr;
        }
        data->use_shm = false;
    } else if (data->ximage) {
        data->ximage->data = nullptr;
        XDestroyImage(data->ximage);
        data->ximage = nullptr;
    }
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

bool X11Backend::keyboard_repeat() const {
    if (!dpy_) return true;
    XKeyboardState state{};
    XGetKeyboardControl(dpy_, &state);
    return state.global_auto_repeat == AutoRepeatModeOn;
}

void X11Backend::set_keyboard_repeat(bool enabled) {
    if (!dpy_) return;
    XKeyboardControl ctrl{};
    ctrl.auto_repeat_mode = enabled ? AutoRepeatModeOn : AutoRepeatModeOff;
    XChangeKeyboardControl(dpy_, KBAutoRepeatMode, &ctrl);
    XFlush(dpy_);
}

void X11Backend::pointer_control(int &accel_num, int &threshold) const {
    accel_num = 2;
    threshold = 4;
    if (!dpy_) return;
    int denom = 1;
    XGetPointerControl(dpy_, &accel_num, &denom, &threshold);
    if (denom > 1) accel_num = std::max(1, accel_num / denom);
}

void X11Backend::set_pointer_control(int accel_num, int threshold) {
    if (!dpy_) return;
    XChangePointerControl(dpy_, True, True, std::clamp(accel_num, 1, 8), 1, std::clamp(threshold, 0, 20));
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
    XMapWindow(dpy_, data->x_win);
    XFlush(dpy_);
}

void X11Backend::hide_window(void *handle) {
    auto data = static_cast<X11WindowData*>(handle);
    if (!data || !dpy_) return;
    XUnmapWindow(dpy_, data->x_win);
    XFlush(dpy_);
}

void X11Backend::present(void *handle, const BitmapSurface &surface, const Rect &dirty_rect) {
    auto data = static_cast<X11WindowData*>(handle);
    if (!data || !dpy_ || dirty_rect.is_empty()) return;

    if (!data->ximage || data->ximage->width != surface.width() || data->ximage->height != surface.height()) {
        if (data->use_shm) {
            auto *shminfo = reinterpret_cast<XShmSegmentInfo*>(data->shm_info);
            if (shminfo) {
                XShmDetach(dpy_, shminfo);
                delete shminfo;
                data->shm_info = nullptr;
            }
            if (data->ximage) {
                XDestroyImage(data->ximage);
                data->ximage = nullptr;
            }
            if (data->shmaddr) {
                shmdt(data->shmaddr);
                data->shmaddr = nullptr;
            }
            data->use_shm = false;
        } else if (data->ximage) {
            data->ximage->data = nullptr;
            XDestroyImage(data->ximage);
            data->ximage = nullptr;
        }

        Visual *visual = DefaultVisual(dpy_, screen_);
        int depth = DefaultDepth(dpy_, screen_);

        if (has_shm_) {
            auto *shminfo = new XShmSegmentInfo();
            memset(shminfo, 0, sizeof(*shminfo));
            data->ximage = XShmCreateImage(
                dpy_, visual, depth, ZPixmap,
                nullptr, shminfo,
                surface.width(), surface.height()
            );
            if (data->ximage) {
                size_t shm_size = (size_t)data->ximage->bytes_per_line * data->ximage->height;
                int shmid = shmget(IPC_PRIVATE, shm_size, IPC_CREAT | 0777);
                if (shmid >= 0) {
                    char *addr = static_cast<char*>(shmat(shmid, nullptr, 0));
                    if (addr != (char*)-1) {
                        shminfo->shmid = shmid;
                        shminfo->shmaddr = addr;
                        shminfo->readOnly = False;
                        data->ximage->data = addr;
                        if (XShmAttach(dpy_, shminfo)) {
                            shmctl(shmid, IPC_RMID, nullptr);
                            data->use_shm = true;
                            data->shm_info = shminfo;
                            data->shmaddr = addr;
                            printf("[SzpontUI] Aktywacja akceleracji MIT-SHM dla okna %dx%d (zero-copy X11 presentation)\n",
                                   surface.width(), surface.height());
                            fflush(stdout);
                        } else {
                            shmdt(addr);
                            shmctl(shmid, IPC_RMID, nullptr);
                        }
                    } else {
                        shmctl(shmid, IPC_RMID, nullptr);
                    }
                }
                if (!data->use_shm) {
                    XDestroyImage(data->ximage);
                    data->ximage = nullptr;
                    delete shminfo;
                    data->shm_info = nullptr;
                }
            } else {
                delete shminfo;
                data->shm_info = nullptr;
            }
        }

        if (!data->ximage) {
            printf("[SzpontUI] Standardowy bufor XPutImage dla okna %dx%d\n",
                   surface.width(), surface.height());
            fflush(stdout);
            data->ximage = XCreateImage(
                dpy_, visual, depth, ZPixmap, 0,
                reinterpret_cast<char*>(const_cast<uint32_t*>(surface.pixels())),
                surface.width(), surface.height(), 32, surface.stride()
            );
        }
    }

    if (!data->ximage) return;

    if (data->use_shm) {
        // Fast copy dirty rectangle into shared memory buffer
        const uint32_t *src_pixels = surface.pixels();
        uint32_t *dst_pixels = reinterpret_cast<uint32_t*>(data->ximage->data);
        int stride_pixels = data->ximage->bytes_per_line / 4;
        int surf_stride_pixels = surface.stride() / 4;

        for (int y = dirty_rect.y; y < dirty_rect.bottom(); ++y) {
            const uint32_t *src_row = src_pixels + y * surf_stride_pixels + dirty_rect.x;
            uint32_t *dst_row = dst_pixels + y * stride_pixels + dirty_rect.x;
            memcpy(dst_row, src_row, dirty_rect.width * sizeof(uint32_t));
        }

        XShmPutImage(
            dpy_, data->x_win, data->gc, data->ximage,
            dirty_rect.x, dirty_rect.y,
            dirty_rect.x, dirty_rect.y,
            dirty_rect.width, dirty_rect.height,
            False
        );
        XFlush(dpy_);
    } else {
        data->ximage->data = reinterpret_cast<char*>(const_cast<uint32_t*>(surface.pixels()));
        XPutImage(
            dpy_, data->x_win, data->gc, data->ximage,
            dirty_rect.x, dirty_rect.y,
            dirty_rect.x, dirty_rect.y,
            dirty_rect.width, dirty_rect.height
        );
        XFlush(dpy_);
    }
}

void X11Backend::set_app_id(void *handle, const std::string &id) {
    auto *data = static_cast<X11WindowData *>(handle);
    if (!dpy_ || !data || id.empty()) return;
    XClassHint hint{const_cast<char *>(id.c_str()), const_cast<char *>(id.c_str())};
    XSetClassHint(dpy_, data->x_win, &hint);
}

void X11Backend::copy_text(void *handle, const std::string &text) {
    auto *data = static_cast<X11WindowData *>(handle);
    if (!dpy_ || !data) return;
    clipboard_text_ = text;
    clipboard_owner_ = data->x_win;
    XSetSelectionOwner(dpy_, clipboard_, data->x_win, CurrentTime);
    XFlush(dpy_);
}

void X11Backend::paste_text(void *handle, std::function<void(const std::string &)> callback) {
    auto *data = static_cast<X11WindowData *>(handle);
    if (!dpy_ || !data) return;
    auto owner = XGetSelectionOwner(dpy_, clipboard_);
    if (!owner) return;
    if (owner == clipboard_owner_) {
        callback(clipboard_text_);
        return;
    }
    clipboard_requestor_ = data->x_win;
    paste_callback_ = std::move(callback);
    clipboard_chunks_.clear();
    clipboard_incremental_ = false;
    XConvertSelection(dpy_, clipboard_, utf8_, clipboard_data_, clipboard_requestor_, CurrentTime);
    XFlush(dpy_);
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

static std::string symbol_text(KeySym symbol, KeySym &dead) {
    if (IsModifierKey(symbol)) return {};
    if (symbol == XK_dead_acute || symbol == XK_dead_ogonek ||
        symbol == XK_dead_abovedot || symbol == XK_dead_stroke) {
        dead = symbol;
        return {};
    }
    unsigned cp = KeySymToUcs4(symbol);
    if (symbol >= XK_KP_0 && symbol <= XK_KP_9) cp = '0' + symbol - XK_KP_0;
    if (symbol >= XK_KP_Multiply && symbol <= XK_KP_Divide) cp = symbol & 0x7f;
    if (symbol == XK_KP_Space) cp = ' ';
    if (symbol == XK_KP_Equal) cp = '=';
    if (dead) {
        static constexpr struct { KeySym key; const char *base; const char32_t *result; } accents[] = {
            {XK_dead_acute, "ACENOSZacenosz ", U"ÁĆÉŃÓŚŹáćéńóśź´"},
            {XK_dead_ogonek, "AEae ", U"ĄĘąę˛"}, {XK_dead_abovedot, "Zz ", U"Żż˙"},
            {XK_dead_stroke, "Ll ", U"Łł/"}
        };
        for (auto &accent : accents) {
            if (dead != accent.key || !cp || cp >= 128) continue;
            if (auto p = std::strchr(accent.base, cp)) cp = accent.result[p - accent.base];
        }
        dead = NoSymbol;
    }
    return cp >= 32 && cp != 127 ? Utf8::encode(cp) : std::string{};
}

static std::string key_text(XKeyEvent &event, X11WindowData &data, KeySym &symbol) {
    // A legacy XIM can discard Latin-2 keysyms under the C locale even
    // though XKB resolved the AltGr level. These are direct Unicode input.
    if ((event.state & Mod5Mask) && KeySymToUcs4(symbol) >= 0x80)
        return symbol_text(symbol, data.dead_key);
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
                    data.dead_key = NoSymbol;
                    return buffer;
                }
            }
            break;
        }
    }
    return symbol_text(symbol, data.dead_key);
}

void X11Backend::pump_events() {
    if (!dpy_) return;

    while (XPending(dpy_) > 0) {
        XEvent xev;
        XNextEvent(dpy_, &xev);

        if (xev.type == MappingNotify || xev.type == xkb_event_) {
            if (xev.type == MappingNotify) XRefreshKeyboardMapping(&xev.xmapping);
            else XkbRefreshKeyboardMapping(&reinterpret_cast<XkbEvent *>(&xev)->map);
            if (xev.type == MappingNotify && xev.xmapping.request == MappingPointer) continue;
            for (auto &entry : windows_) {
                entry.second->dead_key = NoSymbol;
                if (auto ic = static_cast<XIC>(entry.second->input_context)) {
                    if (auto pending = Xutf8ResetIC(ic)) XFree(pending);
                }
            }
            continue;
        }

        if (xev.type == SelectionRequest && xev.xselectionrequest.selection == clipboard_) {
            const auto &request = xev.xselectionrequest;
            XEvent reply{};
            reply.xselection = {SelectionNotify, 0, True, dpy_, request.requestor,
                                request.selection, request.target, None, request.time};
            Atom property = request.property ? request.property : request.target;
            if (request.target == targets_) {
                const Atom types[] = {targets_, utf8_};
                XChangeProperty(dpy_, request.requestor, property, XA_ATOM, 32, PropModeReplace,
                                reinterpret_cast<const unsigned char *>(types), 2);
                reply.xselection.property = property;
            } else if (request.target == utf8_) {
                size_t limit = static_cast<size_t>(XMaxRequestSize(dpy_) - 16) * 4;
                size_t offset = 0;
                do {
                    size_t length = std::min(limit, clipboard_text_.size() - offset);
                    XChangeProperty(dpy_, request.requestor, property, utf8_, 8,
                                    offset ? PropModeAppend : PropModeReplace,
                                    reinterpret_cast<const unsigned char *>(clipboard_text_.data() + offset),
                                    static_cast<int>(length));
                    offset += length;
                } while (offset < clipboard_text_.size());
                reply.xselection.property = property;
            }
            XSendEvent(dpy_, request.requestor, False, NoEventMask, &reply);
            XFlush(dpy_);
            continue;
        }
        if (xev.type == SelectionClear && xev.xselectionclear.selection == clipboard_ &&
            xev.xselectionclear.window == clipboard_owner_) {
            clipboard_owner_ = 0;
            clipboard_text_.clear();
            continue;
        }
        const bool selection = xev.type == SelectionNotify &&
                               xev.xselection.requestor == clipboard_requestor_;
        const bool incremental = clipboard_incremental_ && xev.type == PropertyNotify &&
                                 xev.xproperty.window == clipboard_requestor_ &&
                                 xev.xproperty.atom == clipboard_data_ &&
                                 xev.xproperty.state == PropertyNewValue;
        if (paste_callback_ && (selection || incremental)) {
            Atom type = None;
            int format = 0;
            unsigned long count = 0, more = 0;
            unsigned char *data = nullptr;
            constexpr long max_words = 2 * 1024 * 1024;
            if ((!selection || xev.xselection.property == clipboard_data_) &&
                XGetWindowProperty(dpy_, clipboard_requestor_, clipboard_data_, 0, max_words, True,
                                   AnyPropertyType, &type, &format, &count, &more, &data) == Success) {
                if (type == incr_) {
                    clipboard_incremental_ = true;
                    if (data) XFree(data);
                    XFlush(dpy_);
                    continue;
                }
                if (type == utf8_ && format == 8 && !more && count <=
                    static_cast<unsigned long>(max_words * 4) - clipboard_chunks_.size()) {
                    if (count) clipboard_chunks_.append(reinterpret_cast<const char *>(data), count);
                    if (data) XFree(data);
                    if (incremental && count) continue;
                    auto callback = std::move(paste_callback_);
                    clipboard_incremental_ = false;
                    clipboard_requestor_ = 0;
                    auto contents = std::move(clipboard_chunks_);
                    callback(contents);
                    continue;
                }
            }
            if (data) XFree(data);
            XDeleteProperty(dpy_, clipboard_requestor_, clipboard_data_);
            clipboard_requestor_ = 0;
            clipboard_incremental_ = false;
            paste_callback_ = {};
            clipboard_chunks_.clear();
            continue;
        }
        if (XFilterEvent(&xev, None)) continue;

        if (raw_event_filter_ && raw_event_filter_(&xev)) {
            continue;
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
                    data->size = Size{xev.xconfigure.width, xev.xconfigure.height};
                    ResizeEvent re(data->size);
                    ui_win->handle_backend_event(re);
                }
                break;
            }
            case MotionNotify: {
                MouseEvent me(EventType::MouseMove, Point{xev.xmotion.x, xev.xmotion.y},
                              MouseButton{}, modifiers(xev.xmotion.state));
                ui_win->handle_backend_event(me);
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
                auto contents = key_text(xev.xkey, *data, symbol);
                if (symbol == NoSymbol && contents.empty()) break;
                if (symbol == NoSymbol) mods = {};
                KeyEvent ke(EventType::KeyDown, xev.xkey.keycode, static_cast<uint32_t>(symbol),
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
                data->dead_key = NoSymbol;
                if (data->input_context) XUnsetICFocus(static_cast<XIC>(data->input_context));
                Event fe(EventType::LostFocus);
                ui_win->handle_backend_event(fe);
                break;
            }
            case ClientMessage: {
                if (static_cast<Atom>(xev.xclient.data.l[0]) == static_cast<Atom>(wm_delete_window_)) {
                    Event ce(EventType::Close);
                    ui_win->handle_backend_event(ce);
                }
                break;
            }
            default:
                break;
        }
    }
}

} // namespace SzpontUI
