#pragma once

// The preview freezes both membership and overwrite authority. A later check
// may veto the write, but must never silently shorten the approved list.
struct PickerExportPlan {
    enum Request { Preview, Publish, Review, Sync, Discard } request{Preview};
    enum Phase : uint64_t { Planned, Prepared, Installed } phase{Planned};
    file_version_t ticket{}, staged{};
    std::string temporary;
    bool conflict{};
    std::string target, base;
    file_version_t catalogue{}, parent{}, destination{}, root{};
    std::vector<std::string> records;
    PickerCollectionImport source{};
    PickerCapacity capacity;
    size_t report_bytes{};
    size_t count{};
    bool skip{}, writing{}, published{}, portable{};

    bool versioned_output() const { return source.versioned && !portable; }

    // A merged collection has no single manifest. Its approved documents
    // supply the revision for every point, including upgraded legacy hits.
    void collect_hits(const PickerCollections::Documents &docs) {
        source.report = source.from_collection = true;
        for (const auto &doc : docs)
            for (const auto &point : doc.positions) source.versioned |= point.versioned;
        for (size_t i = 0; i < docs.size(); ++i) {
            const auto &v = docs[i].approved.file.object;
            for (const auto &point : docs[i].positions) {
                auto &hit = source.export_hits.emplace_back();
                hit.document = i;
                hit.line = std::to_string(point.line);
                hit.column = std::to_string(point.column);
                hit.encoding = point.encoding;
                if (source.versioned) {
                    hit.expected = v;
                    if (!point.automatic) hit.declared = point.encoding;
                    hit.metadata = hit.declared + ":";
                    for (auto word : {v.filesystem, v.inode, v.generation, v.changes})
                        SzpontDesktop::DocumentLaunch::append_word(hit.metadata, word);
                }
            }
        }
    }

    static int sync(int fd) {
        while (fsync(fd)) if (errno != EINTR) return errno;
        return 0;
    }

    struct Stage {
        int dir{-1}, fd{-1};
        std::string name;
        file_version_t token{};
        ~Stage() {
            if (fd >= 0) {
                file_version_t held{};
                if (!name.empty() && !fversion(fd, &held))
                    szpont_publish_file(name.c_str(), nullptr, 0, &held, nullptr);
                ::close(fd);
            }
            if (dir >= 0) ::close(dir);
        }

        int prepare(PickerExportPlan &plan) {
            auto folder = parent_dir(plan.target);
            dir = open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (dir < 0) return errno;
            file_version_t held{};
            if (fversion(dir, &held)) return errno;
            if (!picker_revision(held, plan.parent)) return EAGAIN;
            // Writing the journal may have consumed the last free inode.
            if (int error = plan.capacity.probe(folder)) return error;
            // Never stage under the requested name, even for a hidden target.
            name = join_path(folder, plan.target[plan.target.rfind('/') + 1] == '.' ? "_fpXXXXXX" : ".fpXXXXXX");
            if (name.size() >= 256) return ENAMETOOLONG;
            fd = mkstemp(name.data());
            if (fd < 0) return errno;
            // Pin our own directory mutation before writing the prepared journal.
            if (fversion(dir, &plan.parent)) return errno;
            if (PickerIdentity::same(plan.root, plan.parent)) plan.root = plan.parent;
            if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return errno;
            std::string bytes;
            if (plan.source.report) {
                bytes.reserve(plan.report_bytes);
                if (plan.versioned_output()) bytes.append(PickerCollectionImport::header);
                for (const auto &hit : plan.source.export_hits) {
                    bytes.append(plan.records[hit.document]).push_back('\0');
                    bytes.append(hit.line).push_back('\0');
                    bytes.append(hit.column).push_back('\0');
                    if (plan.versioned_output()) bytes.append(hit.metadata).push_back('\0');
                }
                if (bytes.size() != plan.report_bytes) return EINVAL;
            } else for (const auto &path : plan.records) if (!path.empty()) bytes.append(path).push_back('\0');
            if (bytes.empty()) return EINVAL;
            for (size_t at = 0; at < bytes.size();) {
                auto n = write(fd, bytes.data() + at, bytes.size() - at);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return n ? errno : EIO;
                at += n;
            }
            if (int error = sync(fd)) return error;
            if (fversion(fd, &token)) return errno;
            return 0;
        }
    };

