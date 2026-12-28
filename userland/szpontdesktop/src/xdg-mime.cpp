#include "XdgApp.hpp"
#include "MimeHistoryUpdate.hpp"
#include "OpenCollectionRoot.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace SzpontDesktop;
using namespace SzpontDesktop::XdgCli;

namespace {
constexpr const char *tool = "xdg-mime";
constexpr std::string_view files_prefix = "--files0-from=";
constexpr std::string_view base_prefix = "--base-directory=";
constexpr const char *usage =
    "Usage: xdg-mime query filetype [--] PATH|file:///PATH\n"
    "       xdg-mime query default MIME\n"
    "       xdg-mime query handlers MIME   (one desktop ID per line, default first)\n"
    "       xdg-mime query origin MIME     (local or inherited)\n"
    "       xdg-mime default APPLICATION.desktop MIME...\n"
    "       xdg-mime reset MIME...         (remove local overrides)\n"
    "       xdg-mime history [ID] [MIME... | --files0-from=FILE]\n"
    "       xdg-mime undo [--dry-run] [ID] [MIME... | --files0-from=FILE]\n"
    "       xdg-mime redo [--dry-run] [UNDO_ID] [MIME... | --files0-from=FILE]\n"
    "History shows up to 128 operations, newest first. ID may also be --id=NUMBER.\n"
    "Redo accepts undo-id from history or the original operation ID. New edits\n"
    "discard redo only for edited types. Without ID, undo and redo select the\n"
    "latest outstanding operation in that direction or the latest\n"
    "change per requested type. Conflicts and unavailable apps are skipped.\n"
    "       xdg-mime audit [MIME... | --files0-from=FILE]\n"
    "       xdg-mime repair [--dry-run] (--inherit | --replace APPLICATION.desktop)\n"
    "                       (--all | MIME... | --files0-from=FILE)\n"
    "       xdg-mime repair --plan [--dry-run] [--review] [MIME... | --files0-from=FILE] < PLAN\n"
    "PLAN uses the backup format below and also accepts MIME=keep. Only broken\n"
    "local defaults are eligible. Review confirms the entire repair on /dev/tty.\n"
    "FILE contains NUL-terminated literal paths (- for stdin; 4096 paths, 512 KiB max).\n"
    "With any --files0-from, add --base-directory=DIR to resolve records beneath DIR.\n"
    "Use relative records only (no .. or symlinks). DIR does not affect FILE lookup.\n"
    "Collection reports count each input record under its detected MIME type.\n"
    "Repair skips healthy and inherited choices. Effective shows the current opener.\n"
    "       xdg-mime export [MIME... | --files0-from=FILE] > BACKUP\n"
    "       xdg-mime import [--dry-run] [--review] [MIME... | --files0-from=FILE] < BACKUP\n"
    "Collection import requires a named list (stdin holds the backup) and reports\n"
    "the intersection, document counts, handler availability and skipped types.\n"
    "Review (--interactive) uses /dev/tty to apply, keep or inherit each choice,\n"
    "then asks before saving. Each explicit MIME must occur in the input.\n"
    "Format (64 KiB max, LF endings): xdg-mime-v1, then one or more unique\n"
    "MIME=APPLICATION.desktop or MIME=inherit lines, then end on its own line.\n"
    "Omitted types are unchanged. Dry run shows local choices before and after.\n"
    "Transfer exits: 1 invalid arguments or format; 2 document or list error;\n"
    "3 association or I/O error; 5 cancelled; 6 conflict; 7 published but not synchronized.\n";

bool supported(const std::string &mime) {
    const auto &types = XdgRegistry::document_types();
    if (std::find(types.begin(), types.end(), mime) != types.end()) return true;
    fprintf(stderr, "xdg-mime: unsupported MIME type: %s\n", mime.c_str());
    return false;
}

using MimeHistory::parse_id;
using MimeHistory::local_choice;

enum class Query { Default, Handlers, Origin };

int query(Query mode, const std::string &mime) {
    if (!supported(mime)) return AssociationError;
    XdgRegistry::Version version;
    std::vector<XdgApp> apps;
    if (int error = resolve(tool, mime, apps, mode != Query::Handlers, version)) return error;
    for (const auto &app : apps) {
        if (!XdgRegistry::valid_id(app.id)) {
            fputs("xdg-mime: invalid desktop ID in registry\n", stderr);
            return AssociationError;
        }
    }
    if (mode == Query::Origin)
        return puts(version.has_local_default() ? "local" : "inherited") < 0 ? AssociationError : 0;
    for (const auto &app : apps)
        if (puts((app.id + ".desktop").c_str()) < 0) return AssociationError;
    return 0;
}

struct Collection;
int record_changes(const char *action, const XdgRegistry::Choices &choices,
                   const XdgRegistry::Versions &versions, const Collection *collection = nullptr,
                   const XdgRegistry::Audit *audit = nullptr);

int change_defaults(const char *application, int count, char **types) {
    std::string id;
    if (application) {
        id = application;
        if (!parse_id(id)) {
            fputs("xdg-mime: expected an application ID ending in .desktop\n", stderr);
            return Usage;
        }
    }
    XdgRegistry::Choices choices;
    XdgRegistry::Versions versions;
    for (int i = 0; i < count; ++i) {
        const std::string mime = types[i];
        if (!supported(mime)) return AssociationError;
        // Keep the first snapshot even if a type occurs more than once.
        if (!choices.emplace(mime, id).second) continue;
        if (!application) {
            // A stale override must be removable even with no usable handler.
            if (int error = XdgRegistry::read_version(mime, versions[mime]))
                return registry_error(tool, mime, error);
            continue;
        }
        std::vector<XdgApp> apps;
        if (int error = resolve(tool, mime, apps, false, versions[mime])) return error;
        if (!select_app(tool, mime, apps, id)) return AssociationError;
    }
    return record_changes(application ? "default" : "reset", choices, versions);
}

constexpr size_t max_bytes = 64 * 1024;
constexpr std::string_view header = "xdg-mime-v1\n", trailer = "end\n";

int output(const std::string &data) {
    if (fwrite(data.data(), 1, data.size(), stdout) != data.size() || fflush(stdout)) {
        fputs("xdg-mime: cannot write output\n", stderr);
        return AssociationError;
    }
    return 0;
}

std::string display(const std::string &id) {
    return id.empty() ? "inherit" : id + ".desktop";
}

std::string current_choice(const XdgRegistry::Version &version) {
    std::string id;
    if (!local_choice(version, id)) return "[multiple or malformed]";
    return display(id) + (!id.empty() && !version.has_local_default() ? " (unavailable)" : "");
}

const char *reason(XdgRegistry::DefaultIssue issue) {
    using Issue = XdgRegistry::DefaultIssue;
    switch (issue) {
    case Issue::InvalidValue: return "invalid-value";
    case Issue::Ambiguous: return "ambiguous";
    case Issue::MissingDesktop: return "missing-desktop";
    case Issue::InvalidDesktop: return "invalid-desktop";
    case Issue::Hidden: return "hidden-desktop";
    case Issue::ProgramUnavailable: return "program-unavailable";
    case Issue::UnsupportedMime: return "unsupported-mime";
    case Issue::Removed: return "removed-association";
    }
    return "unknown";
}

std::string quoted_id(const std::string &value) {
    std::string text = "\"";
    for (unsigned char c : value) {
        if (c < 32 || c == 127) {
            constexpr char hex[] = "0123456789abcdef";
            text += "\\x";
            text += hex[c >> 4];
            text += hex[c & 15];
        } else {
            if (c == '"' || c == '\\') text += '\\';
            text += c;
        }
    }
    return text + '"';
}

struct Collection {
    struct Entry : Document {
        std::string record;
        using Document::Document;
    };
    std::vector<Entry> documents;
    std::map<std::string, size_t> counts;
    std::string file, base_directory, manifest;
    OpenCollectionRoot root;
    file_version_t snapshot{};

