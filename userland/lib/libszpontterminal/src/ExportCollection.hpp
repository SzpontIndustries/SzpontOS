#pragma once

#include "ExportSelection.hpp"
#include "../../../szponter/RevealSelection.hpp"
#include <sys/wait.h>

namespace SzpontTerminal {

// Keep the approved envelope all the way to the named receiver. The public
// xdg-open --app and --show-in-folder list forms take unversioned paths;
// use the same DocumentLaunch and RevealSelection handoffs as xdg-open.
struct ExportCollection : ExportSelection {
    using Group = std::vector<Item *>;
    struct Request {
        bool reveal;
        bool sent{};
    };
    std::vector<Request> requests;

    const char *prepare(const std::atomic<bool> &cancelled) {
        if (auto error = ExportSelection::prepare(cancelled)) return error;
        if (action != Action::Open) return nullptr;
        std::vector<Group> groups;
        size_t editor = 0;
        std::map<std::string, size_t> folders;
        for (size_t i = 0; i < items.size(); ++i) {
            auto &item = items[i];
            if (item.problem) continue;
            if (requests[i].reveal) {
                auto [it, added] = folders.emplace(item.directory, groups.size());
                if (added) groups.emplace_back();
                groups[it->second].push_back(&item);
            } else {
                if (!editor || groups[editor - 1].size() == DocumentOpen::Launch::limit) {
                    groups.emplace_back();
                    editor = groups.size();
                }
                groups[editor - 1].push_back(&item);
            }
        }
        for (auto &group : groups) {
            if (cancelled) return "Cancelled";
            bool sent = false;
            try {
                sent = dispatch(group, requests[group.front() - items.data()].reveal, cancelled);
            } catch (const std::bad_alloc &) {
                // Preserve the outcome of every earlier, independent group.
            }
            for (auto *item : group) {
                requests[item - items.data()].sent = sent;
                if (!sent && !item->current()) item->problem = "Document or folder changed";
            }
        }
        return nullptr;
    }

private:
    bool dispatch(Group &group, bool reveal, const std::atomic<bool> &cancelled) const {
        namespace Launch = DocumentOpen::Launch;
        // A previous exec can take time. Exclude stale rows before creating
        // the sealed selection, then check the entire envelope in the child.
        group.erase(std::remove_if(group.begin(), group.end(), [](Item *item) {
            item->problem = item->inspect(false);
            return item->problem != nullptr;
        }), group.end());
        if (group.empty()) return true;
        std::vector<Launch::File> files;
        for (auto *item : group) files.push_back({item->path, item->document, item->parent});
        std::vector<std::string> args;
        std::vector<char *> argv;
        argv.reserve(files.size() + 7);
        int selection = -1;
        if (reveal) {
            Launch::File folder{group.front()->directory, group.front()->parent};
            auto outer = folder.path.substr(0, std::max<size_t>(1, folder.path.rfind('/')));
            if (szpont_lversion(outer.c_str(), &folder.parent)) return false;
            selection = Szponter::RevealSelection::prepare(folder, files, args);
            if (selection < 0) return false;
            if (fcntl(selection, F_SETFD, FD_CLOEXEC) < 0) {
                close(selection);
                return false;
            }
        } else {
            args = {"/usr/bin/szpontedit", Launch::document_separator};
            for (const auto &file : files) args.push_back(file.path);
            if (!Launch::attach(args, files)) return false;
        }
        for (auto &arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);
        bool sent = !cancelled && launch(group, argv.data(), selection);
        if (selection >= 0) close(selection);
        return sent;
    }

    // The worker waits for exec, never for the user to close the editor.
    // Only the detached receiver inherits the selection descriptor.
    static bool launch(const Group &group, char **argv, int selection) {
        int status[2];
        if (pipe2(status, O_CLOEXEC)) return false;
        pid_t child = fork();
        if (!child) {
            close(status[0]);
            if (setsid() < 0) _exit(1);
            pid_t receiver = fork();
            if (receiver) _exit(receiver < 0 ? 1 : 0);
            bool current = true;
            for (auto *item : group) if (!item->current()) { current = false; break; }
            if (current && (selection < 0 || !fcntl(selection, F_SETFD, 0UL))) execv(argv[0], argv);
            while (write(status[1], "!", 1) < 0 && errno == EINTR) {}
            _exit(127);
        }
        close(status[1]);
        int code{};
        pid_t result = -1;
        if (child > 0) do { result = waitpid(child, &code, 0); } while (result < 0 && errno == EINTR);
        char failure;
        ssize_t n;
        do { n = read(status[0], &failure, 1); } while (n < 0 && errno == EINTR);
        close(status[0]);
        return result > 0 && WIFEXITED(code) && !WEXITSTATUS(code) && !n;
    }
};

} // namespace SzpontTerminal
