#pragma once

// Saved commands are display-only. Always rebuild launchers from the registry.
struct Dispatch {
    // A project plan stores only flattened documents. Source prefixes are
    // presentation metadata; resuming must never enumerate a folder again.
    static constexpr size_t project_plan = 0x46494c455330UL;
    using Writer = OpenDispatchJournal::Writer;
    using Reader = OpenDispatchJournal::Reader;
    enum Result : unsigned long { Pending, Unknown, Confirmed, Failed };
    // Bound the expanded snapshot size even for thousands of repeated hits.
    static constexpr size_t command_limit = 4096;
    struct Choice {
        std::string id, command;
        unsigned long fingerprint{};
        bool pinned{};
    };
    struct Item {
        Choice choice;
        const Handler *launcher{};
        bool renew{};
        std::string difference;
        size_t group{}, attempt{};
        size_t source_number{};
        std::string origin;
        Position position;
        Result result{Pending};
        int error{};
        bool unresolved{};
        bool workspace{};
        std::string destination, record;
        file_version_t root{}, parent{}, file{};
    };
    struct Group {
        Handler handler;
        unsigned long fingerprint{};
        size_t members{};
    };
    OpenDispatchJournal journal;
    std::map<std::string, OpenCollectionRoot> roots;
    std::vector<Group> groups;
    std::vector<Item> items;
    std::map<std::pair<std::string, bool>, Handler> launchers;
    std::string base, canonical, manifest;
    file_version_t identity{};
    size_t sequence{};
    bool directory_selection{};
    bool document_plan{};
    bool atomic_windows{};
    bool awaiting_receipt{};
    std::vector<size_t> intent;