    bool option(const std::string &arg) {
        auto take = [&](std::string_view prefix, std::string &value) {
            if (!value.empty() || arg.size() <= prefix.size() || arg.compare(0, prefix.size(), prefix)) return false;
            value = arg.substr(prefix.size());
            return true;
        };
        return take(files_prefix, file) || take(base_prefix, base_directory);
    }

    bool valid() const {
        if (base_directory.empty() || !file.empty()) return true;
        fputs("xdg-mime: --base-directory requires --files0-from\n", stderr);
        return false;
    }

    int read_paths(int fd, off_t expected_size = -1) {
        auto fail = [&](const char *message, int status = Usage) {
            fprintf(stderr, "xdg-mime: --files0-from: record %zu: %s\n", documents.size() + 1, message);
            return status;
        };
        size_t total = 0;
        char buffer[8192];
        std::string path;
        for (;;) {
            ssize_t n = read(fd, buffer, sizeof(buffer));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return fail(strerror(errno), DocumentError);
            if (!n) break;
            for (ssize_t i = 0; i < n; ++i) {
                if (++total > 512 * 1024) return fail("input exceeds 512 KiB");
                if (documents.size() == 4096) return fail("more than 4096 paths");
                if (buffer[i]) {
                    if (path.size() == PATH_MAX - 1) return fail("path too long");
                    path += buffer[i];
                    continue;
                }
                if (path.empty()) return fail("empty path");
                Entry doc(tool);
                if (!base_directory.empty()) {
                    if (!root.valid_record(path)) return fail("expected a relative path beneath --base-directory (no ..)");
                    if (!root.snapshot(path, doc.path, doc.directory, doc.version, &doc.operand)) {
                        int error = errno;
                        if (!root.current()) return fail("--base-directory changed", Conflict);
                        return fail(error == ELOOP ? "symlink in project path" : strerror(error), DocumentError);
                    }
                    // Probe the exact snapshot obtained from the held directory, without URI decoding.
                    doc.record = std::move(path);
                    auto slash = doc.path.rfind('/');
                    doc.parent = doc.path.substr(0, slash ? slash : 1);
                    doc.approved = true;
                    if (!doc.probe(doc.mime)) return DocumentError;
                    if (doc.mime.empty()) return fail("unsupported or unreadable document", DocumentError);
                } else {
                    // Like xdg-open, keep a literal colon from triggering URI decoding.
                    if (path.find(':') < path.find('/')) path.insert(0, "./");
                    if (!doc.prepare(path.c_str())) return DocumentError;
                }
                if (!supported(doc.mime)) return AssociationError;
                ++counts[doc.mime];
                documents.push_back(std::move(doc));
                path.clear();
            }
        }
        if (!manifest.empty()) {
            file_version_t end{};
            if (static_cast<off_t>(total) != expected_size || fversion(fd, &end) || memcmp(&end, &snapshot, sizeof(end)))
                return fail("collection list changed or incomplete", Conflict);
        }
        if (!path.empty()) return fail("missing final NUL");
        return documents.empty() ? fail("empty collection") : 0;
    }

