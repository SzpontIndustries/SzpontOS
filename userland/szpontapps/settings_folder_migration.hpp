#pragma once

#include <SzpontSession/SettingsJournal.hpp>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace SettingsFolders {
using std::string;
enum class Action { Status, Preview, Move, Resume, Rollback };
struct Change { string key, from, to; };
struct Report {
    string state, key, raw;
    std::vector<Change> changes;

    bool parse(const string &text, bool preview) {
        if (text == "state\tidle\n" && !preview) { state = "idle"; return true; }
        auto end = text.find('\n'), sep = text.find('\t', 6);
        if (text.compare(0, 6, "state\t") || end == string::npos || sep >= end) return false;
        state = text.substr(6, sep - 6);
        key = text.substr(sep + 1, end - sep - 1);
        if (preview ? state != "preview" : state != "prepared" && state != "moved" && state != "committed")
            return false;
        bool primary = false;
        while (end + 1 < text.size()) {
            auto start = end + 1;
            end = text.find('\n', start);
            if (end == string::npos || text.compare(start, 7, "change\t")) return false;
            auto a = text.find('\t', start + 7);
            if (a >= end || a == start + 7) return false;
            auto b = text.find('\t', a + 1);
            if (b >= end || text[a + 1] != '/' || text[b + 1] != '/' || text.find('\t', b + 1) < end) return false;
            changes.push_back({text.substr(start + 7, a - start - 7), text.substr(a + 1, b - a - 1),
                               text.substr(b + 1, end - b - 1)});
            primary |= changes.back().key == key;
        }
        raw = text;
        return primary;
    }
};

inline constexpr auto conflict = "Folder profile changed. Check status and reload folders.";
inline constexpr auto failed = "Cannot run the folder update tool.";
inline const char *diagnostic(const string &text) {
    if (text.find(strerror(EXDEV)) != string::npos) return "Choose a folder on the same filesystem (EXDEV).";
    if (text.find(strerror(EACCES)) != string::npos || text.find(strerror(EPERM)) != string::npos)
        return "Folder access denied. Check permissions.";
    if (text.find(strerror(ENOSPC)) != string::npos) return "No space left. Free disk space and retry.";
    if (text.find(strerror(EEXIST)) != string::npos) return "Destination exists. Choose a new name.";
    if (text.find(strerror(ENOENT)) != string::npos) return "Source or parent folder is missing.";
    if (text.find(strerror(EINVAL)) != string::npos || text.find("symbolic link") != string::npos)
        return "Invalid folder location or symbolic link.";
    return text.empty() ? failed : conflict;
}

struct Request {
    uint64_t id{};
    Action action{};
    string name, target, expected, profile, selector, selector_data, ui, defaults;
    file_version_t version{};
    struct Result {
        uint64_t id{};
        Report report;
        const char *error{};
        bool completed{};
    };

    // Build argv and the account-specific environment before forking from the
    // worker. Only async-signal-safe operations run in the child before exec.
    const char *invoke(Action op, Report &report) const {
        constexpr auto tool = "/usr/bin/xdg-user-dirs-update";
        std::vector<string> args{tool};
        switch (op) {
        case Action::Status: args.insert(args.end(), {"--tsv", "--status"}); break;
        case Action::Preview: args.insert(args.end(), {"--tsv", "--dry-run", "--move", name, target}); break;
        case Action::Move: args.insert(args.end(), {"--move", name, target}); break;
        case Action::Resume: args.emplace_back("--resume"); break;
        case Action::Rollback: args.emplace_back("--rollback"); break;
        }
        std::vector<char *> argv, env;
        for (auto &arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);
        string root = "XDG_CONFIG_HOME=" + profile.substr(0, profile.rfind('/'));
        env.push_back(root.data());
        for (auto p = environ; p && *p; ++p) if (strncmp(*p, "XDG_CONFIG_HOME=", 16)) env.push_back(*p);
        env.push_back(nullptr);
        int fds[2];
        if (pipe2(fds, O_CLOEXEC)) return failed;
        pid_t pid = fork();
        if (!pid) {
            close(fds[0]);
            if (dup2(fds[1], STDOUT_FILENO) < 0 || dup2(fds[1], STDERR_FILENO) < 0) _exit(127);
            execve(tool, argv.data(), env.data());
            _exit(127);
        }
        close(fds[1]);
        if (pid < 0) { close(fds[0]); return failed; }
        string text;
        char buf[4096];
        bool valid = true;
        for (;;) {
            auto n = read(fds[0], buf, sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { if (n < 0) valid = false; break; }
            if (text.size() + n > 1024 * 1024) valid = false;
            if (valid) text.append(buf, n);
        }
        close(fds[0]);
        int status{};
        pid_t done;
        do { done = waitpid(pid, &status, 0); } while (done < 0 && errno == EINTR);
        if (!valid || done != pid || !WIFEXITED(status)) return failed;
        if (WEXITSTATUS(status)) return diagnostic(text);
        if ((op == Action::Preview || op == Action::Status) && !report.parse(text, op == Action::Preview))
            return conflict;
        return nullptr;
    }

    Result run() const {
        Result result{id, {}};
        auto status = [&] {
            Report current;
            if (auto error = invoke(Action::Status, current)) {
                if (!result.error) result.error = error;
                result.report = {};
            } else result.report = std::move(current);
            return result;
        };
        if (action == Action::Status) return status();
        SzpontSession::SettingsJournal lock;
        SzpontSession::FileSnapshot account;
        Report plan;
        bool moving = action == Action::Preview || action == Action::Move;
        if (!lock.begin(false, ui, defaults) || lock.path(SETTINGS_DIRS) != profile ||
            !account.capture(selector, 220) || account.data != selector_data ||
            !settings_matches(profile.c_str(), &version)) result.error = conflict;
        else if (moving) {
            Report pending;
            result.error = invoke(Action::Status, pending);
            if (!result.error && pending.state != "idle") result.error = conflict;
            if (!result.error) result.error = invoke(Action::Preview, plan);
        } else result.error = invoke(Action::Status, plan);
        if (!result.error && (!account.matches(account.base) || !settings_matches(profile.c_str(), &version) ||
            (moving && plan.key != name) || (action != Action::Preview && (expected.empty() || plan.raw != expected)) ||
            (action == Action::Rollback && plan.state != "prepared" && plan.state != "moved"))) result.error = conflict;
        if (!result.error && action == Action::Preview) {
            result.report = std::move(plan);
            return result;
        }
        if (!result.error) {
            result.error = invoke(action, plan);
            result.completed = !result.error;
        }
        return status();
    }
};
} // namespace SettingsFolders
