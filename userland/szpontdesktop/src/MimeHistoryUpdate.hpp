#pragma once
#include "MimeHistoryReview.hpp"

namespace SzpontDesktop::MimeHistory {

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
