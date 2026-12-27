#pragma once
#include "../src/MimeUndoJournal.hpp"

namespace SzpontDesktop::MimeHistory {
using Journal = MimeUndoJournal;

inline bool parse_id(std::string &id) {
    constexpr std::string_view suffix = ".desktop";
    return id.size() > suffix.size() && !id.compare(id.size() - suffix.size(), suffix.size(), suffix) &&
           XdgRegistry::valid_id(id.erase(id.size() - suffix.size()));
}

inline bool local_choice(const XdgRegistry::Version &version, std::string &id) {
    return version.stored_default(id) && (id.empty() || parse_id(id));
}

inline XdgRegistry::Choices record(Journal &journal, const char *action, const XdgRegistry::Choices &choices,
                                   const XdgRegistry::Versions &versions, const XdgRegistry::Audit *audit = nullptr) {
    auto &op = journal.append(action);
    XdgRegistry::Choices changed;
    for (const auto &[mime, id] : choices) {
        std::string old;
        bool malformed = !local_choice(versions.at(mime), old);
        if (audit) {
            auto issue = std::find_if(audit->begin(), audit->end(), [&](const auto &row) { return row.mime == mime; });
            if (issue != audit->end() && (issue->issue == XdgRegistry::DefaultIssue::InvalidValue ||
                                          issue->issue == XdgRegistry::DefaultIssue::Ambiguous)) {
                malformed = true;
                old = issue->stored;
            }
        }
        if (!malformed && old == id) continue;
        op.rows.emplace(mime, Journal::Row{old, id, malformed});
        changed.emplace(mime, id);
    }
    if (changed.empty()) journal.operations.pop_back();
    return changed;
}

enum class Eligibility { Ready, Undone, Uncertain, Later, Changed, Malformed, Unavailable, ReadError };

struct Review {
    XdgRegistry::Version base;
    XdgRegistry::Versions versions;
    XdgRegistry::Choices effective;
    std::map<std::string, unsigned long> latest;
    int error{};

    explicit Review(const Journal &journal) {
        for (const auto &op : journal.operations)
            for (const auto &[mime, row] : op.rows)
                if (row.state != Journal::Undone) latest[mime] = op.id;
    }

    Eligibility inspect(unsigned long id, const std::string &mime, const Journal::Row &row, bool showCurrent = false) {
        auto state = row.state == Journal::Undone ? Eligibility::Undone :
                     row.state != Journal::Active ? Eligibility::Uncertain :
                     latest.at(mime) != id ? Eligibility::Later : Eligibility::Ready;
        if (!showCurrent && state != Eligibility::Ready) return state;
        auto &version = versions[mime];
        error = 0;
        effective[mime] = XdgRegistry::read_only_default(mime, version, error).id;
        if (state != Eligibility::Ready) return state;
        if (error) return Eligibility::ReadError;
        if (!base.valid()) base = version;
        if (!version.require_profile(base)) {
            error = EAGAIN;
            return Eligibility::ReadError;
        }
        std::string current;
        if (!local_choice(version, current) || current != row.after) return Eligibility::Changed;
        if (row.malformed) return Eligibility::Malformed;
        if (!row.before.empty()) {
            XdgRegistry::Version checked;
            auto apps = XdgRegistry::scan_applications(mime, checked, error);
            if (error || !checked.require_profile(base) || !checked.same_association(version)) {
                if (!error) error = EAGAIN;
                return Eligibility::ReadError;
            }
            if (std::none_of(apps.begin(), apps.end(), [&](const auto &app) { return app.id == row.before; }))
                return Eligibility::Unavailable;
        }
        return Eligibility::Ready;
    }
};
} // namespace SzpontDesktop::MimeHistory
