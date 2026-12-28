#pragma once

#include "settings_mime_transfer.hpp"
#include "settings_mime_trial.hpp"

namespace SettingsPresets {
namespace Mime = SettingsTransfer::Mime;

// Editing the preset does not edit mimeapps.list. Retained entries (even
// missing apps) belong to the preset; only newly sampled values depend on
// the current account generation and pending draft.
struct MimeSelection {
    using Registry = Mime::Registry;
    Registry::Choices values;
    Registry::Versions sampled;

    static const char *read(const std::string &type, const Registry::Choices &drafts,
                            Registry::Version &version, std::string &id, bool effective = true) {
        int error = 0;
        auto apps = Registry::scan_applications(type, version, error);
        if (error) return "Cannot read account associations.";
        if (auto draft = drafts.find(type); draft != drafts.end()) {
            id = draft->second;
            if (id.empty()) return effective ? "No override. Choose Restore inheritance explicitly." : nullptr;
        } else {
            if (!version.stored_default(id) || !Mime::parse_id(id)) return "Multiple or invalid defaults";
            // Pin the effective app only on explicit capture. Inheritance
            // itself is a separate choice, never inferred from an empty ID.
            if (id.empty() && !effective) return nullptr;
            if (id.empty() && !apps.empty()) id = apps.front().id;
        }
        auto app = Registry::find_by_id(apps, id);
        if (!app || app->id != id || !Mime::portable_id(id)) return "Unavailable or incompatible application";
        return nullptr;
    }

    const char *capture(const std::string &type, const Registry::Choices &drafts,
                        const Registry::Versions &bases, bool effective = true) {
        Registry::Version version;
        std::string id;
        if (auto error = read(type, drafts, version, id, effective)) return error;
        if (drafts.count(type)) {
            auto base = bases.find(type);
            if (base == bases.end() || !version.same_association(base->second) || !version.require_profile(base->second))
                return SettingsMimeTrial::conflict;
        }
        values[type] = id;
        sampled[type] = std::move(version);
        return nullptr;
    }

    // A bulk snapshot preserves inheritance, unlike explicitly pinning a
    // single effective handler. Publish the selection only after every row
    // has been checked against the same account file.
    const char *capture_account(const Registry::Choices &drafts, const Registry::Versions &bases,
                                std::string &type) {
        MimeSelection next;
        Registry::Version first;
        for (const auto &mime : Registry::document_types()) {
            type = mime;
            if (auto error = next.capture(mime, drafts, bases, false)) return error;
            auto &version = next.sampled.at(mime);
            if (!first.valid()) first = version;
            if (!version.require_profile(first)) return SettingsMimeTrial::conflict;
        }
        if (Mime::encode(next.values).size() > Mime::limit) return "Too many associations. Choose individual types.";
        *this = std::move(next);
        return nullptr;
    }

    bool current(const Registry::Choices &drafts) const {
        for (const auto &[type, base] : sampled) {
            Registry::Version version;
            std::string id;
            if (read(type, drafts, version, id, !values.at(type).empty()) || !version.require_profile(base) ||
                !version.same_association(base) || values.at(type) != id) return false;
        }
        return true;
    }
};

// Pin the desktop entry at explicit selection, not just its portable ID.
// Recheck on staging and pass the same approval to the transaction hook.
struct MimeHandler {
    SzpontDesktop::XdgApp app;
    SettingsMimeTrial::Approval approval;

    const char *inspect(Mime::Comparison &row, bool selecting) {
        namespace Trial = SettingsMimeTrial;
        Mime::Registry::Version version;
        int error = 0;
        auto apps = Mime::Registry::scan_applications(row.mime, version, error);
        if (error || !version.require_profile(row.version)) return Trial::conflict;
        row.available = row.supports(apps);
        if (!row.available) return "Unavailable or incompatible application";
        if (!version.same_association(row.version)) return Trial::conflict;
        if (row.target.empty()) return nullptr;
        auto entry = Mime::Registry::find_by_id(apps, row.target);
        if (!entry || entry->id != row.target) return Trial::changed;
        if (selecting) {
            app = *entry;
            approval = {app.id, app.desktop_file, {}, Trial::Entry::capture(app.desktop_file), {}};
        }
        if (approval.entry.path.empty() || !approval.current() || Trial::command(app) != Trial::command(*entry) ||
            Trial::command(app) != Trial::command(Mime::Registry::load_entry(app.desktop_file))) return Trial::changed;
        return nullptr;
    }
};
} // namespace SettingsPresets
