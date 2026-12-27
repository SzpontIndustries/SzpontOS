#pragma once

#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

template<unsigned Count>
class WorkspacePreferences {
public:
    using Names = std::array<std::string, Count>;
    Names names;
    unsigned startup{};

    WorkspacePreferences() {
        for (unsigned i = 0; i < Count; ++i) names[i] = std::to_string(i + 1);
    }

    static bool valid(const std::string &name) {
        if (name.empty() || name.size() > 96 || !SzpontUI::Utf8::valid(name) ||
            name.front() == ' ' || name.back() == ' ') return false;
        for (size_t i = 0; i < name.size(); ++i) {
            unsigned char c = name[i];
            if (c < 32 || c == 127 || (c == 0xc2 && (unsigned char)name[i + 1] < 0xa0)) return false;
        }
        return true;
    }

    void load() {
        // Keep the exact original bytes even on a parse failure. An explicit
        // save can repair a damaged profile without overwriting a newer edit.
        base_ = SzpontUI::ProfileIO::read_profile<Snapshot>(file(), {}, read_bytes);
        WorkspacePreferences parsed;
        if (base_ && parsed.decode(*base_)) {
            names = std::move(parsed.names);
            startup = parsed.startup;
        } else {
            names = WorkspacePreferences{}.names;
            startup = 0;
        }
    }

    SzpontUI::ProfileSave save(const Names &labels, unsigned initial) {
        using namespace SzpontUI;
        if (initial >= Count) return ProfileSave::Failed;
        std::string bytes = "workspaces-v1\n" + std::to_string(initial + 1) + '\n';
        for (const auto &label : labels) {
            if (!valid(label)) return ProfileSave::Failed;
            bytes += label + '\n';
        }
        std::string error;
        Snapshot installed;
        auto result = ProfileIO::publish_profile(file(), base_, installed, read_bytes, [&](FILE *out) {
            return fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
        }, error, "Workspace profile changed");
        if (result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced) {
            base_ = std::move(installed);
            names = labels;
            startup = initial;
        }
        return result;
    }

private:
    using Snapshot = std::optional<std::string>;
    Snapshot base_;
    static std::string file() { return "workspaces-" + std::to_string(geteuid()); }

    static bool read_bytes(int fd, Snapshot &out) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
            (st.st_mode & 07777) != 0600 || st.st_nlink != 1 || st.st_size < 0 || st.st_size > 4096) return false;
        auto &bytes = out.emplace(st.st_size, '\0');
        for (size_t offset = 0; offset < bytes.size();) {
            auto n = read(fd, bytes.data() + offset, bytes.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            offset += n;
        }
        return true;
    }

    bool decode(std::string_view bytes) {
        auto line = [&]() {
            auto end = bytes.find('\n');
            if (end == bytes.npos) return std::string_view{};
            auto value = bytes.substr(0, end);
            bytes.remove_prefix(end + 1);
            return value;
        };
        if (line() != "workspaces-v1") return false;
        auto initial = line();
        for (startup = 0; startup < Count; ++startup)
            if (initial == std::to_string(startup + 1)) break;
        if (startup == Count) return false;
        for (auto &name : names) {
            name = line();
            if (!valid(name)) return false;
        }
        return bytes.empty();
    }
};

} // namespace SzpontDesktop
