#pragma once

#include <SzpontUI/Widgets/FileSelection.hpp>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <poll.h>

namespace SzpontDesktop {

class OpenClipboardInput {
    using Backend = SzpontUI::X11Backend;
    using Formats = SzpontUI::FileSelection;
    using Clock = std::chrono::steady_clock;
    Backend::SelectionData original{};
    std::vector<file_version_t> versions;

    static bool fail(const char *reason) {
        fprintf(stderr, "xdg-open: --clipboard-files: %s\n", reason);
        return false;
    }

    // A private, unmapped requestor isolates late INCR chunks. Closing the
    // connection also destroys it on cancellation, before any application exec.
    struct Request {
        std::unique_ptr<Display, decltype(&XCloseDisplay)> connection{XOpenDisplay(nullptr), XCloseDisplay};
        Display *dpy = connection.get();
        Window window{}, owner{};
        Atom clipboard{}, property{}, incr{};
        Clock::time_point deadline = Clock::now() + std::chrono::seconds(5);

        bool current() const {
            return XGetSelectionOwner(dpy, clipboard) == owner || fail("clipboard owner lost or changed");
        }

        bool wait(Atom target, bool chunk) const {
            for (;;) {
                auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
                if (left <= 0) return fail("timed out waiting for clipboard data");
                if (!XPending(dpy)) {
                    pollfd fd{ConnectionNumber(dpy), POLLIN, 0};
                    int result = poll(&fd, 1, std::min<long long>(left, 200));
                    if (result < 0 && errno == EINTR) continue;
                    if (result < 0 || (fd.revents & (POLLERR | POLLHUP | POLLNVAL)))
                        return fail("X11 connection failed");
                    if (!result && !current()) return false;
                    continue;
                }
                XEvent event;
                XNextEvent(dpy, &event);
                if (chunk) {
                    const auto &p = event.xproperty;
                    if (event.type == PropertyNotify && p.window == window && p.atom == property &&
                        p.state == PropertyNewValue) return current();
                } else if (event.type == SelectionNotify) {
                    const auto &s = event.xselection;
                    if (s.requestor != window || s.selection != clipboard || s.target != target) continue;
                    return current() && (s.property == property || fail("clipboard conversion refused"));
                }
            }
        }

        bool receive(Atom target, std::vector<Atom> *targets, std::string &bytes) const {
            XConvertSelection(dpy, clipboard, target, property, window, CurrentTime);
            XFlush(dpy);
            bool incremental = false;
            size_t minimum = 0;
            const size_t limit = targets ? 256 * 4 : Backend::clipboard_limit;
            auto size = [&] { return targets ? targets->size() * 4 : bytes.size(); };
            for (;;) {
                if (!wait(target, incremental)) return false;
                Atom type{};
                int format{};
                unsigned long count{}, more{};
                unsigned char *raw = nullptr;
                int status = XGetWindowProperty(dpy, window, property, 0, (limit - size() + 3) / 4,
                                                True, AnyPropertyType, &type, &format, &count, &more, &raw);
                std::unique_ptr<unsigned char, decltype(&XFree)> data(raw, XFree);
                if (status != Success || (count && !raw)) return fail("cannot read X11 selection property");
                if (more) return fail("clipboard transfer exceeds size limit");
                if (!incremental && type == incr) {
                    if (format != 32 || count != 1) return fail("invalid INCR header");
                    minimum = *reinterpret_cast<unsigned long *>(raw);
                    if (minimum > limit) return fail("clipboard transfer exceeds size limit");
                    incremental = true;
                    continue;
                }
                if (type != (targets ? XA_ATOM : target) || format != (targets ? 32 : 8))
                    return fail("invalid clipboard property format");
                if (count > (limit - size()) / (targets ? 4 : 1)) return fail("clipboard transfer exceeds size limit");
                if (!count) break;
                if (targets) {
                    auto atoms = reinterpret_cast<Atom *>(raw);
                    targets->insert(targets->end(), atoms, atoms + count);
                } else bytes.append(reinterpret_cast<char *>(raw), count);
                if (!incremental) break;
            }
            return (size() && size() >= minimum) || fail("empty or incomplete clipboard data");
        }