    int load() {
        if (!base_directory.empty() && !root.prepare(base_directory.c_str())) {
            perror("xdg-mime: --base-directory");
            return DocumentError;
        }
        if (file == "-") return read_paths(STDIN_FILENO);
        int fd;
        do fd = open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY);
        while (fd < 0 && errno == EINTR);
        if (fd >= 0) {
            // Streams are consumed once. A named regular list is also part
            // of the approval and must still name the same revision at save.
            struct stat st{};
            if (fstat(fd, &st) || (S_ISREG(st.st_mode) && fversion(fd, &snapshot))) {
                fprintf(stderr, "xdg-mime: %s: %s\n", file.c_str(), strerror(errno));
                close(fd);
                return DocumentError;
            }
            if (S_ISREG(st.st_mode)) manifest = file;
            int status = read_paths(fd, st.st_size);
            if (!close(fd) || status) return status;
        }
        fprintf(stderr, "xdg-mime: %s: %s\n", file.c_str(), strerror(errno));
        return DocumentError;
    }

    int recheck() const {
        for (const auto &doc : documents) {
            if (!doc.record.empty() && !root.matches(doc.record, doc.path, doc.directory, doc.version)) {
                doc.fail("--base-directory, parent or document changed");
                return EAGAIN;
            }
            std::string type;
            if (!doc.probe(type)) return EAGAIN;
            if (type != doc.mime) {
                doc.fail("document type changed");
                return EAGAIN;
            }
        }
        if (!manifest.empty()) {
            file_version_t current{};
            int fd = open(manifest.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
            bool stale = fd < 0 || fversion(fd, &current) || memcmp(&current, &snapshot, sizeof(current));
            if (fd >= 0 && close(fd)) stale = true;
            if (stale) {
                fputs("xdg-mime: collection list changed or became unreadable\n", stderr);
                return EAGAIN;
            }
        }
        if (!root.current()) {
            fputs("xdg-mime: --base-directory changed\n", stderr);
            return EAGAIN;
        }
        return 0;
    }

    int check_report(const XdgRegistry::Version &base) const {
        if (recheck()) return Conflict;
        if (counts.empty()) return 0;
        const auto &mime = counts.begin()->first;
        XdgRegistry::Version current;
        int error = 0;
        XdgRegistry::read_only_default(mime, current, error);
        if (error || !current.require_profile(base)) return registry_error(tool, mime, error ? error : EAGAIN);
        return 0;
    }
};

int record_changes(const char *action, const XdgRegistry::Choices &choices,
                   const XdgRegistry::Versions &versions, const Collection *collection,
                   const XdgRegistry::Audit *audit) {
    auto check = [&] { return collection && collection->recheck() ? Conflict : 0; };
    return MimeHistory::publish(tool, action, choices, versions, check, audit);
}

enum class HistoryMode { List, Undo, Redo };

int review_history(HistoryMode mode, int count, char **args) {
    using Journal = MimeUndoJournal;
    const bool undo = mode == HistoryMode::Undo, redo = mode == HistoryMode::Redo;
    bool preview = false;
    unsigned long id = 0;
    Collection collection;
    const auto &file = collection.file;
    std::map<std::string, size_t> filter;
    auto invalid = [] { fputs(usage, stderr); return Usage; };
    for (int i = 0; i < count; ++i) {
        std::string arg = args[i];
        if ((undo || redo) && !preview && arg == "--dry-run") preview = true;
        else if (filter.empty() && collection.option(arg)) continue;
        else if (!arg.compare(0, 5, "--id=") || arg == "--id" ||
                   (!arg.empty() && arg.find_first_not_of("0123456789") == arg.npos)) {
            if (id) return invalid();
            if (arg == "--id") {
                if (++i == count) return invalid();
                arg = args[i];
            } else if (arg.front() == '-') arg.erase(0, 5);
            if (arg.empty() || arg.find_first_not_of("0123456789") != arg.npos) return invalid();
            errno = 0;
            id = strtoul(arg.c_str(), nullptr, 10);
            if (errno || !id) return invalid();
        } else {
            if (!file.empty() || arg.empty() || arg.front() == '-' || !filter.emplace(arg, 0).second) return invalid();
            if (!supported(arg)) return AssociationError;
        }
    }

    if (!collection.valid()) return Usage;
    Journal journal;
    if (int status = journal.read_history()) return status;
    MimeHistory::Review review(journal);
    auto &base = review.base;
    if (!file.empty()) {
        int error = 0;
        const auto &first = XdgRegistry::document_types().front();
        XdgRegistry::read_only_default(first, base, error);
        if (error) return registry_error(tool, first, error);
        if (int status = collection.load()) return status;
        filter = collection.counts;
    }
    std::string report;
    auto &versions = review.versions;
    XdgRegistry::Choices changes;
    const auto &latest = review.latest;
    MimeHistory::DesktopGuard desktops;
    std::map<std::string, unsigned long> heads;
    unsigned long newest = 0;
    if (redo) {
        // Undo order, not original edit order, determines the next batch.
        for (const auto &op : journal.operations) {
            for (const auto &[mime, row] : op.rows) {
                if (!row.undo_id) continue;
                heads[mime] = std::max(heads[mime], row.undo_id);
                newest = std::max(newest, row.undo_id);
            }
        }
    }
    bool found = false, conflict = false, unavailable = false;
    for (auto it = journal.operations.rbegin(); it != journal.operations.rend(); ++it) {
        auto &op = *it;
        bool selected = !id || op.id == id;
        if (selected) found = true;
        bool picked = false;
        for (auto &[mime, row] : op.rows) {
            if (!selected && !(redo && row.undo_id == id)) continue;
            found = true;
            if (!filter.empty() && !filter.count(mime)) continue;
            // An original edit may include types that were never undone.
            if (redo && id && filter.empty() && row.state == Journal::Active) continue;
            if (redo && !id && (!row.undo_id || row.undo_id != (filter.empty() ? newest : heads.at(mime)))) continue;
            if (undo && !id && (row.state == Journal::Undone || latest.at(mime) != op.id)) continue;
            picked = true;
            report += "id=" + std::to_string(op.id) + " " + op.action + " " + mime + ": ";
            if (!file.empty()) report += "documents=" + std::to_string(filter.at(mime)) + " ";
            auto before = row.malformed ? "[multiple or malformed] " + quoted_id(row.before) : display(row.before);
            report += before + " -> " + display(row.after);
            if (row.undo_id) report += " undo-id=" + std::to_string(row.undo_id);
            if (redo) {
                if (!row.undo_id || row.undo_id != heads.at(mime) ||
                    (latest.count(mime) && latest.at(mime) > op.id)) {
                    report += row.undo_id ? " conflict: newer undo or edit must be resolved first\n" :
                                            " conflict: no pending redo for this change\n";
                    conflict = true;
                    continue;
                }
                int error = 0;
                auto &version = versions[mime];
                auto current = XdgRegistry::read_only_default(mime, version, error);
                if (error) return registry_error(tool, mime, error);
                if (!base.valid()) base = version;
                if (!version.require_profile(base)) return registry_error(tool, mime, EAGAIN);
                std::string stored;
                if (!local_choice(version, stored) || stored != row.before) {
                    report += " conflict: current=" + current_choice(version) + "\n";
                    conflict = true;
                    continue;
                }
                if (!current.id.empty()) {
                    if (int status = desktops.remember(current.desktop_file)) return status;
                }
                if (!row.after.empty()) {
                    XdgRegistry::Version checked;
                    auto apps = XdgRegistry::scan_applications(mime, checked, error);
                    if (error || !checked.require_profile(base) || !checked.same_association(version))
                        return registry_error(tool, mime, error ? error : EAGAIN);
                    auto app = std::find_if(apps.begin(), apps.end(), [&](const auto &a) { return a.id == row.after; });
                    if (app == apps.end()) {
                        report += " conflict: target handler unavailable; reinstall and retry\n";
                        conflict = true;
                        continue;
                    }
                    unsigned long hash{};
                    if (int status = desktops.remember(app->desktop_file, &hash)) return status;
                    if (row.desktop_hash && row.desktop_hash != hash) {
                        report += " conflict: target .desktop file changed since undo\n";
                        conflict = true;
                        continue;
                    }
                }
                changes.emplace(mime, row.after);
                row.state = Journal::Reapplying;
                report += std::string(preview ? " would-reapply=" : " reapplied=") + display(row.after) + "\n";
                continue;
            }
            if (row.state == Journal::Undone) {
                report += row.undo_id ? " (undone)\n" : " (undone; redo unavailable)\n";
                continue;
            }
            if (row.state == Journal::Uncertain) {
                report += " (uncertain publication; skipped)\n";
                conflict = undo;
                continue;
            }
            if (!undo) { report += '\n'; continue; }
            using Eligibility = MimeHistory::Eligibility;
            auto state = review.inspect(op.id, mime, row);
            if (state == Eligibility::ReadError) return registry_error(tool, mime, review.error);
            if (state == Eligibility::Later) {
                report += " conflict: later operation " + std::to_string(latest.at(mime)) + "\n";
                conflict = true;
                continue;
            }
            if (state == Eligibility::Changed) {
                report += " conflict: current=" + current_choice(versions.at(mime)) + "\n";
                conflict = true;
                continue;
            }
            if (state == Eligibility::Malformed) {
                report += " skipped: previous value cannot be restored as a single desktop ID\n";
                unavailable = true;
                continue;
            }
            if (state != Eligibility::Ready) {
                report += " skipped: previous handler unavailable; reinstall and retry\n";
                unavailable = true;
                continue;
            }
            XdgRegistry::Version checked;
            int error = 0;
            auto apps = XdgRegistry::scan_applications(mime, checked, error);
            if (error || !checked.require_profile(base) || !checked.same_association(versions.at(mime)))
                return registry_error(tool, mime, error ? error : EAGAIN);
            for (const auto &app : apps) {
                if (app.id != row.after && app.id != row.before) continue;
                if (int status = desktops.remember(app.desktop_file, app.id == row.after ? &row.desktop_hash : nullptr))
                    return status;
            }
            changes.emplace(mime, row.before);
            row.state = Journal::Removing;
            if (!preview) report += " undo-id=" + std::to_string(journal.next_id());
            report += std::string(preview ? " would-restore=" : " restored=") + before + "\n";
        }
        if (undo && !id && filter.empty() && picked) break;
    }
    if (id && !found) {
        fprintf(stderr, "xdg-mime: unknown operation %lu\n", id);
        return Usage;
    }
    auto validate = [&] { return collection.recheck() ? Conflict : desktops.check(); };
    if (int status = collection.check_report(base)) return status;
    if (int status = desktops.check()) return status;
    if (preview) {
        for (const auto &[mime, value] : changes) {
            XdgRegistry::Version current;
            int error = 0;
            XdgRegistry::read_only_default(mime, current, error);
            if (error || !current.require_profile(base) || !current.same_association(versions.at(mime)))
                return registry_error(tool, mime, error ? error : EAGAIN);
        }
    }
    if (!preview && !changes.empty()) {
        if (int status = journal.publish(changes, versions, validate)) return status;
    }
    if (int status = output(report.empty() ? "No matching changes.\n" : report)) return status;
    return conflict ? Conflict : unavailable ? AssociationError : 0;
}

int inspect(bool repair, int count, char **args) {
    bool preview = false, action = false, all = false;
    std::string replacement;
    Collection collection;
    const auto &file = collection.file;
    std::vector<std::string> types;
    auto invalid = [] { fputs(usage, stderr); return Usage; };
    for (int i = 0; i < count; ++i) {
        std::string arg = args[i];
        if (arg == "--dry-run" && !preview) preview = true;
        else if (arg == "--all" && !all) all = true;
        else if (collection.option(arg)) continue;
        else if (repair && !action && (arg == "--inherit" || arg == "--replace")) {
            action = true;
            if (arg == "--replace") {
                if (++i == count) return invalid();
                replacement = args[i];
                if (!parse_id(replacement)) return invalid();
            }
        } else {
            if (arg.empty() || arg.front() == '-') return invalid();
            if (!supported(arg)) return AssociationError;
            types.push_back(std::move(arg));
        }
    }
    if (!collection.valid()) return Usage;
    if ((all && !types.empty()) || (!file.empty() && (all || !types.empty())) ||
        (repair && (!action || (!all && types.empty() && file.empty())))) return invalid();

    XdgRegistry::Version base;
    XdgRegistry::Versions versions;
    if (!file.empty()) {
        // Pin the account profile before blocking on a file or producer.
        int error = 0;
        const auto &first = XdgRegistry::document_types().front();
        XdgRegistry::read_only_default(first, base, error);
        if (error) return registry_error(tool, first, error);
        if (int status = collection.load()) return status;
        for (const auto &group : collection.counts) {
            const auto &mime = group.first;
            auto &version = versions[mime];
            XdgRegistry::read_only_default(mime, version, error);
            if (error || !version.require_profile(base)) return registry_error(tool, mime, error ? error : EAGAIN);
            types.push_back(mime);
        }
    }
    if (types.empty()) types = XdgRegistry::document_types();
    XdgRegistry::Audit issues;
    // Pin the profile across planning and publication even without a collection.
    if (repair && !preview && file.empty()) {
        if (int error = XdgRegistry::read_version(types.front(), base)) return registry_error(tool, types.front(), error);
    }
    auto result = repair ? XdgRegistry::repair_defaults(types, replacement, true, issues)
                         : XdgRegistry::audit_defaults(types, issues);
    if (result.status == XdgRegistry::UpdateStatus::Failed) {
        if (result.error == ENOENT && !replacement.empty()) {
            fprintf(stderr, "xdg-mime: %s.desktop is not an available handler for %s\n",
                    replacement.c_str(), result.mime.c_str());
            return AssociationError;
        }
        return registry_error(tool, result.mime, result.error);
    }
    if (int error = report_update(tool, result)) return error;
    std::string report;
    auto append_issue = [&](const XdgRegistry::DefaultAudit &row) {
        report += " stored=" + quoted_id(row.stored) + " reason=" + reason(row.issue);
        report += " effective=" + (row.effective.empty() ? "none" : quoted_id(row.effective));
        if (repair) report += std::string(preview ? " would-set=" : " set=") + display(replacement);
    };
    if (!file.empty()) {
        XdgRegistry::Choices changes;
        for (const auto &[mime, number] : collection.counts) {
            XdgRegistry::Version current;
            int error = 0;
            auto app = XdgRegistry::read_only_default(mime, current, error);
            if (error || !current.require_profile(base) || !current.same_association(versions.at(mime)))
                return registry_error(tool, mime, error ? error : EAGAIN);
            report += mime + ": documents=" + std::to_string(number);
            report += current.has_local_default() ? " origin=local" : " origin=inherited";
            auto issue = std::find_if(issues.begin(), issues.end(), [&](const auto &row) { return row.mime == mime; });
            if (issue != issues.end()) {
                append_issue(*issue);
                if (repair) changes.emplace(mime, replacement);
            } else report += " effective=" + (app.id.empty() ? "none" : quoted_id(app.id + ".desktop"));
            report += '\n';
        }
        if (!preview && !changes.empty()) {
            if (int status = record_changes("repair", changes, versions, &collection, &issues)) return status;
        } else if (int status = collection.check_report(base)) return status;
        return output(report);
    }
    XdgRegistry::Choices changes;
    for (const auto &row : issues) {
        if (repair && !preview) {
            auto &version = versions[row.mime];
            if (int error = XdgRegistry::read_version(row.mime, version)) return registry_error(tool, row.mime, error);
            if (!version.require_profile(base)) return registry_error(tool, row.mime, EAGAIN);
            changes.emplace(row.mime, replacement);
        }
        report += row.mime + ":";
        append_issue(row);
        report += '\n';
    }
    if (!changes.empty()) {
        if (int status = record_changes("repair", changes, versions, nullptr, &issues)) return status;
    }
    return output(report.empty() ? "No broken local defaults.\n" : report);
}

using Types = std::vector<std::string>;

int export_defaults(const Types &types, const Collection &collection, XdgRegistry::Version base) {
    std::string data(header);
    for (const auto &mime : types) {
        XdgRegistry::Version version;
        int error = 0;
        XdgRegistry::read_only_default(mime, version, error);
        if (error) return registry_error(tool, mime, error);
        if (!base.valid()) base = version;
        else if (!version.require_profile(base)) return registry_error(tool, mime, EAGAIN);
        std::string id;
        if (!local_choice(version, id)) {
            fprintf(stderr, "xdg-mime: cannot export multiple or malformed defaults for %s\n", mime.c_str());
            return AssociationError;
        }
        data += mime + "=" + display(id) + "\n";
        if (data.size() + trailer.size() > max_bytes) {
            fputs("xdg-mime: export exceeds 64 KiB\n", stderr);
            return AssociationError;
        }
    }
    data += trailer;
    if (int status = collection.check_report(base)) return status;
    return output(data);
}

int read_choices(const Types &types, XdgRegistry::Choices &choices, Types *kept) {
    std::string data;
    char buffer[4096];
    for (;;) {
        ssize_t n = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            perror("xdg-mime: read MIME map");
            return AssociationError;
        }
        if (!n) break;
        if (data.size() + n > max_bytes) {
            fputs("xdg-mime: MIME map exceeds 64 KiB\n", stderr);
            return AssociationError;
        }
        data.append(buffer, n);
    }
    // The mandatory trailer also detects truncation at a record boundary.
    std::string_view rest(data);
    if (rest.size() <= header.size() + trailer.size() || rest.substr(0, header.size()) != header ||
        rest.substr(rest.size() - trailer.size()) != trailer ||
        std::any_of(rest.begin(), rest.end(), [](unsigned char c) { return (c < 32 && c != '\n') || c == 127; })) {
        fputs("xdg-mime: invalid or incomplete xdg-mime-v1 input\n", stderr);
        return Usage;
    }
    rest.remove_prefix(header.size());
    rest.remove_suffix(trailer.size());
    for (unsigned line = 2; !rest.empty(); ++line) {
        auto end = rest.find('\n');
        auto eq = rest.substr(0, end).find('=');
        if (end == rest.npos || eq == rest.npos || !eq) {
            fprintf(stderr, "xdg-mime: malformed record on line %u\n", line);
            return Usage;
        }
        std::string mime(rest.substr(0, eq)), id(rest.substr(eq + 1, end - eq - 1));
        if (!supported(mime)) return AssociationError;
        if (kept && id == "keep") {
            kept->push_back(mime);
            id.clear();
        } else if (id == "inherit") id.clear();
        else if (!parse_id(id)) {
            fprintf(stderr, "xdg-mime: invalid desktop ID on line %u\n", line);
            return Usage;
        }
        if (!choices.emplace(mime, id).second) {
            fprintf(stderr, "xdg-mime: duplicate MIME type on line %u: %s\n", line, mime.c_str());
            return Usage;
        }
        rest.remove_prefix(end + 1);
    }
    // Validate the whole manifest, but only resolve handlers for selected rows.
    if (!types.empty()) {
        XdgRegistry::Choices selected;
        for (const auto &mime : types) {
            auto row = choices.find(mime);
            if (row == choices.end()) {
                fprintf(stderr, "xdg-mime: missing requested MIME type: %s\n", mime.c_str());
                return Usage;
            }
            selected.insert(*row);
        }
        choices.swap(selected);
    }
    return 0;
}

