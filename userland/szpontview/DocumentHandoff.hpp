#pragma once

#include "../szpontdesktop/include/DocumentLaunch.hpp"
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <set>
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

// Worker only. Capture stdout for discovery only: a launched application
// must never inherit a pipe whose EOF the viewer is waiting for.
inline int run(std::vector<std::string> &args, Applications *choices) {
    std::vector<char *> argv;
    for (auto &arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    int output[2];
    if (choices && pipe2(output, O_CLOEXEC)) return errno;
    pid_t child = fork();
    if (!child) {
        if (choices) {
            close(output[0]);
            if (dup2(output[1], STDOUT_FILENO) < 0) _exit(127);
            if (output[1] != STDOUT_FILENO) close(output[1]);
        }
        execv(Launch::opener, argv.data());
        _exit(errno == E2BIG ? 126 : 127);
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
    if (child < 0) return error;
    int status;
    while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return errno;
    if (error) return error;
    if (!WIFEXITED(status)) return EIO;
    switch (WEXITSTATUS(status)) {
    case 0: break;
    case 2: case Launch::stale_result: return ENOENT;
    case 3: return ENODEV;
    case 8: case Launch::partial_stale_result: return EINPROGRESS;
    case 126: return E2BIG;
    case 127: return ENOEXEC;
    default: return EIO;
    }
    if (choices) *choices = compatible(listing);
    return 0;
}
} // namespace SzpontView::Handoff
