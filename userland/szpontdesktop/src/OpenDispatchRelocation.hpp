#pragma once

// Correction v1: one strict destination, then (original index, normalized
// relative name, parent, document) tuples. Positions, results and handlers
// remain bound to the original index, even after repeated corrections.
bool Dispatch::replay_correction(Reader &in) {
    size_t version, count;
    std::string destination;
    file_version_t root{};
    OpenCollectionRoot syntax;
    if (!in.word(version) || version != OpenDispatchJournal::correction_version ||
        !in.text(destination) || destination.front() != '/' ||
        (destination != "/" && !syntax.valid_record(std::string_view(destination).substr(1))) ||
        !in.version(root) || !in.word(count) || !count || count > items.size()) return false;
    std::vector<bool> seen(items.size());
    for (size_t n = 0; n < count; ++n) {
        size_t index;
        if (!in.word(index) || index >= items.size() || seen[index]) return false;
        seen[index] = true;
        auto &item = items[index];
        if (!item.group || item.result == Confirmed || !in.text(item.record) || !syntax.valid_record(item.record) ||
            destination.size() + (destination != "/") + item.record.size() >= PATH_MAX ||
            !in.version(item.parent) || !in.version(item.file)) return false;
        item.destination = destination;
        item.root = root;
    }
    // A later receipt must follow a fresh intent, never a pre-edit attempt.
    awaiting_receipt = false;
    return true;
}

