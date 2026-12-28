#pragma once

#include "Shell.hpp"
#include "OpenCollectionReport.hpp"
#include "OpenPositionBatch.hpp"
#include "LauncherPositionReview.hpp"
#include "../../szponter/DocumentSearch.hpp"
#include <dirent.h>
#include <ctime>

namespace SzpontDesktop {

namespace Collection {
#include "GrepMatchReport.hpp"
}

// Each worker reopens the report. No file lock or descriptor survives a UI
// prompt, and the child must acquire the exact revision we just approved.
struct LauncherCollectionRecovery {
    using Report = Collection::OpenCollectionReport;
    using Files = SessionMenu::ClipboardFiles;
    static constexpr size_t max_paths = OpenPositionBatch::max_records, max_bytes = OpenPositionBatch::max_bytes;
    static constexpr size_t file_batch = 256;
    enum class Action { Create, Load, Preview, Apply, Forget };
    enum class Change { Original, File, Project };
    struct Row {
        Report::Item item;
        LauncherPositionReview position;
        DocumentLaunch::File candidate;
        file_version_t candidate_root{};
        std::string mime, suggestion, problem;
        bool selected{}, changed{};
        bool selectable() const {
            return !item.uncertain && item.reason != Report::Unknown && !Report::historical(item);
        }
    };
    Action action{Action::Load};
    Change change{Change::Original};
    std::string directory, name, base, revision, target, app;
    std::vector<std::string> names, operands, command;
    std::vector<Row> rows;
    std::vector<std::pair<std::string, std::string>> choices;
    Files files;
    bool valid{}, preview{}, encoded{}, pending{};
    uid_t uid{geteuid()};

    bool account(bool create = false) {
        auto home = getenv("HOME");
        auto profile = SzpontUI::ProfileIO::profile_directory();
        if (!home || *home != '/' || uid != geteuid() || uid != getuid() || profile.empty() ||
            profile.find(std::string(home) + '/') != 0 || profile.find("/../") != profile.npos ||
            profile.find("/./") != profile.npos || profile.find("//") != profile.npos) return false;
        auto path = profile + "/launcher-reports-" + std::to_string(uid);
        if (!directory.empty() && directory != path) return false;
        directory = path;
        char canonical[PATH_MAX];
        if (!realpath(home, canonical) || strcmp(canonical, home)) return false;
        for (size_t end = strlen(home);; end = path.find('/', end + 1)) {
            auto part = path.substr(0, end);
            struct stat st{};
            if (lstat(part.c_str(), &st)) {
                if (!create || errno != ENOENT || (mkdir(part.c_str(), 0700) && errno != EEXIST) ||
                    lstat(part.c_str(), &st)) return false;
            }
            if (!S_ISDIR(st.st_mode) || st.st_uid != uid || (st.st_mode & 0022)) return false;
            if (end == path.npos) return !(st.st_mode & 0077) && realpath(path.c_str(), canonical) && path == canonical;
        }
    }

    bool scan() {
        names.clear();
        auto *dir = opendir(directory.c_str());
        if (!dir) return false;
        while (auto *e = readdir(dir)) {
            std::string leaf(e->d_name);
            if (leaf.size() == 32 && leaf.find_first_not_of("0123456789abcdef") == leaf.npos)
                names.push_back(directory + '/' + leaf);
        }
        closedir(dir);
        std::sort(names.rbegin(), names.rend());
        return true;
    }

    // Match reports retain their immutable SZGREP1 payload. Only xdg-open
    // verifies the source context and delivers the selected encoded hits.
    std::string match_bytes;
    bool restore_matches(std::string_view data, Report &report) {
        Collection::GrepMatchReport matches;
        int fd = OpenPositionBatch::sealed_input("launcher-matches", data);
        if (fd < 0) return false;
        bool ok = matches.read_report(fd, max_bytes, 4096);
        if (close(fd) || !ok || matches.hits.size() > max_paths) return false;
        for (auto i : matches.hits) {
            operands.emplace_back(matches.records[i].path);
            report.items.emplace_back().position = matches.records[i].position;
        }
        match_bytes = std::move(matches.bytes);
        report.matches = match_bytes;
        return true;
    }