int prompt(int tty, const std::string &question, const char *allowed, char &answer) {
    for (;;) {
        if (dprintf(tty, "%s", question.c_str()) < 0) {
            perror("xdg-mime: write /dev/tty");
            return AssociationError;
        }
        // Consume the complete line; trailing bytes cannot confirm another prompt.
        answer = 0;
        bool invalid = false;
        for (;;) {
            char c;
            ssize_t n = read(tty, &c, 1);
            if (!n || (n < 0 && errno == EINTR)) return Cancelled;
            if (n < 0) {
                perror("xdg-mime: read /dev/tty");
                return AssociationError;
            }
            if (c == '\n' || c == '\r') break;
            if (!c || answer) invalid = true;
            answer = c;
        }
        if (invalid) continue;
        if (answer >= 'A' && answer <= 'Z') answer += 'a' - 'A';
        if (!answer || answer == 'q') return Cancelled;
        if (strchr(allowed, answer)) return 0;
    }
}

struct Proposal {
    std::string before, value;
    bool available;
};
using Proposals = std::map<std::string, Proposal>;

int review_choices(XdgRegistry::Choices &choices, const Proposals &plan, const std::string &skipped, bool preview) {
    struct Terminal {
        int fd = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
        ~Terminal() { if (fd >= 0) close(fd); }
    } tty;
    if (tty.fd < 0 || !isatty(tty.fd)) {
        fputs("xdg-mime: review requires a controlling terminal (/dev/tty)\n", stderr);
        return AssociationError;
    }
    if (!skipped.empty() && dprintf(tty.fd, "%s", skipped.c_str()) < 0) {
        perror("xdg-mime: write /dev/tty");
        return AssociationError;
    }
    XdgRegistry::Choices selected;
    std::string summary;
    char answer;
    for (const auto &[mime, id] : choices) {
        const auto &row = plan.at(mime);
        const char *actions = row.available ? "\n[a]pply / [k]eep local / [i]nherit / [q] cancel all: "
                                            : "\n[k]eep local / [i]nherit / [q] cancel all: ";
        if (int status = prompt(tty.fd, row.before + row.value + actions,
                                row.available ? "aki" : "ki", answer)) return status;
        if (answer == 'k') continue;
        auto &choice = selected[mime];
        if (answer == 'a') choice = id;
        summary += row.before + display(choice) + "\n";
    }
    if (!preview && !selected.empty()) {
        if (int status = prompt(tty.fd, summary + "Save all selected defaults? [y/N]: ", "yn", answer)) return status;
        if (answer != 'y') return Cancelled;
    }
    choices.swap(selected);
    return 0;
}