    int inspect(const PickerViewProfile &profile, const PickerCollections::Documents &docs) {
        if (!CollectionRelocation::safe(target) || target == "/") return EINVAL;
        auto folder = parent_dir(target);
        if (int error = CollectionRelocation::directories(folder)) return error;
        file_version_t named{};
        if (szpont_lversion(folder.c_str(), &named)) return errno;
        if (writing && !(source.report ? picker_revision(named, parent) : PickerIdentity::same(named, parent))) return EAGAIN;
        parent = named;
        if (access(folder.c_str(), W_OK | X_OK)) return errno;
        if (folder == profile.directory || PickerIdentity::same(parent, profile.pinned)) return EPERM;
        if (catalogue.filesystem) {
            PickerJournal sets(profile, "file-picker-sets-" + std::to_string(profile.account));
            if (!profile.attached() || !PickerJournal::matches(sets.path, catalogue) ||
                !PickerJournal::matches(sets.marker, {})) return EAGAIN;
        }
        PickerIdentity existing;
        int error = existing.read(target, -1, false);
        if (error && error != ENOENT) return error;
        if (!error) {
            if (!S_ISREG(existing.type) || existing.multiple || !existing.object.filesystem) return EINVAL;
            if (access(target.c_str(), W_OK)) return errno;
        }
        if (writing && !picker_revision(destination, existing.object)) return EAGAIN;
        destination = existing.object;
        if (source.report && (!PickerCollectionImport::positions(target) || (!source.from_collection &&
            (target == source.source || PickerIdentity::same(destination, source.version))))) return EINVAL;
        for (const auto &doc : docs)
            if (target == doc.path || PickerIdentity::same(destination, doc.approved.file.object)) return EINVAL;
        if (!base.empty()) {
            if (!CollectionRelocation::safe(base)) return EINVAL;
            if (int rc = CollectionRelocation::directories(base)) return rc;
            if (access(base.c_str(), R_OK | X_OK) || szpont_lversion(base.c_str(), &named)) return errno;
            if (writing && !(source.report ? picker_revision(named, root) : PickerIdentity::same(named, root))) return EAGAIN;
            root = named;
        }
        return 0;
    }

    int measure_report() {
        report_bytes = versioned_output() ? PickerCollectionImport::header.size() : 0;
        if (source.export_hits.empty() || (portable && !source.versioned)) return EINVAL;
        if (source.export_hits.size() > PickerCollectionImport::max_hits) return EFBIG;
        for (const auto &hit : source.export_hits) {
            if (source.versioned != !hit.metadata.empty() || hit.document >= records.size() || records[hit.document].empty() ||
                !PickerCollectionImport::coordinate(hit.line) || !PickerCollectionImport::coordinate(hit.column)) return EINVAL;
            report_bytes += records[hit.document].size() + hit.line.size() + hit.column.size() + 3;
            if (versioned_output()) report_bytes += hit.metadata.size() + 1;
            if (report_bytes > PickerCollectionImport::max_report_bytes) return EFBIG;
        }
        return 0;
    }

    // A recovered journal contains the wire declaration, not the decoder's
    // result. Rebuild it from the pinned bytes, grouping hard links once.
    int verify_hits(const PickerCollections::Documents &docs) {
        using Import = PickerCollectionImport;
        if (int error = measure_report()) return error;
        Import::Index index;
        std::vector<Import::Record> rows;
        auto hits = source.export_hits;
        std::set<size_t> explicit_rows;
        bool decode = false;
        for (auto &hit : hits) {
            const auto &doc = docs[hit.document];
            if (source.versioned && (!hit.parse_metadata() || !picker_revision(hit.expected, doc.approved.file.object))) return EAGAIN;
            auto [it, fresh] = index.emplace(Import::identity(doc.approved.file), rows.size());
            hit.document = it->second;
            if (fresh) rows.push_back({doc.path, doc.path, doc.approved});
            else if (!rows[hit.document].approved.file.same_revision(doc.approved.file)) return EAGAIN;
            if (!hit.declared.empty()) explicit_rows.insert(hit.document);
            decode |= hit.state != Import::Hit::Current;
            hit.state = Import::Hit::Unchecked;
        }
        if (decode) source.verify_positions(rows, hits);
        std::vector<std::string> codecs(rows.size());
        for (size_t i = 0; i < hits.size(); ++i) {
            auto &original = source.export_hits[i];
            const auto &hit = hits[i];
            if (decode && (hit.state != Import::Hit::Current ||
                (!original.encoding.empty() && original.encoding != hit.encoding))) return EAGAIN;
            auto &codec = codecs[hit.document];
            if (hit.encoding.empty() || (!codec.empty() && codec != hit.encoding)) return EILSEQ;
            codec = hit.encoding;
            original.encoding = codec;
            original.state = Import::Hit::Current;
            if (decode) original.context = hit.context;
            // SzpontEdit compares literal declarations per revision. Leave
            // all-auto reports automatic; unify only mixed declarations.
            if (hit.declared.empty() && explicit_rows.count(hit.document)) {
                if (phase != Planned) return EAGAIN;
                original.metadata.insert(0, codec);
                original.declared = codec;
            }
        }
        return measure_report();
    }