    // The retry reader compares literal encoding names. Pin reviewed automatic
    // hits in a replacement plan and replay every verified journal frame, so
    // a retry retains deliveries, uncertain intents and previous relocations.
    struct Replacement {
        Report staged;
        std::string path;
        ~Replacement() { if (staged.created) staged.journal.discard(); }

        bool publish(Report &original, const std::string &directory) {
            int fd = open(directory.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
            if (fd < 0) return false;
            bool ok = original.attached() && staged.attached() &&
                !szpont_publish_file(path.c_str(), original.name, 0, &staged.report_file, &original.report_file) && !fsync(fd);
            return !close(fd) && ok;
        }
    };

    bool load(Report &report, Replacement *replacement = nullptr) {
        struct stat st{};
        report.name = name.c_str();
        operands.clear();
        if (lstat(report.name, &st) || !S_ISREG(st.st_mode) || (st.st_mode & 0077) || st.st_uid != uid ||
            szpont_lversion(report.name, &report.report_file) ||
            !report.journal.load(report.name, action == Action::Apply || action == Action::Forget,
                [&](Report::Reader &in, bool plan) {
                    auto frame = in.data;
                    if (!report.decode(in, plan, *this)) return false;
                    if (!replacement || !report.versioned) return true;
                    auto &staged = replacement->staged;
                    if (!plan) return !staged.created || staged.journal.append({std::string(frame)});
                    if (rows.size() != report.items.size()) return false;
                    for (size_t i = 0; i < rows.size(); ++i) {
                        auto &row = rows[i];
                        if (!row.selected || !row.position.automatic()) continue;
                        auto &pos = report.items[i].position;
                        if (pos.metadata != row.position.original.metadata || row.position.encoding().empty()) return false;
                        row.position.pin_encoding(pos);
                        staged.versioned = true;
                    }
                    if (!staged.versioned) return true;
                    unsigned long nonce;
                    if (getentropy(&nonce, sizeof(nonce))) return false;
                    replacement->path = directory + "/.retry-";
                    DocumentLaunch::append_word(replacement->path, nonce);
                    staged.name = replacement->path.c_str();
                    staged.rooted = staged.literal = staged.literal_positions = true;
                    staged.base = report.base;
                    staged.items = report.items;
                    return staged.checkpoint(operands);
                }) ||
            !report.attached() || (!report.rooted && report.matches.empty()) || report.folder || report.items.empty() ||
            (!revision.empty() && revision != report.revision())) return false;
        report.created = true;
        revision = report.revision();
        base = report.base;
        encoded = !report.matches.empty();
        pending = std::any_of(report.items.begin(), report.items.end(), [](const auto &item) { return !Report::historical(item); });
        return true;
    }

    // --index is repeatable. Keep each argument within the ELF string limit
    // without splitting a document's positions across editor processes.
    static void append_indices(std::vector<std::string> &args, std::string_view indices) {
        while (!indices.empty()) {
            auto end = indices.size() > 4000 ? indices.rfind(',', 4000) : indices.size();
            args.push_back("--index=" + std::string(indices.substr(0, end)));
            if (end == indices.size()) break;
            indices.remove_prefix(end + 1);
        }
    }

    void dispatch(const std::string &indices) {
        if (indices.empty()) return;
        command = {DocumentLaunch::opener, "--retry-report=" + name, "--report-version=" + revision};
        append_indices(command, indices);
        if (!app.empty()) command.insert(command.end(), {"--app", app});
    }

