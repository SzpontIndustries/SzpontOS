#pragma once

// The frame checksum covers the complete preceding plan and receipt history.
// Only the binding and file token can change; corrections own path changes.
bool Dispatch::replay_renewal(Reader &in) {
    size_t version, count;
    if (!in.word(version) || version != OpenDispatchJournal::renewal_version ||
        !in.word(count) || !count || count > items.size()) return false;
    std::vector<bool> seen(items.size());
    while (count--) {
        size_t index, pinned, line, column;
        if (!in.word(index) || index >= items.size() || seen[index]) return false;
        seen[index] = true;
        auto &item = items[index];
        auto &choice = item.choice;
        if (!item.group || item.result == Confirmed || !in.word(line) || !in.word(column) ||
            line != item.position.line || column != item.position.column ||
            !in.word(pinned) || pinned > 1 || !in.text(choice.id) || !XdgRegistry::valid_id(choice.id) ||
            !in.text(choice.command, command_limit) || !in.word(choice.fingerprint) ||
            !in.version(item.file)) return false;
        choice.pinned = pinned;
    }
    awaiting_receipt = false;
    return true;
}

int Dispatch::associations(Options &options, Review &review, std::vector<Batch> &saved,
                           std::vector<std::string> &status, const std::string &terminal) {
    // Split even one original %F run by concrete MIME, approval, changed
    // source and delivery certainty. Never reorder the underlying documents.
    struct Proposal {
        const XdgApp *same{}, *current{}, *ranked{};
        unsigned long same_key{}, current_key{};
        bool unchanged{}, changed_file{};
        std::vector<OpenDocument *> records;
    };
    Candidates candidates;
    std::map<std::tuple<std::string, std::string, unsigned long, bool, bool, bool, bool>, Proposal> plans;
    for (auto &batch : saved) for (auto &doc : batch.documents) {
        auto &item = items[doc.input_index];
        const auto &old = item.choice;
        file_version_t now{};
        if (szpont_lversion(doc.path.c_str(), &now) || journal.aliases(now)) {
            status[doc.input_index] += ":stale";
            continue;
        }
        const bool changed = !DocumentLaunch::same_object(now, doc.version) || now.changes != doc.version.changes;
        // A stored grep interpretation is evidence about the original bytes,
        // not a generic instruction to open any replacement at this offset.
        const bool pinned = !doc.position.metadata.empty() || !doc.position.encoding.empty();
        if (changed && !pinned) doc.version = now;
        doc.check_access = true;
        if (!doc.current() || !doc.recheck_type()) {
            status[doc.input_index] += ":stale";
            continue;
        }
        auto [it, fresh] = plans.try_emplace(std::make_tuple(doc.mime, old.id, old.fingerprint, old.pinned,
            changed, item.result == Unknown, doc.position.requires_editor()));
        auto &plan = it->second;
        plan.records.push_back(&doc);
        if (!fresh) continue;
        plan.changed_file = changed;
        auto [list, scan] = candidates.try_emplace(doc.mime);
        auto &apps = list->second;
        if (scan) {
            XdgRegistry::Version version;
            if (resolve("xdg-open", doc.mime, apps, false, version)) apps.clear();
        }
        if (!apps.empty()) plan.ranked = &apps.front();
        for (const auto &app : apps) {
            if (&app != &apps.front() && app.id != old.id) continue;
            if (doc.position.line && app.position_format() == XdgApp::PositionFormat::Unsupported) continue;
            if (doc.position.requires_editor() && app.position_format() != XdgApp::PositionFormat::SzpontEdit) continue;
            unsigned long key;
            if (app.exec.empty() || app.exec.size() > command_limit || !signature(app, terminal, key)) continue;
            if (&app == &apps.front()) { plan.current = &app; plan.current_key = key; }
            if (app.id == old.id) { plan.same = &app; plan.same_key = key; }
        }
        plan.unchanged = plan.same && plan.same_key == old.fingerprint &&
            (old.command.empty() || old.command == plan.same->exec);
    }
    auto describe = [](const XdgApp *app) {
        return app ? app->id + " Exec=" + OpenCollectionReport::escaped(app->exec) : std::string("unavailable");
    };
    for (auto &[key, plan] : plans) {
        const auto &first = *plan.records.front();
        const auto &sample = items[first.input_index];
        const auto old = sample.choice;
        bool required = plan.changed_file || !plan.unchanged || (!old.pinned && plan.current != plan.same);
        bool offer = required || (old.pinned && plan.same != plan.current);
        const XdgApp *chosen = required ? nullptr : plan.same;
        bool pinned = old.pinned;
        if (offer) {
            auto diff = "\tentry=" + describe(plan.same) + "\tdefault=" + describe(plan.ranked);
            if (plan.ranked && !plan.current) diff += " (incompatible or unavailable)";
            if (!plan.unchanged) diff += "\tentry-changed";
            if (plan.changed_file) diff += "\tdocument-changed";
            for (auto *doc : plan.records) {
                if (options.review_state) items[doc->input_index].difference = diff;
                if (required) status[doc->input_index] += ":needs-review";
            }
            if (options.review_state) continue;
            if (options.review && review.tty < 0 && !review.connect()) return AssociationError;
            int out = options.review ? review.tty : STDERR_FILENO;
            if (dprintf(out, "xdg-open: %s (%zu records%s) saved %s: %s Exec=%s%s\n",
                        printable(first.mime).c_str(), plan.records.size(), sample.result == Unknown ? ", possible duplicates" : "",
                        old.pinned ? "explicit" : "default", old.id.c_str(),
                        old.command.empty() ? "(legacy snapshot unavailable)" : OpenCollectionReport::escaped(old.command).c_str(),
                        diff.c_str()) < 0) return AssociationError;
            if (options.review && (plan.same || plan.current)) {
                for (auto *doc : plan.records) {
                    auto label = OpenCollectionReport::escaped(doc->path);
                    if (doc->position.line) label += " +" + std::to_string(doc->position.line) + ":" + std::to_string(doc->position.column);
                    if (dprintf(out, "  #%zu %s%s\n", doc->input_index + 1, label.c_str(),
                                plan.changed_file ? " (approve new version)" : "") < 0) return AssociationError;
                }
                for (;;) {
                    if (dprintf(out, "%s%s[n] defer, [q] cancel: ", plan.unchanged ? "[k] keep and pin, " :
                                plan.same ? "[u] approve updated entry and pin, " : "",
                                plan.current ? "[d] use current default, " : "") < 0) return AssociationError;
                    char line[32];
                    if (int error = answer(out, line)) return error;
                    if (!strcasecmp(line, "n")) { chosen = nullptr; break; }
                    if (plan.current && !strcasecmp(line, "d")) { chosen = plan.current; pinned = false; break; }
                    if (plan.same && !strcasecmp(line, plan.unchanged ? "k" : "u")) {
                        chosen = plan.same; pinned = true; break;
                    }
                }
            }
        }
        if (!chosen || options.review_state) continue;
        auto &handler = launchers[{chosen->id, pinned}];
        if (!handler.app.id.empty() && Handler::key(handler.app) != Handler::key(*chosen)) return Conflict;
        handler.app = *chosen;
        handler.pinned = pinned;
        for (auto *doc : plan.records) {
            auto &item = items[doc->input_index];
            item.launcher = &handler;
            item.renew = required || pinned != old.pinned || chosen->id != old.id;
            if (item.renew) item.choice = {chosen->id, chosen->exec, pinned ? plan.same_key : plan.current_key, pinned};
        }
    }
    if (options.review_state) return 0;
    for (auto &batch : saved) {
        auto &docs = batch.documents;
        docs.erase(std::remove_if(docs.begin(), docs.end(), [&](const auto &doc) {
            if (items[doc.input_index].launcher) return false;
            fprintf(stderr, "xdg-open: deferred #%zu (%s): %s; inspect --resume with --review\n",
                    doc.input_index + 1, status[doc.input_index].c_str(), printable(doc.path).c_str());
            review.failure = Conflict;
            return true;
        }), docs.end());
    }
    // Default checks now depend on each handler, including mixed renewals.
    options.mode = Mode::Open;
    return 0;
}

