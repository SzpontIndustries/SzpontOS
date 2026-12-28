/* SzpontCalc worksheet path monitoring
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_document.hpp"
#include <SzpontUI/App/Application.hpp>
#include <cstring>
#include <sys/inotify.h>
#include <utility>

namespace CalcDocument {

// A directory event is only a hint. Compare the binding and readability on
// the ordered I/O worker, including when a parent was replaced or remounted.
struct Observation {
    file_version_t parent{}, file{};
    int error{};
    unsigned links{};

    BindingConflict conflict(const Target &target) const {
        if (!target.version || matches(target)) return BindingConflict::None;
        if (error == ENOENT && !file.filesystem && same(parent, target.parent))
            return BindingConflict::Missing;
        if (error) return BindingConflict::Unavailable;
        return lost_binding(target) ? BindingConflict::Replaced : BindingConflict::Modified;
    }

    bool lost_binding(const Target &target) const {
        return target.version && (error || !same(parent, target.parent) || !same(file, *target.version));
    }

    bool matches(const Target &target) const {
        return !error && target.version && same(parent, target.parent) &&
               same(file, *target.version) && file.changes == target.version->changes;
    }

    bool equivalent(const Observation &other) const {
        auto equal = [](const auto &a, const auto &b) {
            return (!a.filesystem && !b.filesystem) || same(a, b);
        };
        return error == other.error && links == other.links && equal(parent, other.parent) && equal(file, other.file) &&
               file.changes == other.file.changes;
    }
};

inline Observation observe(const std::string &path) {
    Observation state;
    struct stat st{};
    if (szpont_lversion(folder(path).c_str(), &state.parent) ||
        szpont_lversion(path.c_str(), &state.file) || lstat(path.c_str(), &st)) state.error = errno;
    else if (!S_ISREG(st.st_mode)) state.error = EINVAL;
    else {
        Descriptor fd(open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
        file_version_t opened{};
        if (fd.fd < 0 || fversion(fd.fd, &opened)) state.error = errno;
        else if (!same(opened, state.file) || opened.changes != state.file.changes) state.error = EAGAIN;
        else state.links = st.st_nlink;
    }
    return state;
}

class WorksheetWatch {
public:
    ~WorksheetWatch() { detach(); }

    void reset(const Target &target) {
        detach();
        path_ = target.version ? target.path : std::string{};
        name_ = path_.substr(path_.rfind('/') + 1);
        pending_ = !path_.empty();
        retry_ = 0;
        delay_ = 5;
        if (pending_) attach();
    }

    // One tick per 200 ms. Keep a slow safety check for missed events (e.g.
    // writes through hard links); retry a lost watch at 1, 2, 4, then 8 s.
    void tick() {
        if (path_.empty()) return;
        if (fd_.fd < 0 && (!retry_ || !--retry_)) attach();
        if (!--audit_) {
            audit_ = 50;
            pending_ = true;
        }
    }

    void request() { pending_ = true; }
    bool take() { return std::exchange(pending_, false); }

private:
    void detach() {
        if (fd_.fd >= 0) SzpontUI::Application::instance()->unwatch_fd(fd_.fd);
        fd_ = Descriptor(-1);
    }

    void lost() {
        detach();
        pending_ = true;
        retry_ = delay_;
        delay_ = std::min(40, delay_ * 2);
    }

    void attach() {
        fd_ = Descriptor(inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
        constexpr uint32_t mask = IN_ONLYDIR | IN_DONT_FOLLOW | IN_CREATE | IN_DELETE | IN_MOVE |
                                  IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB | IN_MOVE_SELF | IN_DELETE_SELF;
        if (fd_.fd < 0 || inotify_add_watch(fd_.fd, folder(path_).c_str(), mask) < 0) return lost();
        delay_ = 5;
        pending_ = true;
        SzpontUI::Application::instance()->watch_fd(fd_.fd, [this] { drain(); });
    }

    void drain() {
        char buffer[8192];
        for (int batch = 0; batch < 4; ++batch) {
            auto n = read(fd_.fd, buffer, sizeof(buffer));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) return;
            if (n <= 0) return lost();
            for (size_t pos = 0, size = n; pos < size;) {
                inotify_event event{};
                if (size - pos < sizeof(event)) return lost();
                std::memcpy(&event, buffer + pos, sizeof(event));
                pos += sizeof(event);
                if (event.len > size - pos || (event.mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_UNMOUNT |
                                                             IN_MOVE_SELF | IN_DELETE_SELF))) return lost();
                if (!event.len || (event.len > name_.size() &&
                    !std::memcmp(buffer + pos, name_.c_str(), name_.size() + 1))) pending_ = true;
                pos += event.len;
            }
        }
    }

    Descriptor fd_{-1};
    std::string path_, name_;
    bool pending_{};
    int retry_{}, delay_{5}, audit_{50};
};
} // namespace CalcDocument