    bool create(Report &report) {
        unsigned long nonce;
        if (files.sources.empty() || files.sources.size() > file_batch || getentropy(&nonce, sizeof(nonce))) return false;
        name = directory + '/';
        DocumentLaunch::append_word(name, time(nullptr));
        DocumentLaunch::append_word(name, nonce);
        report.name = name.c_str();
        report.rooted = report.literal = true;
        // Keep relative names below the deepest common directory. A missing
        // parent is allowed: the whole project may have been moved already.
        auto prefix = files.sources.front().path;
        prefix.resize(prefix.rfind('/') + 1);
        for (const auto &file : files.sources) {
            if (file.path.size() < 2 || file.path.front() != '/' || file.path.back() == '/' || file.path.size() >= PATH_MAX) return false;
            while (file.path.find(prefix) != 0 || file.path == prefix)
                prefix.resize(prefix.rfind('/', prefix.size() - 2) + 1);
        }
        report.base = prefix.size() == 1 ? prefix : prefix.substr(0, prefix.size() - 1);
        file_version_t root{};
        szpont_lversion(report.base.c_str(), &root);
        std::string indices;
        for (const auto &source : files.sources) {
            operands.push_back(source.path.substr(prefix.size()));
            auto &item = report.items.emplace_back();
            item.base = root;
            item.path = source.path;
            item.file = source.version;
            item.parent = source.parent;
            auto ready = std::find_if(files.ready.begin(), files.ready.end(), [&](const auto &r) { return r.file.path == source.path; });
            if (ready != files.ready.end()) {
                item.file = ready->file.version;
                item.parent = ready->file.parent;
                item.mime = ready->mime;
                if (!ready->selected) item.reason = Report::Skipped;
                else indices += (indices.empty() ? "" : ",") + std::to_string(operands.size());
            } else {
                item.reason = Report::Recognition;
                for (const auto &[path, issue] : files.skipped) if (path == source.path) {
                    using Issue = Files::Issue;
                    item.reason = issue == Issue::Changed ? Report::Changed : issue == Issue::Missing ? Report::Missing :
                                  issue == Issue::Denied ? Report::Denied : Report::Recognition;
                }
            }
        }
        if (!report.checkpoint(operands)) return false;
        revision = report.revision();
        dispatch(indices);
        return true;
    }

    using Apps = std::vector<std::pair<std::string, std::string>>;
    std::map<std::string, Apps> handlers;
    const Apps &applications(const std::string &mime, const Report &report) {
        auto [it, fresh] = handlers.try_emplace(mime);
        if (fresh && !mime.empty()) {
            for (const auto &entry : XdgRegistry::scan_applications(mime))
                if (LauncherPositionReview::accepts(entry, report.positioned, report.versioned))
                    it->second.emplace_back(entry.id, entry.name);
        }
        return it->second;
    }