        bool fetch(Backend::SelectionData &data, Window expected = None) {
            if (!dpy) return fail("cannot open X11 display");
            clipboard = XInternAtom(dpy, "CLIPBOARD", False);
            owner = XGetSelectionOwner(dpy, clipboard);
            if (!owner) return fail("no clipboard owner");
            if (expected && owner != expected) return fail("clipboard owner changed during review");
            window = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 1, 1, 0, 0, 0);
            XSelectInput(dpy, window, PropertyChangeMask);
            property = XInternAtom(dpy, "_SZPONT_OPEN_FILES", False);
            incr = XInternAtom(dpy, "INCR", False);
            std::vector<Atom> targets;
            if (!receive(XInternAtom(dpy, "TARGETS", False), &targets, data.bytes)) return false;
            for (auto name : {Formats::native, Formats::gnome, Formats::uris}) {
                Atom target = XInternAtom(dpy, name, False);
                if (std::find(targets.begin(), targets.end(), target) == targets.end()) continue;
                data.owner = owner;
                data.format = name;
                return receive(target, nullptr, data.bytes) && current();
            }
            return fail("no supported file format on clipboard");
        }
    };

public:
    bool load(std::vector<std::string> &paths, size_t max_paths, size_t remaining) {
        if (!Request{}.fetch(original)) return false;
        auto append = [&](Backend::FileSource &file) {
            if (paths.size() >= max_paths) return fail("more than 4096 paths");
            if (file.path.empty() || file.path.front() != '/' || file.path.size() >= PATH_MAX ||
                std::any_of(file.path.begin(), file.path.end(), [](unsigned char c) { return c < 32 || c == 127; }))
                return fail("invalid local path");
            if (file.path.size() >= remaining) return fail("decoded collection exceeds 512 KiB");
            remaining -= file.path.size() + 1;
            paths.push_back(std::move(file.path));
            if (file.version.filesystem) versions.push_back(file.version);
            return true;
        };
        bool cut = false;
        if (original.format == Formats::native) {
            Backend::FileOffer offer;
            if (!Backend::decode_files(original.format, original.bytes, offer))
                return fail("invalid or oversized Szponter file selection");
            cut = offer.cut;
            for (auto &file : offer.files) if (!append(file)) return false;
        } else {
            // External lists may contain both a folder and its children, or
            // repeated paths. Leave deduplication to the files0 review policy.
            std::string_view rest(original.bytes);
            if (rest.find('\0') != rest.npos) return fail("embedded NUL in clipboard list");
            auto line = [&] {
                auto end = rest.find('\n');
                auto value = rest.substr(0, end);
                rest.remove_prefix(value.size() + (end != rest.npos));
                if (!value.empty() && value.back() == '\r') value.remove_suffix(1);
                return value;
            };
            if (original.format == Formats::gnome) {
                auto action = line();
                cut = action == "cut";
                if (!cut && action != "copy") return fail("invalid GNOME clipboard action");
            }
            while (!rest.empty()) {
                auto uri = line();
                if (original.format == Formats::uris && (uri.empty() || uri.front() == '#')) continue;
                Backend::FileOffer single;
                if (uri.find_first_of("\r\"<>[]\\^`{|}") != uri.npos || !Backend::decode_files(Formats::uris, uri, single))
                    return fail("invalid or non-local file URI");
                if (!append(single.files.front())) return false;
            }
            if (paths.empty()) return fail("empty file list");
        }
        if (cut) fputs("xdg-open: clipboard Cut: opening only; no files will be moved or deleted\n", stderr);
        return true;
    }

    file_version_t version(size_t i) const { return versions.empty() ? file_version_t{} : versions[i]; }

    bool confirm() const {
        Backend::SelectionData now;
        return Request{}.fetch(now, original.owner) &&
               ((now.format == original.format && now.bytes == original.bytes) || fail("clipboard offer changed during review"));
    }
};

} // namespace SzpontDesktop
