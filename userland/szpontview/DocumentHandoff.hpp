#pragma once

#include "ViewerLocale.hpp"

#include "CollectionInput.hpp"
#include "../szpontdesktop/include/DocumentLaunch.hpp"
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace SzpontView::Handoff {
namespace Launch = SzpontDesktop::DocumentLaunch;
using Applications = std::map<std::string, std::string>;

// --list emits MIME, default marker, desktop ID and display name. --app
// applies one ID to the entire selection, including mixed image formats.
inline Applications compatible(const std::string &listing) {
    Applications names;
    std::set<std::string> types;
    std::map<std::string, std::set<std::string>> supported;
    for (size_t pos = 0; pos < listing.size();) {
        auto end = listing.find('\n', pos);
        if (end == listing.npos) return {};
        auto row = listing.substr(pos, end - pos);
        pos = end + 1;
        auto first = row.find('\t');
        if (first == row.npos || first + 3 >= row.size() || row[first + 2] != '\t') return {};
        auto last = row.find('\t', first + 3);
        if (last == row.npos) return {};
        auto type = row.substr(0, first);
        types.insert(type);
        auto id = row.substr(first + 3, last - first - 3);
        if (id.empty() || id == "szpontview" || id == "szpontview.desktop" || id == "xdg-open") continue;
        supported[id].insert(type);
        names[id] = row.substr(last + 1);
    }
    for (auto it = names.begin(); it != names.end();) {
        if (supported[it->first].size() != types.size()) it = names.erase(it);
        else ++it;
    }
    return names;
}

// Stage the entire selection before the final snapshot audit. A pipe could
// block before exec or expose a valid prefix after a failed write.
class Input {
    int fd_{-1};
public:
    Input() = default;
    Input(const Input &) = delete;
    Input &operator=(const Input &) = delete;
    ~Input() { if (fd_ >= 0) close(fd_); }

    template<class Files, class Cancelled>
    int prepare(const Files &files, Cancelled cancelled) {
        if (files.empty() || fd_ >= 0) return EINVAL;
        if (files.size() > CollectionInput::max_records) return E2BIG;
        std::string bytes;
        for (const auto &entry : files) {
            if (cancelled()) return ECANCELED;
            const auto &path = entry.path;
            if (path.empty() || path.front() != '/' || path.find('\0') != path.npos) return EINVAL;
            if (path.size() > CollectionInput::max_path || path.size() + 1 > CollectionInput::max_bytes - bytes.size())
                return E2BIG;
            bytes.append(path.c_str(), path.size() + 1);
        }
        fd_ = memfd_create("szpontview-files", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (fd_ < 0) return errno;
        if (fd_ <= STDERR_FILENO) {
            int copy = fcntl(fd_, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            if (copy < 0) return errno;
            close(fd_);
            fd_ = copy;
        }
        for (size_t offset = 0; offset < bytes.size();) {
            if (cancelled()) return ECANCELED;
            ssize_t n = write(fd_, bytes.data() + offset, bytes.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n ? errno : EIO;
            offset += n;
        }
        constexpr unsigned long seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
        if (fcntl(fd_, F_ADD_SEALS, seals) < 0 || lseek(fd_, 0, SEEK_SET) < 0) return errno;
        return 0;
    }

    int fd() const { return fd_; }
};

// Keep process outcomes distinct from local preparation errors (errno).
enum Outcome { Rejected = -1, Partial = -2, Stale = -3, NoApp = -4, Unknown = -5, DiscoveryFailed = -6 };

inline const char *diagnosis(int error) {
    switch (error) {
    case ECANCELED: return tr("Document changed; launch cancelled");
    case E2BIG: return tr("Cannot prepare selection: path list exceeds xdg-open limits");
    case Stale: return tr("Image or folder removed, replaced or unreadable");
    case NoApp: return tr("No compatible application available");
    case Rejected: return tr("Cannot start xdg-open or application launch rejected");
    case Partial: return tr("Only part of the selection opened; check before retrying");
    case Unknown: return tr("Launch not confirmed; check before retrying");
    case DiscoveryFailed: return tr("Cannot read compatible applications from xdg-open");
    default: return tr("Cannot prepare image selection for xdg-open");
    }
}

// Worker only. Capture stdout for discovery only: a launched application
// must never inherit a pipe whose EOF the viewer is waiting for.
template<class Cancelled>
int run(const Input &input, const std::string &app, Applications *choices, Cancelled cancelled) {
    std::vector<std::string> args{Launch::opener};
    if (choices) args.emplace_back("--list");
    else if (app.empty()) args.emplace_back("--show-in-folder");
    else { args.emplace_back("--app"); args.push_back(app); }
    args.emplace_back("--files0-from=-");
    std::vector<char *> argv;
    for (auto &arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    int output[2];
    if (choices && pipe2(output, O_CLOEXEC)) return errno;
    if (cancelled()) {
        if (choices) { close(output[0]); close(output[1]); }
        return ECANCELED;
    }
    pid_t child = fork();
    if (!child) {
        if (choices) {
            close(output[0]);
            if (output[1] == STDOUT_FILENO ? fcntl(output[1], F_SETFD, 0UL) < 0 :
                dup2(output[1], STDOUT_FILENO) < 0) _exit(127);
            if (output[1] != STDOUT_FILENO) close(output[1]);
        }
        if (dup2(input.fd(), STDIN_FILENO) < 0) _exit(127);
        close(input.fd());
        execv(Launch::opener, argv.data());
        _exit(127);
    }
    int error = child < 0 ? errno : 0;
    std::string listing;
    if (choices) {
        close(output[1]);
        char data[4096];
        while (!error) {
            auto count = read(output[0], data, sizeof data);
            if (!count) break;
            if (count < 0) {
                if (errno == EINTR) continue;
                error = errno;
            } else if (listing.size() + count > 512 * 1024) error = EOVERFLOW;
            else try { listing.append(data, count); }
            catch (const std::bad_alloc &) { error = ENOMEM; }
        }
        close(output[0]);
    }
    if (child < 0) return Rejected;
    int status;
    while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return choices ? DiscoveryFailed : Unknown;
    if (error || !WIFEXITED(status)) return choices ? DiscoveryFailed : Unknown;
    switch (WEXITSTATUS(status)) {
    case 0: break;
    case 2: case Launch::stale_result: return Stale;
    case 3: return NoApp;
    case 8: case Launch::partial_stale_result: return Partial;
    default: return Rejected;
    }
    if (choices) *choices = compatible(listing);
    return 0;
}
} // namespace SzpontView::Handoff
