#pragma once

#include "LauncherCollectionRecovery.hpp"

namespace SzpontDesktop {

// Native counterpart of xdg-open --review. Only the UI thread can dispatch a
// completed plan; a detached reader never owns or calls back into a window.
struct LauncherCollectionImport {
    using Recovery = LauncherCollectionRecovery;
    using Report = Recovery::Report;
    using Source = SzpontUI::FilePicker::OpenFile;
    struct Row {
        std::string record;
        Report::Item item;
        size_t choice{};
        bool selected{}, outside{};
    };
    struct Handlers {
        Recovery::Apps apps;
        XdgRegistry::Version version;
    };
    Source source;
    std::string bytes, base;
    file_version_t directory{};
    bool positions{}, explicit_base{}, applying{};
    std::vector<Row> rows;
    std::map<std::string, Handlers> handlers;
    std::vector<std::vector<std::string>> commands;
    Recovery account;
    std::atomic<bool> stop{}, done{};
    enum class Result { Ready, Invalid, ManifestChanged, BaseChanged, ReportError, ThreadError };
    Result result{};

    explicit LauncherCollectionImport(Source file) : source(std::move(file)) {
        auto dot = source.path.rfind('.');
        positions = dot != source.path.npos && !strcasecmp(source.path.c_str() + dot, ".positions0");
    }

    std::string parent() const { return source.path.substr(0, std::max<size_t>(1, source.path.rfind('/'))); }

    bool current() const {
        file_version_t dir{}, file{};
        return !szpont_lversion(parent().c_str(), &dir) && DocumentLaunch::same_object(dir, source.parent) &&
               !szpont_lversion(source.path.c_str(), &file) && DocumentLaunch::same_object(file, source.version) &&
               file.changes == source.version.changes;
    }

    bool read_source() {
        if (!current()) return false;
        int fd = open(source.path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW | O_NOCTTY);
        if (fd < 0) return false;
        struct stat st{};
        file_version_t file{};
        bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && !fversion(fd, &file) &&
                  DocumentLaunch::same_object(file, source.version) && file.changes == source.version.changes;
        std::string data;
        while (ok && !stop) {
            char buffer[8192];
            auto n = read(fd, buffer, sizeof(buffer));
            if (n < 0 && errno == EINTR) continue;
            if (!n) break;
            if (n < 0 || data.size() + n > OpenPositionBatch::max_bytes) { ok = false; break; }
            data.append(buffer, n);
        }
        if (close(fd) || !ok || stop || !current()) return false;
        if (!bytes.empty()) return bytes == data;
        bytes = std::move(data);
        return true;
    }

    // --files0-from and --positions0-from are literal byte streams, not URIs.
    bool parse() {
        rows.clear();
        std::string_view input(bytes);
        auto field = [&] {
            auto end = input.find('\0');
            if (!end || end == input.npos) return std::string_view{};
            auto value = input.substr(0, end);
            input.remove_prefix(end + 1);
            return value;
        };
        bool relative = explicit_base;
        while (!input.empty()) {
            if (stop || rows.size() == OpenPositionBatch::max_records) return false;
            auto path = field();
            if (path.empty() || path.size() >= PATH_MAX) return false;
            auto &row = rows.emplace_back();
            row.record = path;
            relative |= path.front() != '/';
            auto &pos = row.item.position;
            if (positions && (!pos.number(field(), pos.line) || !pos.number(field(), pos.column))) return false;
        }
        // Never let an absolute operand bypass --base-directory in a mixed list.
        if (!explicit_base) {
            base = relative ? parent() : "/";
            directory = relative ? source.parent : file_version_t{};
        }
        if (!relative) for (auto &row : rows) row.record.erase(0, 1);
        return !rows.empty();
    }

    Handlers &resolve(std::map<std::string, Handlers> &cache, const std::string &mime) const {
        auto [it, fresh] = cache.try_emplace(mime);
        auto &result = it->second;
        if (!fresh) return result;
        int error = 0;
        auto apps = XdgRegistry::scan_applications(mime, result.version, error);
        if (!error) for (const auto &app : apps) {
            if (!app.document_batch_size()) continue;
            if (positions && app.position_format() == XdgApp::PositionFormat::Unsupported) continue;
            result.apps.emplace_back(app.id, app.name);
        }
        return result;
    }