enum class Transfer { Export, Import, Repair };

// Handler snapshots in Version compare desktop paths, not edits in place.
struct RepairGuard : MimeHistory::DesktopGuard {
    Types types;
    XdgRegistry::Audit issues;

    int check() const {
        XdgRegistry::Audit current;
        auto result = XdgRegistry::audit_defaults(types, current);
        if (int status = report_update(tool, result)) return status;
        if (!std::equal(issues.begin(), issues.end(), current.begin(), current.end(), [](const auto &a, const auto &b) {
                return a.mime == b.mime && a.issue == b.issue && a.stored == b.stored && a.effective == b.effective;
            })) return registry_error(tool, "repair diagnosis", EAGAIN);
        return DesktopGuard::check();
    }
};

int apply_map(const Types &types, bool repair, bool preview, bool review, const Collection &collection,
              const XdgRegistry::Version &base) {
    XdgRegistry::Choices choices;
    Types kept;
    if (int error = read_choices(types, choices, repair ? &kept : nullptr)) return error;
    const bool filtered = !collection.counts.empty();
    std::string skipped;
    if (filtered) {
        for (auto it = choices.begin(); it != choices.end();) {
            if (collection.counts.count(it->first)) { ++it; continue; }
            skipped += it->first + ": skipped (outside collection)\n";
            it = choices.erase(it);
        }
        for (const auto &[mime, count] : collection.counts) {
            if (!choices.count(mime))
                skipped += mime + ": documents=" + std::to_string(count) + (repair ? " skipped (not in plan)\n" : " skipped (not in backup)\n");
        }
    }

    // Keep the exact handler and profile snapshots used to display each decision.
    XdgRegistry::Versions versions;
    Proposals plan;
    RepairGuard guard;
    if (repair && !choices.empty()) {
        for (const auto &entry : choices) guard.types.push_back(entry.first);
        auto result = XdgRegistry::audit_defaults(guard.types, guard.issues);
        if (int status = report_update(tool, result)) return status;
        for (const auto &mime : guard.types) {
            auto issue = std::find_if(guard.issues.begin(), guard.issues.end(), [&](const auto &row) { return row.mime == mime; });
            std::string prefix = mime + ": ";
            if (filtered) prefix += "documents=" + std::to_string(collection.counts.at(mime)) + " ";
            if (issue == guard.issues.end()) {
                skipped += prefix + "skipped (healthy or inherited)\n";
                choices.erase(mime);
                continue;
            }
            prefix += "stored=" + quoted_id(issue->stored) + " reason=" + reason(issue->issue);
            prefix += " effective=" + (issue->effective.empty() ? "none" : quoted_id(issue->effective));
            if (std::find(kept.begin(), kept.end(), mime) != kept.end()) {
                skipped += prefix + " decision=keep\n";
                choices.erase(mime);
            } else plan[mime].before = prefix + " -> ";
        }
    }
    bool unavailable = false;
    for (const auto &[mime, id] : choices) {
        auto &version = versions[mime];
        int error = 0;
        auto apps = XdgRegistry::scan_applications(mime, version, error);
        if (error || !version.require_profile(base)) return registry_error(tool, mime, error ? error : EAGAIN);
        auto &row = plan[mime];
        if (!repair) {
            row.before = mime + ": ";
            if (filtered) row.before += "documents=" + std::to_string(collection.counts.at(mime)) + " ";
            row.before += current_choice(version) + " -> ";
        }
        row.value = display(id);
        auto handler = std::find_if(apps.begin(), apps.end(), [&](const auto &app) {
            return app.id == id;
        });
        row.available = id.empty() || handler != apps.end();
        if (repair && !apps.empty()) {
            if (int status = guard.remember(apps.front().desktop_file)) return status;
            if (handler != apps.end()) {
                if (int status = guard.remember(handler->desktop_file)) return status;
            }
        }
        if (!row.available) {
            row.value += " (unavailable)";
            if (!review) {
                select_app(tool, mime, apps, id);
                unavailable = true;
            }
        } else if (filtered && !id.empty()) row.value += " (available)";
    }
    if (int status = collection.check_report(base)) return status;
    if (review && !choices.empty()) {
        if (int error = review_choices(choices, plan, skipped, preview)) return error;
        if (int status = collection.check_report(base)) return status;
    }
    std::string changes;
    for (const auto &[mime, row] : plan) {
        const auto &version = versions.at(mime);
        auto selected = choices.find(mime);
        if (repair || review || filtered) {
            XdgRegistry::Version current;
            int error = 0;
            if (repair && selected != choices.end() && !selected->second.empty() && row.available) {
                auto apps = XdgRegistry::scan_applications(mime, current, error);
                if (!error && std::none_of(apps.begin(), apps.end(), [&](const auto &app) {
                        return app.id == selected->second;
                    })) return registry_error(tool, mime, EAGAIN);
            } else XdgRegistry::read_only_default(mime, current, error);
            if (error) return registry_error(tool, mime, error);
            if (!current.require_profile(base) || !current.same_association(version))
                return registry_error(tool, mime, EAGAIN);
        }
        if (repair || filtered) {
            changes += row.before + row.value;
            if (review) changes += " decision=" + (selected == choices.end() ? std::string("keep") : display(selected->second));
            changes += '\n';
        } else if (preview && selected != choices.end()) {
            const auto &id = selected->second;
            std::string old;
            if (local_choice(version, old) && old == id) continue;
            changes += row.before + display(id) + "\n";
        }
    }
    if (repair || filtered) changes += skipped;
    if (choices.empty() || (preview && changes.empty())) changes += "No changes.\n";
    if (!changes.empty() && output(changes)) return AssociationError;
    if (unavailable) return AssociationError;
    if (preview || choices.empty()) return 0;
    if (repair) {
        auto validate = [&] { return collection.recheck() ? Conflict : guard.check(); };
        return MimeHistory::publish(tool, "repair", choices, versions, validate, &guard.issues);
    }
    return record_changes("import", choices, versions, &collection);
}