    template<class Verify>
    int validate(const PickerViewProfile &profile, const PickerCollections::Documents &docs,
            const std::vector<CollectionIssue> &issues, Verify verify) {
        if (writing) {
            if (!count || records.size() != docs.size() || (!skip && count != docs.size())) return EINVAL;
        } else records.resize(docs.size());
        if (int error = verify()) return error;
        if (int error = inspect(profile, docs)) return error;
        // Creating the staged sibling can itself advance the parent revision.
        if (source.report && (skip || (!source.from_collection && !source.current(phase != Planned &&
            PickerIdentity::same(parent, source.source_parent.object))))) return EAGAIN;
        for (size_t i = 0; i < docs.size(); ++i) {
            if (writing && records[i].empty()) continue;
            if (issues[i].reason) {
                if (writing || source.report) return EAGAIN;
                continue;
            }
            const auto &path = docs[i].path;
            if (path.empty() || path.front() != '/' || path.find('\0') != path.npos) return EINVAL;
            if (source.report && !CollectionRelocation::safe(path)) return EXDEV;
            if (!base.empty() || source.report) {
                // Check components without the profile codec's text restrictions:
                // tabs and line breaks are literal bytes in a files0 record.
                if ((!base.empty() && !CollectionRelocation::below(path, base)) || path.find("//") != path.npos ||
                    path.find("/../") != path.npos || path.find("/./") != path.npos ||
                    docs[i].approved.file.link.inode || CollectionRelocation::directories(parent_dir(path)))
                    return EXDEV;
            }
            if (!writing) {
                records[i] = base.empty() ? path : path.substr(base.size() + (base != "/"));
                ++count;
            }
        }
        if (source.report) {
            if (int error = verify_hits(docs)) return error;
        }
        // Recovery reuses an already allocated sibling once prepared.
        if (phase == Planned && count) {
            uint64_t bytes = source.report ? report_bytes : 0;
            if (!source.report) for (const auto &record : records)
                if (!record.empty()) bytes += record.size() + 1;
            capacity.requirements = {bytes};
            return capacity.probe(parent_dir(target));
        }
        return 0;
    }
};

#include "PickerExportRecovery.hpp"

struct PickerCollectionExport : Widget {
    PickerCollections::Documents documents;
    PickerCollectionImport source{};
    file_version_t catalogue{};
    std::optional<PickerExportPlan> preview;
    std::optional<PickerExportPlan> recovery;
    bool confirming{}, needs_review{};
    std::string title, message;
    bool waiting{};
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<TextBox> target{std::make_shared<TextBox>()}, base{std::make_shared<TextBox>()};
    std::shared_ptr<Switch> skip{std::make_shared<Switch>(picker_text("Skip unavailable"))};
    std::shared_ptr<Switch> portable{std::make_shared<Switch>(picker_text("Omit metadata"))};
    std::shared_ptr<Switch> hits_only{std::make_shared<Switch>(picker_text("Export hits only (.positions0)"))};
    std::shared_ptr<Button> discard{std::make_shared<Button>(picker_text("Discard"))};
    std::shared_ptr<Button> cancel{std::make_shared<Button>(picker_text("Back"))}, check{std::make_shared<Button>(picker_text("Preview"))},
                            save{std::make_shared<Button>(picker_text("Export"))};

    PickerCollectionExport() : Widget("PickerCollectionExport") {
        add_child(list);
        add_child(target);
        add_child(base);
        add_child(skip);
        add_child(portable);
        add_child(hits_only);
        portable->on_toggled.connect([this](bool) { reset(); });
        hits_only->on_toggled.connect([this](bool report) {
            source.report = report;
            skip->set_checked(false);
            portable->set_checked(false);
            auto folder = parent_dir(target->text());
            target->set_text(join_path(folder, report ? "selected.positions0" : "documents.files0"));
            reset();
            set_waiting(false);
        });
        add_child(discard);
        discard->set_visible(false);
        for (auto &button : {cancel, check, save}) add_child(button);
        target->set_placeholder(picker_text("Absolute list filename"));
        base->set_placeholder(picker_text("Leave blank for absolute paths, or enter a common folder"));
        target->on_text_changed.connect([this](const std::string &) { reset(); });
        base->on_text_changed.connect([this](const std::string &) { reset(); });
        skip->on_toggled.connect([this](bool) { reset(); });
        set_visible(false);
    }