    Report::Reason inspect(Row &row, OpenCollectionRoot &root, std::map<std::string, Handlers> &cache) {
        auto &item = row.item;
        if (!root.valid_record(row.record)) {
            row.outside = true;
            return Report::Recognition;
        }
        XdgCli::Document doc("launcher");
        doc.approved = true;
        if (!root.snapshot(row.record, doc.path, doc.directory, doc.version, &doc.operand)) {
            int error = errno;
            row.outside = error == ELOOP;
            return Report::issue(error, error == EAGAIN ? Report::Changed : Report::Recognition);
        }
        if (applying && Report::changed_guard(item, root.version(), doc) != Report::Unsent) return Report::Changed;
        doc.parent = doc.path.substr(0, std::max<size_t>(1, doc.path.rfind('/')));
        item.path = doc.path;
        item.file = doc.version;
        item.parent = doc.directory;
        item.base = root.version();
        if (!doc.probe(doc.mime) || doc.mime.empty()) return Report::Recognition;
        if (positions && doc.mime != "text/plain" && XdgRegistry::document_parent(doc.mime) != "text/plain")
            return Report::Recognition;
        auto &available = resolve(cache, doc.mime);
        if (applying) {
            const auto &reviewed = handlers.at(item.mime);
            if (item.mime != doc.mime || !available.version.same_association(reviewed.version)) return Report::Changed;
            if (row.choice >= available.apps.size() || available.apps[row.choice] != reviewed.apps[row.choice])
                return Report::NoApp;
        }
        item.mime = doc.mime;
        if (available.apps.empty()) return Report::NoApp;
        if (!applying && positions) {
            auto editor = std::find_if(available.apps.begin(), available.apps.end(), [](const auto &a) { return a.first == "szpontedit"; });
            if (editor != available.apps.end()) row.choice = editor - available.apps.begin();
        }
        return Report::Unsent;
    }

    // Persist the reviewed operands, versions and coordinates, not a temporary
    // unguarded path list. A report has one --app and fits the F12 reader.
    bool save(const std::string &app, const std::vector<size_t> &group) {
        unsigned long nonce;
        if (getentropy(&nonce, sizeof(nonce))) return false;
        account.name = account.directory + '/';
        DocumentLaunch::append_word(account.name, time(nullptr));
        DocumentLaunch::append_word(account.name, nonce);
        Report report;
        report.name = account.name.c_str();
        report.rooted = report.literal = true;
        report.positioned = positions;
        report.base = base;
        std::vector<std::string> operands;
        std::string indices;
        for (auto index : group) {
            auto &row = rows[index];
            operands.push_back(row.record);
            report.items.push_back(row.item);
            if (row.selected && row.item.reason == Report::Unsent)
                indices += (indices.empty() ? "" : ",") + std::to_string(operands.size());
        }
        if (stop || !current() || !report.checkpoint(operands)) return false;
        if (!indices.empty()) {
            auto &args = commands.emplace_back();
            args = {DocumentLaunch::opener, "--retry-report=" + account.name,
                    "--report-version=" + report.revision(), "--index=" + indices};
            // xdg-open accepts --app ID as two distinct argv elements.
            if (!app.empty()) args.insert(args.end(), {"--app", app});
        }
        return true;
    }

    Result prepare() {
        commands.clear();
        if (!read_source()) return Result::ManifestChanged;
        if (!applying && !parse()) return Result::Invalid;
        OpenCollectionRoot root;
        if (!root.prepare(base.c_str(), true) || (directory.filesystem && !DocumentLaunch::same_object(directory, root.version())))
            return Result::BaseChanged;
        directory = root.version();
        std::map<std::string, Handlers> cache;
        std::set<std::string> seen;
        std::map<std::string, std::vector<size_t>> groups;
        std::string primary;
        if (applying && positions) {
            for (const auto &row : rows) if (row.selected) {
                primary = handlers.at(row.item.mime).apps.at(row.choice).first;
                break;
            }
        }
        for (size_t i = 0; i < rows.size() && !stop; ++i) {
            auto &row = rows[i];
            auto &item = row.item;
            if (applying && (row.outside || item.reason == Report::Duplicate ||
                             (!row.selected && item.reason == Report::Unsent))) continue;
            if (!applying || row.selected) item.reason = inspect(row, root, cache);
            if (!applying) {
                if (!positions && item.reason == Report::Unsent && !seen.insert(item.path).second) item.reason = Report::Duplicate;
                row.selected = item.reason == Report::Unsent;
            } else {
                // Keep default associations together, including unavailable
                // records. Only explicit overrides need a separate dispatch.
                std::string app = primary;
                if (row.selected && (positions || row.choice)) app = handlers.at(item.mime).apps.at(row.choice).first;
                groups[app].push_back(i);
            }
        }
        if (stop || !current()) return Result::ManifestChanged;
        if (!root.current()) return Result::BaseChanged;
        if (!applying) handlers = std::move(cache);
        else {
            if (!account.account(true)) return Result::ReportError;
            for (auto &[app, indices] : groups) {
                for (size_t i = 0; i < indices.size(); i += Recovery::max_paths) {
                    auto end = std::min(indices.size(), i + Recovery::max_paths);
                    if (!save(app, {indices.begin() + i, indices.begin() + end})) return Result::ReportError;
                }
            }
            if (!current()) return Result::ManifestChanged;
        }
        return Result::Ready;
    }

    static void *run(void *data) {
        std::unique_ptr<std::shared_ptr<LauncherCollectionImport>> owner(static_cast<std::shared_ptr<LauncherCollectionImport> *>(data));
        auto &job = **owner;
        job.result = job.prepare();
        job.done = true;
        return nullptr;
    }
};
} // namespace SzpontDesktop
