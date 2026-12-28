#pragma once
#include "MimeHistoryReview.hpp"

namespace SzpontDesktop::MimeHistory {

// Registry versions track handler paths. Pin the actual files as well, since
// an in-place Exec edit need not change handler ranking or eligibility.
struct DesktopGuard {
    std::map<std::string, file_version_t> entries;

    static int snapshot(const std::string &path, file_version_t &version, unsigned long *hash = nullptr) {
        int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
        if (fd < 0) return errno;
        int error = fversion(fd, &version) ? errno : 0;
        if (!error && hash) {
            // File versions are mount-local; bind durable redo to path and
            // contents instead, so an unchanged application survives reboot.
            std::string data = path + '\0';
            char buffer[4096];
            for (;;) {
                ssize_t n = read(fd, buffer, sizeof(buffer));
                if (n < 0 && errno == EINTR) continue;
                if (n < 0) { error = errno; break; }
                if (!n) break;
                if (data.size() + n > 4 * 1024 * 1024) { error = EFBIG; break; }
                data.append(buffer, n);
            }
            file_version_t end{};
            if (!error && (fversion(fd, &end) || memcmp(&end, &version, sizeof(end)))) error = EAGAIN;
            if (!error) *hash = AssociationJournal::checksum(data) | 1UL;
        }
        if (close(fd) && !error) error = errno;
        return error;
    }

    int remember(const std::string &path, unsigned long *hash = nullptr) {
        file_version_t version{};
        if (snapshot(path, version, hash)) return XdgCli::registry_error("xdg-mime", path, EAGAIN);
        auto [it, inserted] = entries.emplace(path, version);
        if (!inserted && memcmp(&it->second, &version, sizeof(version)))
            return XdgCli::registry_error("xdg-mime", path, EAGAIN);
        return 0;
    }

    int check() const {
        for (const auto &[path, expected] : entries) {
            file_version_t version{};
            if (snapshot(path, version) || memcmp(&version, &expected, sizeof(version)))
                return XdgCli::registry_error("xdg-mime", path, EAGAIN);
        }
        return 0;
    }
};

// Use the snapshots approved by the caller, never a fresh baseline after a
// chooser prompt. Even unchanged members must belong to the same profile.
inline int publish(const char *tool, const char *action, const XdgRegistry::Choices &choices,
                   const XdgRegistry::Versions &versions, const std::function<int()> &validate = {},
                   const XdgRegistry::Audit *audit = nullptr) {
    if (validate) {
        if (int status = validate()) return status;
    }
    if (choices.empty()) return 0;
    XdgRegistry::Versions guarded;
    for (const auto &[mime, id] : choices) {
        auto snapshot = versions.find(mime);
        if (snapshot == versions.end() || (!id.empty() && !XdgRegistry::valid_id(id)))
            return XdgCli::registry_error(tool, mime, EINVAL);
        auto &version = guarded.emplace(*snapshot).first->second;
        if (!version.require_profile(guarded.begin()->second))
            return XdgCli::registry_error(tool, mime, EAGAIN);
    }

    Journal journal(tool);
    if (int status = journal.read_history()) return status;
    auto changed = record(journal, action, choices, guarded, audit);
    if (changed.empty()) {
        // No registry transaction will run its version checks for a no-op.
        for (const auto &[mime, expected] : guarded) {
            XdgRegistry::Version current;
            if (int error = XdgRegistry::read_version(mime, current))
                return XdgCli::registry_error(tool, mime, error);
            if (!current.require_profile(expected) || !current.same_association(expected))
                return XdgCli::registry_error(tool, mime, EAGAIN);
        }
        return validate ? validate() : 0;
    }
    return journal.publish(changed, guarded, validate);
}
} // namespace SzpontDesktop::MimeHistory