    void reset() {
        confirming = false;
        discard->set_text(picker_text("Discard"));
        preview.reset();
        list->set_entries({}, true);
        save->set_enabled(false);
        save->set_text(picker_text("Export"));
        message = portable->is_checked() ? picker_text("Portable export removes encoding and revision checks. Preview again.") :
                  picker_text("Preview to check document versions and the destination.");
        update();
    }

    void set_waiting(bool value) {
        waiting = value;
        for (auto &button : {cancel, check}) button->set_enabled(!value);
        target->set_enabled(!value && !needs_review);
        base->set_enabled(!value && !recovery && !needs_review);
        skip->set_enabled(!value && !recovery && !needs_review && !source.report);
        skip->set_visible(!recovery && !source.report);
        portable->set_visible(!recovery && !needs_review && source.report && source.versioned);
        portable->set_enabled(!value);
        hits_only->set_visible(!recovery && !needs_review && source.from_collection);
        hits_only->set_enabled(!value);
        discard->set_visible(bool(recovery));
        discard->set_enabled(!value);
        check->set_text(needs_review ? picker_text("Review again") : picker_text("Preview"));
        save->set_enabled(false);
        update();
    }

    static std::string display(const std::string &path) {
        std::string result;
        for (char c : path) {
            if (c == '\n') result += "\\n";
            else if (c == '\t') result += "\\t";
            else if (c == '\r') result += "\\r";
            else if (c == '\\') result += "\\\\";
            else result += c;
        }
        return result;
    }