int transfer(Transfer mode, int count, char **args) {
    const bool importing = mode != Transfer::Export;
    Types types;
    Collection collection;
    const auto &file = collection.file;
    bool preview = false, review = false, plan = false;
    for (int i = 0; i < count; ++i) {
        std::string arg = args[i];
        if (mode == Transfer::Repair && !plan && arg == "--plan") plan = true;
        else if (importing && !preview && arg == "--dry-run") preview = true;
        else if (importing && !review && (arg == "--review" || arg == "--interactive")) review = true;
        else if (types.empty() && collection.option(arg)) {
            if (importing && file == "-") {
                fputs("xdg-mime: MIME map uses stdin; --files0-from requires a named file\n", stderr);
                return Usage;
            }
        } else if (!file.empty() || arg.empty() || arg.front() == '-' || std::find(types.begin(), types.end(), arg) != types.end()) {
            fprintf(stderr, "xdg-mime: invalid or repeated argument: %s\n", arg.c_str());
            return Usage;
        } else {
            if (!supported(arg)) return AssociationError;
            types.push_back(std::move(arg));
        }
    }
    if (!collection.valid()) return Usage;
    // Pin the profile before blocking on either input.
    XdgRegistry::Version base;
    if (importing || !file.empty()) {
        const auto &first = XdgRegistry::document_types().front();
        int error = 0;
        if (preview || mode != Transfer::Import || !file.empty()) XdgRegistry::read_only_default(first, base, error);
        else error = XdgRegistry::read_version(first, base);
        if (error) return registry_error(tool, first, error);
    }
    if (!file.empty()) {
        if (int error = collection.load()) return error;
    }
    if (importing) return apply_map(types, mode == Transfer::Repair, preview, review, collection, base);
    for (const auto &group : collection.counts) types.push_back(group.first);
    return export_defaults(types.empty() ? XdgRegistry::document_types() : types, collection, std::move(base));
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        fputs(usage, stdout);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "export")) return transfer(Transfer::Export, argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "import")) return transfer(Transfer::Import, argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "history")) return review_history(HistoryMode::List, argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "undo")) return review_history(HistoryMode::Undo, argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "redo")) return review_history(HistoryMode::Redo, argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "audit")) return inspect(false, argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "repair")) {
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--plan")) continue;
            return transfer(Transfer::Repair, argc - 2, argv + 2);
        }
        return inspect(true, argc - 2, argv + 2);
    }
    if (argc >= 4 && !strcmp(argv[1], "query")) {
        if (argc == 4 && !strcmp(argv[2], "default")) return query(Query::Default, argv[3]);
        if (argc == 4 && !strcmp(argv[2], "handlers")) return query(Query::Handlers, argv[3]);
        if (argc == 4 && !strcmp(argv[2], "origin")) return query(Query::Origin, argv[3]);
        if (!strcmp(argv[2], "filetype") && (argc == 4 || (argc == 5 && !strcmp(argv[3], "--")))) {
            Document doc(tool);
            if (!doc.prepare(argv[argc - 1])) return DocumentError;
            return puts(doc.mime.c_str()) < 0 ? DocumentError : 0;
        }
    }
    if (argc >= 4 && !strcmp(argv[1], "default")) return change_defaults(argv[2], argc - 3, argv + 3);
    if (argc >= 3 && !strcmp(argv[1], "reset")) return change_defaults(nullptr, argc - 2, argv + 2);
    fputs(usage, stderr);
    return Usage;
}