int Dispatch::save_renewal(const Options &options, const std::vector<Batch> &batches, const std::string &terminal) {
    size_t count = 0;
    for (const auto &batch : batches) for (const auto &doc : batch.documents)
        if (items[doc.input_index].renew) ++count;
    if (!count) return 0;
    Writer event;
    event.word(OpenDispatchJournal::renewal);
    event.word(OpenDispatchJournal::renewal_version);
    event.word(count);
    for (const auto &batch : batches) {
        for (const auto &doc : batch.documents) {
            const auto &item = items[doc.input_index];
            if (!item.renew) continue;
            const auto &choice = item.choice;
            event.word(doc.input_index); event.word(doc.position.line); event.word(doc.position.column);
            event.word(choice.pinned); event.text(choice.id); event.text(choice.command);
            event.word(choice.fingerprint); event.version(doc.version);
        }
    }
    auto validate = [&] {
        for (const auto &batch : batches)
            if (batch.validate(0, batch.documents.size(), options.mode) || !matches(batch, terminal)) return false;
        for (const auto &batch : batches) for (const auto &doc : batch.documents) if (!doc.current()) return false;
        return options.manifest_current();
    };
    if (!journal.publish_edit([&](Writer &out) { out = std::move(event); return true; }, validate)) {
        fputs("xdg-open: cannot save renewed plan; inspect --review-state before retrying\n", stderr);
        return Conflict;
    }
    return 0;
}