int Dispatch::relocate(Options &options, std::vector<Batch> &saved, const std::string &terminal) {
    using Report = OpenCollectionReport;
    const auto &selection = options.failures;
    if (!selection.indices.empty() && *selection.indices.rbegin() > items.size()) {
        fputs("xdg-open: index outside journal\n", stderr);
        return Usage;
    }
    std::string destination, replacement;
    if (options.replacement) {
        auto path = absolute(options.replacement);
        auto slash = path.rfind('/');
        if (slash == path.npos || slash + 1 == path.size()) return Usage;
        destination = path.substr(0, slash ? slash : 1);
        replacement = path.substr(slash + 1);
    } else {
        if (base.empty()) {
            fputs("xdg-open: journal has no collection base; use --index=N --replace-with=PATH\n", stderr);
            return Usage;
        }
        destination = selection.relocate;
    }
    OpenCollectionRoot root;
    if (!root.prepare(destination.c_str(), true)) {
        perror("xdg-open: invalid relocation directory");
        return DocumentError;
    }
    printf("dispatch-relocation/1\tbase=%s\tproposed=%s\n", Report::escaped(base).c_str(), Report::escaped(root.path()).c_str());
    std::vector<const OpenDocument *> original(items.size());
    for (const auto &batch : saved) for (const auto &doc : batch.documents) original[doc.input_index] = &doc;
    std::vector<OpenDocument> ready;
    Candidates candidates;
    size_t blocked = 0;
    for (size_t i = 0; i < items.size(); ++i) {
        if (!selection.indices.empty() && !selection.indices.count(i + 1)) continue;
        const auto &item = items[i];
        printf("%zu\t%s", i + 1, Report::escaped(options.operands[i]).c_str());
        item.position.print_fields();
        if (!item.group || item.result == Confirmed) {
            puts(item.group ? "\tconfirmed:unchanged" : "\tskipped:unchanged");
            if (!selection.indices.empty()) ++blocked;
            continue;
        }
        const auto &old = *original[i];
        auto &group = groups[item.group - 1];
        const auto &record = options.replacement ? replacement : options.operands[i];
        printf("\t%s\tfrom=%s\tto=%s\tmime=%s\tapp=%s", item.result == Unknown ? "unknown:requires=--retry-unknown" :
               item.result == Failed ? "failed" : "unsent", Report::escaped(old.path).c_str(),
               Report::escaped(root.join(record)).c_str(), Report::escaped(options.reveal_positions() ? old.source_mime : old.mime).c_str(),
               group.handler.app.id.c_str());
        OpenDocument doc(old.position);
        doc.grep = old.grep;
        doc.grep_index = old.grep_index;
        doc.input_index = i;
        doc.root = &root;
        doc.mapped_record = &record;
        doc.check_access = true;
        doc.operand = root.join(record);
        ++blocked;
        if (!root.snapshot(record, doc.path, doc.directory, doc.version)) {
            printf("\tblocked: %s\n", errno == ELOOP ? "symlink rejected" : strerror(errno));
            continue;
        }
        if (journal.aliases(doc.version)) { puts("\tblocked: journal itself"); continue; }
        doc.parent = doc.path.substr(0, std::max<size_t>(1, doc.path.rfind('/')));
        if (!doc.probe(doc.mime) || !doc.current()) { puts("\tblocked: unreadable or stale"); continue; }
        if (options.reveal_positions()) doc.reveal();
        else if (options.folder && doc.mime != "inode/directory") {
            doc.folder = true;
            doc.mime = "inode/directory";
        }
        bool compatible = doc.mime == old.mime && doc.folder == old.folder;
        if (options.reveal_positions()) compatible = doc.valid_position_type() && doc.source_mime == old.source_mime;
        if (!compatible) printf("\tblocked:type-changed=%s", Report::escaped(options.reveal_positions() ? doc.source_mime : doc.mime).c_str());
        else if (doc.grep && !doc.recheck_type()) { puts("\tblocked:stale-match"); continue; }
        if (!eligible(group, saved[item.group - 1].documents.size(), old, options, terminal, candidates)) {
            printf("\tblocked:stale-application");
            compatible = false;
        }
        bool changed = false;
        if (!DocumentLaunch::same_object(old.version, doc.version)) { printf("\tdifferent-document"); changed = true; }
        else if (old.version.changes != doc.version.changes) { printf("\tversion-changed"); changed = true; }
        if (!DocumentLaunch::same_object(old.directory, doc.directory)) { printf("\tdifferent-parent"); changed = true; }
        if (!options.replacement && !DocumentLaunch::same_object(item.destination.empty() ? identity : item.root, root.version())) {
            printf("\tdifferent-base");
            changed = true;
        }
        if (changed) {
            Report::show_version("previous", old.version);
            Report::show_version("candidate", doc.version);
        }
        if (!compatible) { putchar('\n'); continue; }
        if (changed && !selection.accept) {
            printf("\trequires=--index=%zu --accept-changed\n", i + 1);
            continue;
        }
        --blocked;
        if (!changed && item.destination == root.path() && old.path == doc.path &&
            old.directory.changes == doc.directory.changes) {
            puts("\talready-mapped");
            continue;
        }
        puts(changed ? "\taccepted-change" : "\tready");
        ready.push_back(std::move(doc));
    }
    printf("eligible=%zu\tblocked=%zu\t%s\n", ready.size(), blocked, options.apply ? "apply" : "preview only");
    if (fflush(stdout) || ferror(stdout)) return DocumentError;
    if (!options.apply) return root.current() ? 0 : int(Conflict);
    if (ready.empty()) return blocked ? int(Conflict) : 0;

    Writer event;
    event.word(OpenDispatchJournal::correction);
    event.word(OpenDispatchJournal::correction_version);
    event.text(root.path()); event.version(root.version()); event.word(ready.size());
    candidates.clear();
    for (const auto &doc : ready) {
        auto g = items[doc.input_index].group - 1;
        if (!doc.recheck_type() || !eligible(groups[g], saved[g].documents.size(), doc, options, terminal, candidates))
            return Conflict;
        event.word(doc.input_index);
        event.text(std::string_view(doc.path).substr(root.path().size() + (root.path() != "/")));
        event.version(doc.directory); event.version(doc.version);
    }
    for (const auto &doc : ready) if (!doc.current()) return Conflict;
    if (!journal.append(event)) {
        fputs("xdg-open: cannot synchronize corrections; inspect --review-state before retrying\n", stderr);
        return DocumentError;
    }
    fprintf(stderr, "xdg-open: saved %zu corrections; %zu blocked; no applications launched\n", ready.size(), blocked);
    return blocked ? int(Conflict) : 0;
}