    bool review(Report &report) {
        handlers.clear();
        if (action == Action::Load) {
            rows.clear();
            for (size_t i = 0; i < report.items.size(); ++i) {
                auto &row = rows.emplace_back();
                row.item = report.items[i];
                row.position.original = row.item.position;
                auto &item = row.item;
                if (item.path.empty()) item.path = encoded ? operands[i] : (base == "/" ? base : base + '/') + operands[i];
                auto mime = item.mime.empty() ? XdgRegistry::document_type(item.path.substr(item.path.rfind('/') + 1)) : item.mime;
                const auto &apps = applications(mime, report);
                if (!apps.empty()) row.suggestion = apps.front().second;
            }
            return report.attached();
        }
        bool apply = action == Action::Apply;
        if (rows.size() != report.items.size() || (apply && !preview) || (encoded && change != Change::Original)) return false;
        choices.clear();
        std::string indices;
        preview = true;
        bool first = true;
        LauncherPositionReview::Batch decoded;
        if (change != Change::Original && (target.empty() || target.front() != '/' || target.size() >= PATH_MAX)) return false;
        for (size_t i = 0; i < rows.size(); ++i) {
            auto &row = rows[i];
            if (!row.selected) continue;
            auto &item = report.items[i];
            if (report.historical(item) || item.uncertain || (change == Change::File && !first)) return false;
            auto path = change == Change::File ? target : row.item.path;
            auto slash = path.rfind('/');
            if (slash == path.npos) return false;
            auto dir = change == Change::Project ? target : path.substr(0, slash ? slash : 1);
            auto leaf = change == Change::Project ? operands[i] : path.substr(slash + 1);
            auto [it, fresh] = report.roots.try_emplace(dir);
            auto &root = it->second;
            XdgCli::Document doc("launcher");
            doc.approved = true;
            row.problem.clear();
            if (!apply) row.position.result = {};
            row.changed = false;
            if ((fresh && !root.prepare(dir.c_str(), true)) || !root.snapshot(leaf, doc.path, doc.directory, doc.version, &doc.operand)) {
                row.problem = shell_text("Missing, inaccessible or linked", "Brak, odmowa dostępu lub dowiązanie");
            } else {
                doc.parent = doc.path.substr(0, std::max<size_t>(1, doc.path.rfind('/')));
                auto expected = item.mime.empty() ? XdgRegistry::document_type(item.path.substr(item.path.rfind('/') + 1)) : item.mime;
                bool probed = decoded.probe(doc);
                // Apply below requires the exact snapshot checked by Preview.
                if (!apply && report.positioned && probed && !report.journal.aliases(doc.version))
                    decoded.add(doc, row.position);
                if (report.versioned && probed) LauncherPositionReview::infer_text(doc);
                if (encoded && probed && doc.mime.empty() && !item.mime.empty()) doc.mime = item.mime;
                if (report.journal.aliases(doc.version) || !probed || !report.compatible(item, doc, expected))
                    row.problem = shell_text("Incompatible type", "Niezgodny typ");
                if (!item.position.matches(doc.version))
                    row.problem = shell_text("Version changed · reopen the manifest", "Zmieniona wersja · otwórz manifest ponownie");
                // Delivery is per hit, not per inode, for position reports.
                if (!report.positioned) for (size_t n = 0; n < rows.size(); ++n) {
                    if ((rows[n].item.reason == Report::Delivered && DocumentLaunch::same_object(rows[n].item.file, doc.version)) ||
                        (n < i && rows[n].selected && DocumentLaunch::same_object(rows[n].candidate.version, doc.version)))
                        row.problem = shell_text("Already opened or duplicate", "Już otwarto lub duplikat");
                }
                row.changed = Report::conflict(item, change == Change::Project ? root.version() : item.base,
                                               doc.directory, doc.version) || item.path != doc.path;
                if (row.changed && change == Change::Original && row.problem.empty())
                    row.problem = shell_text("Confirm via File or Project", "Potwierdź przez Plik lub Projekt");
            }
            if (apply && (!DocumentLaunch::same_object(row.candidate.version, doc.version) ||
                row.candidate.version.changes != doc.version.changes || row.candidate.path != doc.path ||
                !DocumentLaunch::same_object(row.candidate.parent, doc.directory) || row.mime != doc.mime ||
                !DocumentLaunch::same_object(row.candidate_root, root.version()))) return false;
            row.candidate_root = root.version();
            row.candidate = {doc.path, doc.version, doc.directory};
            row.mime = doc.mime;
            const auto &apps = applications(doc.mime, report);
            row.suggestion = apps.empty() ? "" : apps.front().second;
            if (apps.empty() && row.problem.empty()) row.problem = shell_text("No compatible app", "Brak zgodnej aplikacji");
            if (first) choices = apps;
            else choices.erase(std::remove_if(choices.begin(), choices.end(), [&](const auto &a) {
                return std::none_of(apps.begin(), apps.end(), [&](const auto &b) { return a.first == b.first; });
            }), choices.end());
            if (!row.problem.empty()) preview = false;
            if (apply && (!preview || (!app.empty() && std::none_of(apps.begin(), apps.end(),
                [&](const auto &a) { return a.first == app; })))) return false;
            if (apply && change == Change::Project) {
                report.relocate = target.c_str();
                report.accept = true;
                report.indices.insert(i + 1);
                if (!report.capture_mapped(i, root, doc, true, 0)) return false;
                item.mime = doc.mime;
            } else if (apply && change == Change::File) {
                Report::Writer frame;
                Report::write_repair(frame, i + 1, doc);
                if (!root.matches(leaf, doc.path, doc.directory, doc.version) || !report.attached() ||
                    !report.journal.append(frame) || szpont_lversion(report.name, &report.report_file) ||
                    !report.journal.aliases(report.report_file)) return false;
            }
            indices += (first ? "" : ",") + std::to_string(i + 1);
            first = false;
        }
        if (first || !report.attached()) return false;
        if (!apply) {
            decoded.check();
            OpenPositionBatch budget;
            size_t bytes = DocumentLaunch::position_header.size();
            if (report.versioned) for (size_t i = 0; i < rows.size(); ++i) {
                const auto &p = rows[i].position.original;
                bytes += operands[i].size() + p.line_field.size() + p.column_field.size() + p.metadata.size() + 4;
            }
            for (auto &row : rows) if (row.selected) {
                auto &result = row.position.result;
                if (result.reason != Report::Unsent) {
                    row.problem = result.problem;
                    preview = false;
                } else if (report.positioned && row.problem.empty()) {
                    const auto &pos = row.position;
                    decoded.include(row.candidate.version, pos);
                    if (pos.automatic()) bytes += pos.encoding().size();
                    if (bytes > max_bytes || !budget.add(row.candidate.path, row.candidate.version, pos.requested_line(),
                            pos.requested_column(), pos.encoding(), nullptr, report.versioned)) {
                        row.problem = shell_text("Select fewer positions", "Zaznacz mniej pozycji");
                        preview = false;
                    }
                }
            }
            for (auto &row : rows) if (row.selected && row.problem.empty() && decoded.conflicting(row.candidate.version)) {
                row.problem = shell_text("Select one encoding", "Wybierz jedno kodowanie");
                preview = false;
            }
            // The default MIME handler need not support a pinned position.
            // Pass the reviewed editor explicitly, just as during import.
            if (preview && report.versioned && !choices.empty()) {
                auto editor = std::find_if(choices.begin(), choices.end(), [](const auto &a) { return a.first == "szpontedit"; });
                app = editor == choices.end() ? choices.front().first : editor->first;
            }
            return report.attached();
        }
        if (apply) {
            if (!report.checkpoint(operands)) return false;
            revision = report.revision();
            dispatch(indices);
        }
        return true;
    }

