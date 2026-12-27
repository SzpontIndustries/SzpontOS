#pragma once

#include <SzpontSession/settings_recovery.h>
#include <SzpontTerminal/TerminalProfile.hpp>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace SettingsTransfer::Shell {
inline constexpr std::string_view header = "SzpontShell/1\n";
inline constexpr size_t limit = 64;

// Only exact system paths have a portable identity. Never infer one from
// the basename of a custom program, or build a path from backup text.
inline std::string id(std::string_view path) {
    if (path == "/bin/sh" || path == "/usr/bin/sh") return "sh";
    if (path == "/bin/zsh" || path == "/usr/bin/zsh") return "zsh";
    return {};
}

inline std::string encode(std::string_view path) {
    auto name = id(path);
    if (name.empty()) return {};
    auto data = std::string(header) + name + '\n';
    return data + std::to_string(settings_hash(data.data(), data.size())) + '\n';
}

inline bool consume(std::string_view &tail, std::string &name) {
    name.clear();
    if (tail.substr(0, header.size()) != header) return true;
    for (auto path : {"/bin/sh", "/bin/zsh"}) {
        auto section = encode(path);
        if (tail.substr(0, section.size()) != section) continue;
        name = id(path);
        tail.remove_prefix(section.size());
        return true;
    }
    return false;
}

struct Program {
    std::string path;
    file_version_t version{};

    // Follow system aliases such as /bin/zsh and pin the executable itself.
    bool probe(file_version_t &out) const {
        int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return false;
        bool ok = !fversion(fd, &out) && out.filesystem && SzpontTerminal::shell_available(path);
        return !close(fd) && ok;
    }

    bool matches() const {
        for (const auto &installed : SzpontTerminal::installed_shells()) {
            if (installed != path) continue;
            file_version_t now{};
            return probe(now) && session_same_version(&version, &now);
        }
        return false;
    }
};

inline std::vector<Program> available() {
    std::vector<Program> programs;
    for (const auto &path : SzpontTerminal::installed_shells()) {
        Program program{path};
        if (!id(path).empty() && program.probe(program.version)) programs.push_back(program);
    }
    return programs;
}
} // namespace SettingsTransfer::Shell
