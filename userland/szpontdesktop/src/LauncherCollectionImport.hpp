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
        LauncherPositionReview position;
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
    bool positions{}, versioned{}, explicit_base{}, applying{};
    size_t editing{std::string::npos};
    std::vector<Row> rows;
    std::map<std::string, Handlers> handlers;
    std::vector<std::vector<std::string>> commands;
    Recovery account;
    std::atomic<bool> stop{}, done{};
    enum class Result { Ready, Invalid, ManifestChanged, BaseChanged, ReportError, ThreadError };
    Result result{};

    explicit LauncherCollectionImport(Source file) : source(std::move(file)) {
        positions = DocumentLaunch::manifest(source.path) == DocumentLaunch::Manifest::Positions;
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
        constexpr auto magic = DocumentLaunch::position_header;
        versioned = input.substr(0, magic.size()) == magic;
        if (versioned) {
            positions = true;
            input.remove_prefix(magic.size());
        }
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
            if (positions && !row.position.parse(field, versioned)) return false;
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
            if (!LauncherPositionReview::accepts(app, positions, versioned)) continue;
            result.apps.emplace_back(app.id, app.name);
        }
        return result;
    }

    Report::Reason inspect(Row &row, OpenCollectionRoot &root, std::map<std::string, Handlers> &cache,
                           LauncherPositionReview::Batch &decoded) {
        auto &item = row.item;
        if (!applying) row.position.result = {};
        if (!root.valid_record(row.record)) {
            row.outside = true;
            return Report::Recognition;
        }
        if (row.position.unsupported) return Report::Encoding;
        XdgCli::Document doc("launcher");
        doc.approved = true;
        if (!root.snapshot(row.record, doc.path, doc.directory, doc.version, &doc.operand)) {
            int error = errno;
            row.outside = error == ELOOP;
            return Report::issue(error, error == EAGAIN ? Report::Changed : Report::Recognition);
        }
        bool recheck = applying || editing != std::string::npos;
        if (recheck && Report::changed_guard(item, root.version(), doc) != Report::Unsent) return Report::Changed;
        doc.parent = doc.path.substr(0, std::max<size_t>(1, doc.path.rfind('/')));
        item.path = doc.path;
        item.file = doc.version;
        item.parent = doc.directory;
        item.base = root.version();
        if (!decoded.probe(doc)) return Report::issue(errno, Report::Recognition);
        // An apply pass can reuse the reviewed result only after changed_guard
        // has checked the exact file version, parent and root above.
        if (positions && !applying) decoded.add(doc, row.position);
        if (versioned) LauncherPositionReview::infer_text(doc);
        if (doc.mime.empty()) return Report::Recognition;
        if (positions && doc.mime != "text/plain" && XdgRegistry::document_parent(doc.mime) != "text/plain")
            return Report::Recognition;
        auto &available = resolve(cache, doc.mime);
        if (!recheck) item.mime = doc.mime;
        if (available.apps.empty()) return Report::NoApp;
        if (recheck) {
            const auto &reviewed = handlers.at(item.mime);
            if (item.mime != doc.mime || !available.version.same_association(reviewed.version)) return Report::Changed;
            if (row.choice >= available.apps.size() || available.apps[row.choice] != reviewed.apps[row.choice])
                return Report::NoApp;
        }
        if (!recheck && positions) {
            auto editor = std::find_if(available.apps.begin(), available.apps.end(), [](const auto &a) { return a.first == "szpontedit"; });
            if (editor != available.apps.end()) row.choice = editor - available.apps.begin();
        }
        if (!row.position.approved && (row.position.line || !row.position.original.matches(item.file))) {
            row.position.confirmable = !applying;
            return Report::Changed;
        }
        return Report::Unsent;
    }

    void check_conflicts() {
        std::map<std::tuple<unsigned long, unsigned long, unsigned long>, std::string> encodings;
        for (auto &row : rows) {
            if (!row.selected) continue;
            auto &v = row.item.file;
            auto [it, fresh] = encodings.try_emplace({v.filesystem, v.inode, v.generation}, row.position.original.encoding);
            if (!fresh && it->second != row.position.original.encoding) it->second.clear();
        }
        for (auto &row : rows) {
            auto &v = row.item.file;
            if (row.selected && encodings.at({v.filesystem, v.inode, v.generation}).empty()) {
                row.selected = false;
                row.item.reason = Report::EncodingConflict;
            }
        }
    }

    void approve(Row &row) {
        if (row.position.confirmable) {
            row.position.approved = true;
            row.position.confirmable = false;
        } else if (row.item.reason != Report::EncodingConflict) return;
        for (auto &other : rows) {
            if (!DocumentLaunch::same_object(other.item.file, row.item.file)) continue;
            if (other.position.original.encoding != row.position.original.encoding && other.item.reason == Report::Unsent) {
                other.selected = false;
                other.item.reason = Report::EncodingConflict;
            } else if (other.position.original.encoding == row.position.original.encoding && other.item.reason == Report::EncodingConflict) {
                other.item.reason = Report::Unsent;
            }
        }
        row.item.reason = Report::Unsent;
        row.selected = true;
    }

    // Relative names expand at dispatch. Pack complete tabs first so a late
    // hit cannot be separated from its document by the editor's batch limits.
    bool save_positions(const std::string &app, const std::vector<size_t> &indices) {
        std::map<std::tuple<unsigned long, unsigned long, unsigned long>, size_t> tabs;
        std::vector<std::vector<size_t>> hits;
        std::vector<size_t> batch;
        // A correction may grow the literal report beyond its input limit.
        // Count pending rows and preserved leading zeros separately from argv.
        const size_t header = versioned ? DocumentLaunch::position_header.size() : 0;
        size_t bytes = header;
        auto fits = [&](const Row &row) {
            const auto &p = row.position;
            size_t size = row.record.size() + 3;
            if (versioned) size += p.original.metadata.size() + 1;
            if (p.approved && p.line) size += std::to_string(p.line).size() + std::to_string(p.column).size();
            else size += p.original.line_field.size() + p.original.column_field.size();
            if (size > Recovery::max_bytes - header) { errno = EINVAL; return false; }
            if (size > Recovery::max_bytes - bytes) { errno = E2BIG; return false; }
            bytes += size;
            return true;
        };
        OpenPositionBatch budget;
        auto flush = [&] {
            std::sort(batch.begin(), batch.end());
            if (!save(app, batch)) return false;
            batch.clear();
            budget = {};
            bytes = header;
            return true;
        };
        for (auto i : indices) {
            auto &row = rows[i];
            if (!row.selected || row.item.reason != Report::Unsent) {
                if (!fits(row) && (errno != E2BIG || !flush() || !fits(row))) return false;
                batch.push_back(i);
                continue;
            }
            auto &v = row.item.file;
            auto [it, fresh] = tabs.try_emplace({v.filesystem, v.inode, v.generation}, hits.size());
            if (fresh) hits.emplace_back();
            hits[it->second].push_back(i);
        }
        auto add = [&](size_t i) {
            auto &row = rows[i];
            auto &pos = row.position;
            return fits(row) && budget.add(row.item.path, row.item.file, pos.requested_line(), pos.requested_column(), pos.original.encoding);
        };
        for (const auto &tab : hits) {
            if (!std::all_of(tab.begin(), tab.end(), add)) {
                if (errno != E2BIG || (!batch.empty() && !flush())) return false;
                budget = {};
                bytes = header;
                // A single tab can itself exceed the sealed stream limit.
                for (auto i : tab) {
                    if (!add(i) && (errno != E2BIG || batch.empty() || !flush() || !add(i))) return false;
                    batch.push_back(i);
                }
            } else batch.insert(batch.end(), tab.begin(), tab.end());
        }
        return batch.empty() || flush();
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
        report.versioned = versioned;
        report.base = base;
        std::vector<std::string> operands;
        std::string indices;
        for (auto index : group) {
            auto &row = rows[index];
            operands.push_back(row.record);
            report.items.push_back(row.item);
            row.position.export_to(report.items.back());
            if (row.selected && row.item.reason == Report::Unsent)
                indices += (indices.empty() ? "" : ",") + std::to_string(operands.size());
        }
        if (stop || !current() || !report.checkpoint(operands)) return false;
        if (!indices.empty()) {
            auto &args = commands.emplace_back();
            args = {DocumentLaunch::opener, "--retry-report=" + account.name,
                    "--report-version=" + report.revision()};
            Recovery::append_indices(args, indices);
            // xdg-open accepts --app ID as two distinct argv elements.
            if (!app.empty()) args.insert(args.end(), {"--app", app});
        }
        return true;
    }

    Result prepare() {
        commands.clear();
        if (!read_source()) return Result::ManifestChanged;
        bool edit = editing != std::string::npos;
        if (!applying && !edit && !parse()) return Result::Invalid;
        OpenCollectionRoot root;
        if (!root.prepare(base.c_str(), true) || (directory.filesystem && !DocumentLaunch::same_object(directory, root.version())))
            return Result::BaseChanged;
        directory = root.version();
        std::map<std::string, Handlers> cache;
        LauncherPositionReview::Batch decoded;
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
            if (edit && i != editing) continue;
            auto &row = rows[i];
            if (!applying || row.selected) row.item.reason = inspect(row, root, cache, decoded);
        }
        decoded.check(&stop);
        for (size_t i = 0; i < rows.size() && !stop; ++i) {
            if (edit && i != editing) continue;
            auto &row = rows[i];
            auto &item = row.item;
            if (applying && (row.outside || row.position.unsupported || item.reason == Report::Duplicate ||
                             (!row.selected && item.reason == Report::Unsent))) continue;
            if ((!applying || row.selected) && (item.reason == Report::Unsent || row.position.confirmable) &&
                !root.matches(row.record, item.path, item.parent, item.file)) {
                item.reason = Report::Changed;
                row.position.result = {};
                row.position.confirmable = false;
            } else if ((!applying || row.selected) && row.position.result.reason != Report::Unsent) {
                item.reason = row.position.result.reason;
                row.position.confirmable = false;
            }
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
        if (edit) return Result::Ready;
        if (!applying) {
            if (versioned) check_conflicts();
            handlers = std::move(cache);
        } else {
            if (!account.account(true)) return Result::ReportError;
            for (auto &[app, indices] : groups) {
                if (positions) {
                    if (!save_positions(app, indices)) return Result::ReportError;
                    continue;
                }
                auto limit = Recovery::file_batch;
                for (size_t i = 0; i < indices.size(); i += limit) {
                    auto end = std::min(indices.size(), i + limit);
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