    void receive(PickerExportPlan plan, int error, const std::vector<CollectionIssue> &issues, bool pending) {
        using Plan = PickerExportPlan;
        auto show_hits = [&] {
            std::vector<ListEntry> rows;
            for (const auto &hit : plan.source.export_hits) {
                rows.push_back({std::to_string(rows.size() + 1) + ". " + display(plan.records[hit.document]),
                                hit.line + ":" + hit.column + "  " + hit.description() + "  " + hit.context, ":file"});
            }
            list->set_entries(std::move(rows), true);
        };
        confirming = false;
        discard->set_text(picker_text("Discard"));
        preview.reset();
        needs_review = pending && error;
        if (!pending || error) recovery.reset();
        if (!error && plan.request == Plan::Review) {
            source = plan.source;
            title = source.report ? picker_text("Recover positions0 export") : picker_text("Recover files0 export");
            if (source.versioned) title += plan.portable ? picker_text(" · Without metadata") : " · SZPOS1";
            target->set_text(plan.target);
            base->set_text(plan.base);
            skip->set_checked(plan.skip);
            recovery = plan;
            needs_review = (plan.conflict && plan.phase != Plan::Planned) || plan.phase == Plan::Installed;
            if (source.report) show_hits();
            else {
                std::vector<ListEntry> rows;
                for (const auto &record : plan.records) if (!record.empty()) rows.push_back({display(record), {}, ":file"});
                list->set_entries(std::move(rows), true);
            }
            message = plan.conflict && plan.phase == Plan::Planned ? picker_text("Export conflict. Choose a different folder or discard the journal.") :
                plan.conflict ? picker_text("Export conflict. Check the folder and files or discard the journal.") :
                plan.phase == Plan::Installed ? picker_text("Published. Retry directory sync without rewriting the list.") :
                picker_text("Not published. Preview the approved paths here or choose another destination.");
            save->set_text(plan.phase == Plan::Installed ? picker_text("Sync only") : picker_text("Export"));
        } else if (!error && plan.request == Plan::Discard) {
            message = picker_text("Export journal discarded. The destination was left untouched.");
            list->set_entries({});
        } else if (plan.published) {
            message = error ? picker_text("Published, but directory sync or verification failed. Check the destination.") :
                plan.source.report ? picker_text("Positions exported. Selection kept.") :
                picker_text("Exported ") + std::to_string(plan.count) + picker_text(" paths. Use --files0-from with this list.");
        } else if (error) {
            list->set_entries({});
            message = error == EAGAIN || error == EEXIST ? picker_text("Source or destination changed. Preview again or reload sets.") :
                      error == ENOSPC ? plan.capacity.space_error() :
                      error == EILSEQ ? picker_text("Select one encoding per document.") :
                      error == EXDEV ? picker_text("Choose a common folder without links or use absolute paths.") :
                      error == EFBIG && source.report ? picker_text("Empty or oversized positions0 report (512 KiB maximum).") :
                      error == EINVAL && source.report && !PickerCollectionImport::positions(plan.target) ?
                          picker_text("Choose a new absolute .positions0 filename.") :
                      error == EINVAL ? picker_text("Choose a different absolute output file and check the base folder.") :
                      std::string(picker_text("Cannot export: ")) + picker_error(error);
        } else if (plan.source.report) {
            show_hits();
            message = picker_text("Hits: ") + std::to_string(plan.source.export_hits.size()) + " · " +
                      std::to_string(plan.report_bytes) + " B";
            if (plan.source.versioned) message += plan.portable ? picker_text(" · Without metadata") : " · SZPOS1";
            if (plan.destination.filesystem) message += picker_text(" · Replace existing file?");
            save->set_text(plan.destination.filesystem ? picker_text("Replace") : picker_text("Export"));
            preview = std::move(plan);
        } else {
            std::vector<ListEntry> rows;
            size_t position = 0;
            for (size_t i = 0; i < documents.size(); ++i) {
                if (issues[i].reason) rows.push_back({display(documents[i].path), issues[i].reason, ":warning"});
                else rows.push_back({std::to_string(++position) + ". " + display(plan.records[i]), {}, ":file"});
            }
            list->set_entries(std::move(rows), true);
            bool ready = plan.count && (plan.skip || plan.count == documents.size());
            message = std::to_string(plan.count) + picker_text(" ready · ") + std::to_string(documents.size() - plan.count) +
                      (plan.skip ? picker_text(" skipped") : picker_text(" unavailable"));
            if (ready && plan.destination.filesystem) message += picker_text(" · Replace existing file?");
            save->set_text(plan.destination.filesystem ? picker_text("Replace") : picker_text("Export"));
            if (ready) preview = std::move(plan);
        }
        set_waiting(false);
        save->set_enabled(bool(preview) || (recovery && !recovery->conflict && recovery->phase == Plan::Installed));
        if (!pending && (plan.published || plan.request == Plan::Discard || plan.request == Plan::Review || plan.ticket.filesystem)) {
            check->set_enabled(false);
            target->set_enabled(false);
            base->set_enabled(false);
            skip->set_enabled(false);
            portable->set_enabled(false);
            hits_only->set_enabled(false);
        }
        update();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(12), h = ThemeManager::instance().control_height(), y = height() - gap - h;
        int w = (width() - gap * 5) / 5, x = width() - gap;
        for (auto &button : {save, check, cancel}) {
            button->set_bounds({x - w, y, w, h});
            x -= w + gap;
        }
        skip->set_bounds({gap, y, x - gap, h});
        portable->set_bounds(skip->bounds());
        discard->set_bounds(skip->bounds());
        int label = ui_px(92);
        target->set_bounds({label, ui_px(46), width() - label - gap, h});
        base->set_bounds({label, target->bounds().bottom() + gap, target->width(), h});
        int top = base->bounds().bottom() + ui_px(36);
        hits_only->set_bounds({gap, base->bounds().bottom(), width() - gap * 2, ui_px(36)});
        list->set_bounds({gap, top, width() - gap * 2, y - top - ui_px(48)});
    }

    void on_paint(Painter &p) override {
        const auto &theme = current_theme();
        int x = ui_px(12), w = width() - 2 * x;
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        p.draw_text({x, 0, w, ui_px(46)}, title, theme.title_font(), theme.text_primary());
        p.draw_text({x, target->bounds().y, ui_px(80), target->height()}, picker_text("List file"), theme.default_font(), theme.text_primary());
        p.draw_text({x, base->bounds().y, ui_px(80), base->height()}, picker_text("Relative to"), theme.default_font(), theme.text_primary());
        if (!hits_only->is_visible()) draw_message(p, {x, base->bounds().bottom(), w, ui_px(36)},
                    source.report ? picker_text("After moving the project: szpontedit --base-directory=DIR --positions0-from=FILE") :
                        picker_text("Relative paths: run grep from this folder; pass it to xdg-open as --base-directory."),
                    theme.caption_font(), theme.text_secondary(), 2);
        draw_message(p, {x, list->bounds().bottom(), w, ui_px(48)}, message, theme.default_font(), theme.text_primary(), 2);
    }
};