    bool run() {
        if (!account(action == Action::Create || action == Action::Load)) return false;
        Report report;
        if (action == Action::Create) return create(report);
        if (!scan()) return false;
        if (name.empty() && !names.empty()) {
            // Restart and F12 prefer the newest unresolved report, even
            // when more recent collections were completely successful.
            for (const auto &candidate : names) {
                name = candidate;
                Report saved;
                if (load(saved) && pending) return review(saved);
                revision.clear();
            }
            name = names.front();
        }
        if (name.empty()) return action == Action::Load;
        Replacement replacement;
        if (std::find(names.begin(), names.end(), name) == names.end() ||
            !load(report, action == Action::Apply && preview ? &replacement : nullptr)) return false;
        auto &staged = replacement.staged;
        if (staged.created) {
            staged.items = std::move(report.items);
            if (szpont_lversion(staged.name, &staged.report_file) || !staged.journal.current() ||
                !review(staged) || !replacement.publish(report, directory)) {
                command.clear();
                return false;
            }
            return true;
        }
        if (action == Action::Forget) return report.journal.discard();
        return review(report);
    }
};

class CollectionWindow final : public SzpontUI::Window {
    using Model = LauncherCollectionRecovery;
    using Action = Model::Action;
    using Change = Model::Change;
    using Button = SzpontUI::Button;
    std::shared_ptr<SzpontUI::ListBox> list_ = std::make_shared<SzpontUI::ListBox>();
    std::shared_ptr<SzpontUI::TextBox> path_ = std::make_shared<SzpontUI::TextBox>();
    std::shared_ptr<Button> previous_, next_, refresh_, filter_, forget_, close_, mode_, mark_, app_, preview_, retry_;
    std::vector<size_t> visible_;
    Model model_;
    bool busy_{}, forgetting_{}, failures_only_{};
    std::string status_;
    void render(bool preserve = true);
    void invalidate();
    void navigate(int step);
    void toggle(int index);
    void submit(Action action);
    void on_resize(SzpontUI::ResizeEvent &event) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;
    void on_paint(SzpontUI::Painter &p) override;
public:
    CollectionWindow();
    void present(SzpontUI::Rect area);
    void busy();
    void receive(Model model, bool failed = false);
    std::function<void(Model)> on_submit;
    std::function<void()> on_dismiss;
};

} // namespace SzpontDesktop