    static std::string absolute(const std::string &name) {
        if (name.empty() || name.front() == '/') return name;
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) return {};
        return std::string(cwd) + (cwd[1] ? "/" : "") + name;
    }

    static bool pin(Writer &out, std::string path, const std::string &cwd, bool executable) {
        auto locate = [&](std::string candidate) {
            if (!cwd.empty() && candidate.front() != '/') candidate = cwd + '/' + candidate;
            char target[PATH_MAX];
            file_version_t token{};
            if ((executable && access(candidate.c_str(), X_OK)) || !realpath(candidate.c_str(), target) ||
                szpont_lversion(target, &token)) return false;
            out.text(target);
            out.version(token);
            return true;
        };
        if (path.empty()) return false;
        if (path.find('/') != path.npos) return locate(path);
        const char *env = getenv("PATH");
        std::string search = env && *env ? env : _PATH_DEFPATH;
        if (search.size() >= 512) return false;
        for (size_t start = 0; start < search.size();) {
            auto stop = search.find(':', start);
            auto dir = search.substr(start, stop - start);
            if (!dir.empty() && locate(dir + '/' + path)) return true;
            if (stop == search.npos) break;
            start = stop + 1;
        }
        return false;
    }

    static bool signature(const XdgApp &app, const std::string &terminal, unsigned long &value) {
        Writer key;
        for (auto field : {&app.id, &app.desktop_file, &app.application_dir, &app.exec, &app.name,
                           &app.icon, &app.path, &app.try_exec, &app.startup_class}) key.text(*field);
        key.word(app.terminal);
        // The first Exec token may contain quoting, escapes and literal %%.
        std::string program;
        bool quoted = false;
        for (size_t i = 0; i < app.exec.size(); ++i) {
            char c = app.exec[i];
            if (c == '"') quoted = !quoted;
            else if (c == '\\' && i + 1 < app.exec.size()) program += app.exec[++i];
            else if (!quoted && isspace(static_cast<unsigned char>(c))) {
                if (!program.empty()) break;
            } else program += c;
        }
        for (size_t i = 0; (i = program.find("%%", i)) != program.npos; ++i) program.erase(i, 1);
        if (!pin(key, app.desktop_file, {}, false) || !pin(key, program, app.path, true) ||
            (app.terminal && !pin(key, terminal, app.path, true))) return false;
        value = DocumentLaunch::checksum(14695981039346656037UL, key.data);
        return true;
    }

    bool matches(const Batch &batch, const std::string &terminal) const {
        if (items.empty()) return true;
        unsigned long key;
        if (!signature(batch.handler->app, terminal, key)) return false;
        for (const auto &doc : batch.documents)
            if (items[doc.input_index].choice.fingerprint != key) return false;
        return true;
    }

    bool create(const Options &options, const std::vector<Batch> &batches, const std::string &terminal) {
        Writer plan;
        items.resize(options.operands.size());
        if (!options.folder || options.folder_project) {
            plan.word(options.folder_project ? OpenDispatchJournal::reveal_files : OpenDispatchJournal::associations);
            // Streams have no stable name. Their literal records are already
            // stored in the plan; never read a new stdin during resume.
            const bool named = options.manifest_version && strcmp(options.files0_from, "-");
            plan.word(named);
            if (named) {
                manifest = absolute(options.files0_from);
                if (manifest.empty() || manifest.size() >= PATH_MAX) return false;
                plan.text(manifest);
                plan.version(*options.manifest_version);
            }
        }
        if (options.expansion) {
            plan.word(project_plan);
        } else if (options.reveal_positions()) {
            // Unselected hits keep their original number but have no group,
            // so they can never acquire an intent or be resumed.
            if (options.positions.size() != items.size()) return false;
            for (size_t i = 0; i < items.size(); ++i) items[i].position = options.positions[i];
            plan.word(options.grep ? OpenDispatchJournal::reveal_matches_v2 :
                      options.failures.versioned ? OpenDispatchJournal::reveal_versioned : OpenDispatchJournal::reveal_positions_v2);
        } else if (options.positioned_list && !options.grep) {
            if (options.positions.size() != items.size()) return false;
            for (size_t i = 0; i < items.size(); ++i) items[i].position = options.positions[i];
            plan.word(options.failures.versioned ? OpenDispatchJournal::versioned_positions : OpenDispatchJournal::grouped_positions);
        } else if (options.positioned_list) {
            size_t next = 0;
            for (const auto &batch : batches) for (const auto &doc : batch.documents) {
                if (next >= items.size() || doc.input_index != next) return false;
                items[next++].position = doc.position;
            }
            if (next != items.size()) return false;
            plan.word(OpenDispatchJournal::encoded_positions);
        }
        plan.word(options.mode == Mode::Open);
        if (!options.positioned_list) {
            plan.word(options.folder);
            plan.word(options.position.line);
            plan.word(options.position.column);
        }
        plan.word(options.base_directory != nullptr);
        if (options.base_directory) {
            base = absolute(options.base_directory);
            if (base.empty() || base.size() >= PATH_MAX || (!options.folder_project && !options.root.current())) return false;
            // Save the approved object even if its name was replaced during
            // the prompt. Launch and resume must check against this snapshot.
            canonical = options.root.path();
            identity = options.root.version();
            plan.text(base); plan.text(canonical); plan.version(identity);
        }
        const bool snapshot = options.reveal_positions() && options.grep;
        if (snapshot) plan.text(options.grep->bytes);
        else plan.word(options.operands.size());
        for (size_t i = 0; !snapshot && i < options.operands.size(); ++i) {
            plan.text(options.operands[i]);
            if (options.expansion) {
                const auto source = options.expansion->documents[i].source;
                plan.word(source + 1);
                plan.word(options.expansion->sources[source].size());
            }
            if (options.positioned_list) {
                const auto &location = items[i].position;
                if (!Position::valid(location.line) || !Position::valid(location.column)) return false;
                if (!options.grep) {
                    location.write_fields(plan);
                    continue;
                }
                plan.word(location.line);
                plan.word(location.column);
                if (options.grep) plan.text(location.encoding);
            }
        }
        plan.word(batches.size());
        for (const auto &batch : batches) {
            const auto &app = batch.handler->app;
            auto &group = groups.emplace_back();
            if (!XdgRegistry::valid_id(app.id) || !signature(app, terminal, group.fingerprint)) return false;
            plan.text(app.id); plan.word(group.fingerprint);
            if (!options.folder) {
                if (app.exec.empty() || app.exec.size() > command_limit) return false;
                plan.text(app.exec);
            }
            plan.word(batch.documents.size());
            for (const auto &doc : batch.documents) {
                auto operand = absolute(doc.operand);
                if (operand.empty() || operand.size() >= PATH_MAX) return false;
                items[doc.input_index].group = groups.size();
                items[doc.input_index].choice.fingerprint = group.fingerprint;
                plan.word(doc.input_index); plan.text(operand); plan.text(doc.path);
                plan.text(options.szponter_selection() ? doc.source_mime : doc.mime);
                plan.version(doc.version); plan.version(doc.directory);
            }
        }
        return options.manifest_current() && journal.create(options.state, plan);
    }

    bool decode(Reader &in, Options &options, std::vector<Batch> &batches) {
        size_t defaults, folder = 0, rooted, count, total;
        auto &pos = options.position;
        if (!in.word(defaults)) return false;
        atomic_windows = options.folder_project = defaults == OpenDispatchJournal::reveal_files;
        const bool associations = defaults == OpenDispatchJournal::associations;
        if (atomic_windows || associations) {
            size_t named;
            if (!in.word(named) || named > 1) return false;
            if (named) {
                if (!in.text(manifest) || manifest.front() != '/' || !in.version(options.manifest_version.emplace())) return false;
                options.files0_from = manifest.c_str();
            }
            if (!in.word(defaults) || (atomic_windows && defaults != 1)) return false;
        }
        const bool project = defaults == project_plan;
        if (project && (!in.word(defaults) || defaults > 1)) return false;
        const bool snapshot = defaults == OpenDispatchJournal::reveal_matches_v2;
        const bool versioned = defaults == OpenDispatchJournal::versioned_positions || defaults == OpenDispatchJournal::reveal_versioned;
        const bool literal = defaults == OpenDispatchJournal::reveal_positions_v2 || defaults == OpenDispatchJournal::reveal_versioned;
        if (versioned && (literal == associations || atomic_windows || project)) return false;
        const bool reveal = literal || snapshot || defaults == OpenDispatchJournal::reveal_positions ||
                            defaults == OpenDispatchJournal::reveal_matches;
        directory_selection = reveal || atomic_windows;
        const bool encoded = defaults == OpenDispatchJournal::encoded_positions || defaults == OpenDispatchJournal::reveal_matches;
        const bool grouped = !reveal && (encoded || versioned || defaults == OpenDispatchJournal::grouped_positions);
        // New positions0 plans retain skipped indices and literal decimal fields.
        const bool sparse = associations && (versioned || defaults == OpenDispatchJournal::grouped_positions);
        const bool positioned = reveal || grouped || defaults == OpenDispatchJournal::positioned_plan;
        if (positioned) {
            if (!in.word(defaults)) return false;
            if (reveal && !defaults) return false;
            folder = reveal;
        } else if (!in.word(folder) || folder > 1 || !in.word(pos.line) || !in.word(pos.column) ||
                   pos.line > LONG_MAX || pos.column > LONG_MAX || !!pos.line != !!pos.column) return false;
        if ((project && (folder || pos.line)) || defaults > 1 || !in.word(rooted) || rooted > 1) return false;
        if ((atomic_windows && !folder) || (associations && folder)) return false;
        options.mode = defaults ? Mode::Open : Mode::App;
        options.folder = folder;
        document_plan = !folder;
        options.positioned_list = positioned;
        if (rooted && (!in.text(base) || base.front() != '/' || !in.text(canonical) || canonical.front() != '/' ||
                       !in.version(identity))) return false;
        if (!in.word(count)) return false;
        if (snapshot) {
            if (rooted || count > Options::max_bytes || count > in.data.size() ||
                !options.restore_matches(in.data.substr(0, count), options.failures)) return false;
            in.data.remove_prefix(count);
            count = options.positions.size();
        }
        if (count > Options::max_paths || (pos.line && (folder || count != 1))) return false;
        items.resize(count);
        size_t available = Options::max_bytes - (versioned ? DocumentLaunch::position_header.size() : 0);
        for (size_t i = 0; i < count; ++i) {
            auto &location = items[i].position;
            if (snapshot) {
                location = options.positions[i];
                continue;
            }
            auto &record = options.operands.emplace_back();
            if (!in.text(record, Options::max_bytes) || record.size() >= available) return false;
            available -= record.size() + 1;
            if (atomic_windows && record.size() >= PATH_MAX) return false;
            if (project) {
                auto &item = items[i];
                size_t length;
                if (!in.word(item.source_number) || !item.source_number || item.source_number > Options::max_paths ||
                    !in.word(length) || !length || length > record.size() || record.size() >= PATH_MAX ||
                    (length < record.size() && record[length] != '/')) return false;
                item.origin = record.substr(0, length);
            }
            if (literal || sparse) {
                if (record.size() >= PATH_MAX || !location.read_fields(in, available, versioned)) return false;
            } else if (positioned) {
                if (record.size() >= PATH_MAX || !in.word(location.line) || !Position::valid(location.line) ||
                    !in.word(location.column) || !Position::valid(location.column)) return false;
                if (encoded && (!in.text(location.encoding, 12) ||
                                !DocumentLaunch::position_encoding(location.encoding))) return false;
                // Bound the original list across groups, independently of the
                // expanded absolute paths checked per editor invocation below.
                const size_t coordinates = std::to_string(location.line).size() +
                                           std::to_string(location.column).size() + 2;
                if (coordinates > available) return false;
                available -= coordinates;
            } else location = pos;
        }
        if (!in.word(total) || total > count) return false;
        size_t next = 0;
        std::set<std::tuple<unsigned long, unsigned long, unsigned long>> parents;
        groups.resize(total);
        for (size_t i = 0; i < total; ++i) {
            auto &group = groups[i];
            auto &id = group.handler.app.id;
            std::string command;
            size_t n;
            if (!in.text(id) || !XdgRegistry::valid_id(id) || !in.word(group.fingerprint) ||
                (associations && !in.text(command, command_limit)) ||
                !in.word(n) || !n || n > count) return false;
            group.members = n;
            if (directory_selection) {
                if (id != "szponter") return false;
            } else if (positioned && n > 1 && (!grouped || id != "szpontedit")) return false;
            Batch batch{&group.handler, {}};
            OpenPositionBatch budget;
            for (size_t j = 0; j < n; ++j) {
                size_t index;
                if (!in.word(index) || index >= count || items[index].group) return false;
                if (directory_selection) {
                    if (j && index <= batch.documents.back().input_index) return false;
                } else if (sparse) {
                    if (index < next) return false;
                    next = index + 1;
                } else if (positioned && index != next++) return false;
                auto &doc = batch.documents.emplace_back(items[index].position);
                doc.input_index = index;
                if (project) {
                    doc.source_number = items[index].source_number;
                    doc.origin = &items[index].origin;
                    doc.check_access = true;
                }
                if (!in.text(doc.operand) || doc.operand.front() != '/' || !in.text(doc.path) || doc.path.front() != '/' ||
                    !in.text(doc.mime) || !doc.valid_position_type() || !in.version(doc.version) ||
                    !doc.position.matches(doc.version) || !in.version(doc.directory)) return false;
                if (grouped && !budget.add(doc.path, doc.version, doc.position.line, doc.position.column,
                                           doc.position.encoding)) return false;
                items[index].group = i + 1;
                items[index].choice = {id, command, group.fingerprint, !defaults};
                items[index].parent = doc.directory;
                items[index].file = doc.version;
                if (directory_selection) {
                    if (snapshot) {
                        if (doc.operand != options.operands[index]) return false;
                        doc.grep = options.grep.get();
                        doc.grep_index = index;
                    }
                    doc.project_entry = atomic_windows;
                    if (atomic_windows && doc.mime == "inode/directory") {
                        items[index].workspace = true;
                        doc.source_mime = doc.mime;
                    } else doc.reveal();
                    doc.check_access = true;
                } else doc.folder = folder;
                auto slash = doc.path.rfind('/');
                doc.parent = doc.path.substr(0, slash ? slash : 1);
                if (folder && (doc.mime != "inode/directory" ||
                    !DocumentLaunch::same_object(doc.target_version(), batch.documents.front().target_version()))) return false;
                if (directory_selection && !j) {
                    const auto &dir = doc.target_version();
                    if (index < next || !parents.emplace(dir.filesystem, dir.inode, dir.generation).second) return false;
                    next = index + 1;
                }
                if (rooted) doc.root = &options.root;
            }
            batches.push_back(std::move(batch));
        }
        return sparse || reveal || !positioned || next == count;
    }

    bool replay_correction(Reader &in);
    bool replay_renewal(Reader &in);
    int associations(Options &, Review &, std::vector<Batch> &, std::vector<std::string> &, const std::string &);
    int save_renewal(const Options &, const std::vector<Batch> &, const std::string &);
    int relocate(Options &options, std::vector<Batch> &saved, const std::string &terminal);
    int export_pending(Options &options, const std::vector<Batch> &saved, const file_version_t &source);

    bool replay(Reader &in) {
        size_t result, error, count, group = 0;
        if (!in.word(result)) return false;
        if (result == OpenDispatchJournal::correction) return !atomic_windows && replay_correction(in);
        if (result == OpenDispatchJournal::renewal) return document_plan && replay_renewal(in);
        if (result < Unknown || result > Failed || !in.word(error) || error > INT_MAX ||
            !in.word(count) || !count || count > items.size()) return false;
        if (result == Unknown) {
            ++sequence;
            intent.clear();
        } else if (!awaiting_receipt || count != intent.size()) return false;
        awaiting_receipt = result == Unknown;
        for (size_t i = 0; i < count; ++i) {
            size_t index;
            if (!in.word(index) || index >= items.size()) return false;
            auto &item = items[index];
            if (!item.group || item.result == Confirmed ||
                (result != Unknown && item.result != Unknown)) return false;
            // Corrections can split a saved group or bring two groups into
            // one directory. Check the effective parent at this frame, not
            // the final mapping after replaying later edits.
            if (atomic_windows) {
                if ((group && group != item.group) || count != groups[item.group - 1].members) return false;
            } else if (group && directory_selection) {
                if (!DocumentLaunch::same_object(items[intent.front()].parent, item.parent) ||
                    groups[group - 1].fingerprint != groups[item.group - 1].fingerprint) return false;
            } else if (group) {
                const auto &first = items[intent.front()].choice;
                if (group != item.group || first.fingerprint != item.choice.fingerprint ||
                    first.pinned != item.choice.pinned || first.id != item.choice.id) return false;
            }
            group = item.group;
            if (result == Unknown) {
                // A retry may omit stale or delivered records, but must keep
                // repeated positions in their original order within the tab.
                if (item.attempt == sequence || ((atomic_windows || item.position.line) && i && index <= intent.back())) return false;
                intent.push_back(index);
                // Failure of an explicit retry says nothing about delivery of
                // the original attempt. Never turn it into an automatic retry.
                item.unresolved = item.result == Unknown;
                item.attempt = sequence;
            } else if (item.attempt != sequence || intent[i] != index) return false;
            item.result = result == Failed && item.unresolved ? Unknown : static_cast<Result>(result);
            item.error = error;
        }
        return true;
    }

    bool record(const Batch &batch, size_t start, size_t count, Result result, int error = 0) {
        if (items.empty()) return true;
        Writer event;
        event.word(result); event.word(error); event.word(count);
        for (size_t i = start; i < start + count; ++i) event.word(batch.documents[i].input_index);
        if (journal.append(event)) return true;
        fputs("xdg-open: cannot synchronize state; stopped dispatch, inspect --review-state before retrying\n", stderr);
        return false;
    }

    using Candidates = std::map<std::string, std::vector<XdgApp>>;
    bool eligible(Group &group, size_t, const OpenDocument &doc, const Options &options,
                  const std::string &terminal, Candidates &candidates) {
        const auto &mime = doc.mime;
        auto [list, scan] = candidates.try_emplace(mime);
        auto &apps = list->second;
        if (scan) {
            XdgRegistry::Version version;
            if (resolve("xdg-open", mime, apps, false, version)) apps.clear();
        }
        auto &handler = group.handler;
        const auto &choice = items[doc.input_index].choice;
        auto app = select_app("xdg-open", mime, apps, choice.id);
        unsigned long key;
        if (!app || (!choice.pinned && !options.szponter_selection() && app != &apps.front()) ||
            !signature(*app, terminal, key) || key != choice.fingerprint ||
            (options.szponter_selection() && !Handler::reveals(*app)) ||
            (!doc.folder && doc.position.line && (app->position_format() == XdgApp::PositionFormat::Unsupported ||
                                   (!doc.position.encoding.empty() && app->position_format() != XdgApp::PositionFormat::SzpontEdit &&
                                    doc.position.encoding != "UTF-8")))) {
            fprintf(stderr, "xdg-open: application changed or unavailable: %s (%s)\n", choice.id.c_str(), mime.c_str());
            return false;
        }
        handler.app = *app;
        return true;
    }

    int review_pending(Review &review, std::vector<Batch> &saved) const {
        // Review across Exec size boundaries, but never let one approval cover
        // both ordinary retries and potentially duplicate deliveries.
        struct Selection {
            std::vector<std::string> types;
            std::map<std::string, Handler> handlers;
            std::vector<OpenDocument> documents;
        };
        std::map<std::pair<bool, std::string>, Selection> selections;
        std::vector<OpenDocument *> original(items.size());
        for (auto &batch : saved) for (auto &doc : batch.documents) {
            const auto &item = items[doc.input_index];
            const auto &app = (item.launcher ? item.launcher : batch.handler)->app;
            auto &selection = selections[{item.result == Unknown, app.id}];
            auto &handler = selection.handlers[doc.mime];
            if (!handler.count) {
                handler.app = app;
                selection.types.push_back(doc.mime);
            } else if (Handler::key(handler.app) != Handler::key(app)) return Conflict;
            ++handler.count;
            original[doc.input_index] = &doc;
            selection.documents.push_back(std::move(doc));
        }
        if (selections.empty()) return 0;
        if (review.tty < 0 && !review.connect()) return AssociationError;
        review.resuming = true;
        for (auto &[key, entries] : selections) {
            auto *selection = &entries;
            if (key.first && dprintf(review.tty,
                "Unknown deliveries: retrying these records may open duplicates.\n") < 0) return AssociationError;
            if (int error = review.confirm(selection->types, selection->handlers, selection->documents, false)) {
                if (error == Cancelled) fputs("xdg-open: cancelled\n", stderr);
                return error;
            }
            // Restore plan order, not prompt order. Even identical paths can
            // identify different positions in the same editor tab.
            for (auto &doc : selection->documents) {
                doc.selected = doc.selected || selection->handlers.at(doc.mime).selected;
                *original[doc.input_index] = std::move(doc);
            }
        }
        return 0;
    }

    int restore(Options &options, std::vector<Batch> &batches, Review &review, const std::string &terminal) {
        auto name = options.resume ? options.resume : options.discard ? options.discard : options.review_state;
        std::vector<Batch> saved;
        file_version_t source{};
        if ((options.export_pending && szpont_lversion(name, &source)) ||
            !journal.load(name, options.resume || options.apply, [&](Reader &in, bool plan) {
                return plan ? decode(in, options, saved) : replay(in);
            })) {
            fputs("xdg-open: invalid, inaccessible or busy dispatch journal\n", stderr);
            return DocumentError;
        }
        if (options.discard) {
            if (journal.discard()) return 0;
            fputs("xdg-open: cannot remove or synchronize journal\n", stderr);
            return DocumentError;
        }
        // Overlay corrected locations and renewed versions in frame order.
        // Delivery history, group and MIME stay bound to the original index.
        for (auto &batch : saved) for (auto &doc : batch.documents) {
            const auto &item = items[doc.input_index];
            doc.directory = item.parent;
            doc.version = item.file;
            if (!doc.position.matches(doc.version)) return Conflict;
            if (item.destination.empty()) continue;
            doc.operand = doc.path = item.destination + (item.destination == "/" ? "" : "/") + item.record;
            doc.parent = doc.path.substr(0, std::max<size_t>(1, doc.path.rfind('/')));
            doc.mapped_record = &item.record;
            doc.check_access = true;
        }
        if (options.export_pending) return export_pending(options, saved, source);
        if (atomic_windows && (options.replacement || options.failures.relocate)) {
            fputs("xdg-open: review the files0 manifest again to change approved window groups\n", stderr);
            return Usage;
        }
        if (options.replacement || options.failures.relocate) return relocate(options, saved, terminal);
        const auto &indices = options.failures.indices;
        if (!indices.empty() && *indices.rbegin() > items.size()) {
            fputs("xdg-open: index outside dispatch journal\n", stderr);
            return Usage;
        }
        auto requested = [&](size_t index) { return indices.empty() || indices.count(index + 1); };
        const bool manifest_ok = options.manifest_current();
        file_version_t now{};
        bool base_ok = base.empty() || (options.root.prepare(base.c_str()) &&
            options.root.join(".") == canonical + (canonical == "/" ? "." : "/.") &&
            !szpont_lversion(canonical.c_str(), &now) && DocumentLaunch::same_object(identity, now));
        bool warned_base = false;
        std::vector<std::string> status(items.size(), "skipped");
        PositionInterpretations interpretations;
        if (options.review_state && !options.folder) for (const auto &batch : saved) for (const auto &doc : batch.documents)
            if (items[doc.input_index].result != Confirmed) interpretations.add(doc);
        Candidates candidates;
        for (size_t i = 0; i < saved.size(); ++i) {
            auto &batch = saved[i];
            if (atomic_windows && std::none_of(batch.documents.begin(), batch.documents.end(),
                    [&](const auto &doc) { return requested(doc.input_index); })) {
                batch.documents.clear();
                continue;
            }
            // A multi-file Exec may span several associations. An obsolete
            // default for one type must not suppress other eligible types.
            std::map<std::string, bool> checked;
            auto available = [&](const OpenDocument &doc) {
                auto [entry, fresh] = checked.try_emplace(doc.mime, false);
                if (fresh) entry->second = eligible(groups[i], batch.documents.size(), doc, options, terminal, candidates);
                return entry->second;
            };
            std::vector<OpenDocument> ready;
            for (auto &doc : batch.documents) {
                if (!atomic_windows && !requested(doc.input_index)) continue;
                const auto &item = items[doc.input_index];
                auto &label = status[doc.input_index];
                if (item.result == Confirmed) { label = "confirmed"; continue; }
                if (interpretations.conflicting(doc)) {
                    label = "conflicting-encodings";
                    review.failure = Conflict;
                    continue;
                }
                bool unknown = item.result == Unknown;
                if (unknown && options.resume && !options.retry_unknown) {
                    fprintf(stderr, "xdg-open: unknown result for #%zu %s; use --retry-unknown to repeat\n",
                            doc.input_index + 1, printable(doc.path).c_str());
                    review.failure = Conflict;
                    continue;
                }
                bool located = base_ok;
                if (doc.mapped_record) {
                    auto [it, fresh] = roots.try_emplace(item.destination);
                    doc.root = &it->second;
                    located = (!fresh || it->second.prepare(item.destination.c_str(), true)) &&
                        doc.root->path() == item.destination && DocumentLaunch::same_object(item.root, doc.root->version());
                } else if (!base.empty()) {
                    if (!base_ok && !warned_base) {
                        fputs("xdg-open: collection base changed or unavailable\n", stderr);
                        warned_base = true;
                    }
                    const auto &record = options.operands[doc.input_index];
                    located = base_ok && options.root.owns_record(record, doc.operand, doc.path);
                }
                bool current = manifest_ok && located;
                if (current && options.folder) current = doc.current() && doc.recheck_type();
                label = unknown ? "unknown" : item.result == Failed ? "failed" : "unsent";
                if (!current || (options.folder && !available(doc))) {
                    label += !current ? ":stale" : ":stale-application";
                    if (options.resume) fprintf(stderr, "xdg-open: skipping #%zu (%s): %s\n", doc.input_index + 1,
                                                label.c_str(), printable(doc.path).c_str());
                    review.failure = Conflict;
                    continue;
                }
                if (options.resume || !options.folder) ready.push_back(std::move(doc));
            }
            if (options.resume || !options.folder) {
                if (atomic_windows && ready.size() != batch.documents.size()) ready.clear();
                batch.documents = std::move(ready);
            }
        }
        if (!options.folder) {
            if (int error = associations(options, review, saved, status, terminal)) return error;
        }
        if (options.review_state) {
            if (!manifest.empty()) printf("manifest\t%s\t%s\n", printable(manifest).c_str(), manifest_ok ? "current" : "stale");
            if (!base.empty()) printf("base\t%s\t%s\n", printable(base).c_str(), base_ok ? "current" : "stale");
            for (size_t i = 0; i < items.size(); ++i) {
                const auto &item = items[i];
                const char *id = item.group ? item.choice.id.c_str() : "-";
                printf("%zu\tgroup=%zu\tattempt=%zu\t%s\t%s\t%s\t%s", i + 1, item.group, item.attempt,
                       status[i].c_str(), id, printable(options.operands[i]).c_str(), item.error ? strerror(item.error) : "-");
                item.position.print_fields();
                if (item.group && !options.folder) {
                    printf("\tchoice=%s\texec=%s%s", item.choice.pinned ? "explicit" : "default",
                           OpenCollectionReport::escaped(item.choice.command).c_str(), item.difference.c_str());
                    OpenCollectionReport::show_version("document", item.file);
                }
                if (item.source_number) printf("\tfiles0=%zu\torigin=%s", item.source_number,
                                               OpenCollectionReport::escaped(item.origin).c_str());
                if (options.reveal_positions() || (atomic_windows && item.group)) {
                    printf("\taction=%s", item.workspace ? "workspace" : "show-in-folder");
                    OpenCollectionReport::show_version("document", item.file);
                    OpenCollectionReport::show_version("parent", item.parent);
                    if (options.grep) {
                        const auto &hit = options.grep->records[options.grep->hits[i]];
                        printf("\tmatch=%s", GrepMatchReview::preview(hit.match).c_str());
                    }
                }
                if (!item.destination.empty()) printf("\tmapped-base=%s\trecord=%s", OpenCollectionReport::escaped(item.destination).c_str(),
                                                       OpenCollectionReport::escaped(item.record).c_str());
                putchar('\n');
            }
            return fflush(stdout) ? DocumentError : 0;
        }
        if (atomic_windows) {
            for (auto &batch : saved) {
                if (batch.documents.empty()) continue;
                if (options.review) {
                    if (review.tty < 0 && !review.connect()) return AssociationError;
                    const auto &first = batch.documents.front();
                    const auto &item = items[first.input_index];
                    for (const auto &doc : batch.documents)
                        if (dprintf(review.tty, "  #%zu  %s: %s\n", doc.input_index + 1,
                                    doc.workspace() ? "workspace" : "select", printable(doc.path).c_str()) < 0)
                            return AssociationError;
                    char line[32];
                    do {
                        if (dprintf(review.tty, "%sRetry group %zu: %s (%zu records)? [y]es/[n]o/[q] cancel all: ",
                                    item.result == Unknown ? "Unknown delivery; may duplicate. " : "", item.group,
                                    printable(first.target_path()).c_str(), batch.documents.size()) < 0) return AssociationError;
                        if (int error = answer(review.tty, line)) return error;
                    } while (strcasecmp(line, "y") && strcasecmp(line, "n"));
                    if (!strcasecmp(line, "n")) continue;
                }
                batches.push_back(std::move(batch));
            }
            options.review = true;
            return 0;
        }
        if (options.review) {
            if (int error = review_pending(review, saved)) return error;
        }
        if (directory_selection) {
            // Rebuild in source order even when corrections have merged
            // non-contiguous groups. One intent covers every selected hit.
            std::vector<OpenDocument *> ordered(items.size());
            for (auto &batch : saved) for (auto &doc : batch.documents)
                if (!options.review || doc.selected) ordered[doc.input_index] = &doc;
            FolderGroups directories;
            for (auto *doc : ordered) if (doc) {
                auto &handler = groups[items[doc->input_index].group - 1].handler;
                directories.add(batches, &handler, std::move(*doc));
            }
            options.review = true;
            return 0;
        }
        for (const auto &batch : saved) for (const auto &doc : batch.documents)
            if (!doc.folder && (!options.review || doc.selected)) interpretations.add(doc);
        for (auto &batch : saved) {
            size_t previous = 0;
            OpenPositionBatch budget;
            for (auto &doc : batch.documents) {
                if (options.review && !doc.selected) continue;
                if (interpretations.conflicting(doc)) {
                    fprintf(stderr, "xdg-open: conflicting encodings for %s; review matches again\n", printable(doc.path).c_str());
                    review.failure = Conflict;
                    continue;
                }
                const auto &item = items[doc.input_index];
                // A correction may lengthen paths or turn aliases into distinct
                // tabs. Repartition before writing an intent for the new run.
                const auto *handler = item.launcher ? item.launcher : batch.handler;
                bool split = previous != item.attempt || batches.empty() ||
                    batches.back().handler != handler || items[batches.back().documents.front().input_index].group != item.group ||
                    (!doc.folder && batches.back().documents.size() >= handler->app.document_batch_size() && !doc.position.line) ||
                    (doc.position.line && handler->app.position_format() != XdgApp::PositionFormat::SzpontEdit) ||
                    (doc.folder && !DocumentLaunch::same_object(doc.directory, batches.back().documents.front().directory));
                if (doc.position.line && handler->app.position_format() == XdgApp::PositionFormat::SzpontEdit &&
                    !fit_position(budget, doc, split)) return DocumentError;
                if (split) batches.push_back({handler, {}});
                previous = item.attempt;
                batches.back().documents.push_back(std::move(doc));
            }
        }
        if (int error = save_renewal(options, batches, terminal)) return error;
        options.review = true; // skip stale guards without re-approving their replacements
        return 0;
    }
};
