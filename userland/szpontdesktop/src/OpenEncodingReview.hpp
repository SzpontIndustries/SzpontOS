#pragma once

// Group before editor byte limits split the selection. The first occurrence
// determines prompt order, never the spelling of a path or the inode number.
struct PositionInterpretations {
    using Identity = std::tuple<unsigned long, unsigned long, unsigned long>;
    struct Choice {
        std::string encoding;
        size_t example{}, count{};
    };
    using Group = std::vector<Choice>;
    std::map<Identity, size_t> indices;
    std::vector<Group> groups;

    static Identity key(const file_version_t &v) { return {v.filesystem, v.inode, v.generation}; }

    void add(const OpenDocument &doc) {
        // Automatic decoding is a distinct interpretation, not an instruction
        // to let another hit force its encoding on this one.
        if (doc.position.encoding.empty() && doc.position.metadata.empty()) return;
        auto [it, fresh] = indices.emplace(key(doc.version), groups.size());
        if (fresh) groups.emplace_back();
        auto &group = groups[it->second];
        for (auto &choice : group) if (choice.encoding == doc.position.encoding) {
            ++choice.count;
            return;
        }
        group.push_back({doc.position.encoding, doc.input_index, 1});
    }

    bool conflicting(const OpenDocument &doc) const {
        auto it = indices.find(key(doc.version));
        return it != indices.end() && groups[it->second].size() > 1;
    }
};

inline int resolve_encodings(std::vector<OpenDocument> &documents, const std::map<std::string, Handler> &handlers,
                             Options &options, Review &review) {
    PositionInterpretations plan;
    auto selected = [&](const OpenDocument &doc) {
        if (!options.review) return true;
        const auto &handler = handlers.at(doc.mime);
        return handler.count && (handler.selected || doc.selected);
    };
    for (const auto &doc : documents) if (selected(doc)) plan.add(doc);

    std::vector<std::string> decisions(plan.groups.size());
    for (size_t i = 0; i < plan.groups.size(); ++i) {
        const auto &group = plan.groups[i];
        if (group.size() < 2) continue;
        int out = options.review ? review.tty : STDERR_FILENO;
        if (dprintf(out, "xdg-open: conflicting encodings for %s (including aliases):\n",
                    printable(options.operands[group.front().example]).c_str()) < 0) return AssociationError;
        for (size_t j = 0; j < group.size(); ++j) {
            const auto &choice = group[j];
            if (!options.review) {
                if (dprintf(out, "  %s: %zu matches\n", choice.encoding.c_str(), choice.count) < 0) return AssociationError;
                continue;
            }
            const auto &grep = *options.grep;
            const auto &hit = grep.records[grep.hits[choice.example]];
            if (dprintf(out, "  %zu. %s (%zu matches) #%zu +%zu:%zu %s  match: %s  %s\n",
                        j + 1, choice.encoding.c_str(), choice.count, choice.example + 1,
                        hit.position.line, hit.position.column, printable(options.operands[choice.example]).c_str(),
                        grep.preview(hit.match).c_str(), grep.preview(hit.text).c_str()) < 0) return AssociationError;
        }
        if (!options.review) {
            fputs(options.failures.name ? "xdg-open: document deferred; use --review --retry-report=FILE to choose an encoding\n"
                                        : "xdg-open: no launch; use --review to choose or --report=FILE to save conflicts\n", stderr);
        } else for (;;) {
            if (dprintf(out, "Keep only matches in 1-%zu, [d]efer document or [q] cancel all: ", group.size()) < 0)
                return AssociationError;
            char line[32];
            if (int error = answer(out, line)) return error;
            if (!strcmp(line, "d") || !strcmp(line, "D")) break;
            size_t number{};
            if (Position::number(line, number) && number <= group.size()) {
                decisions[i] = group[number - 1].encoding;
                break;
            }
        }
        if (decisions[i].empty()) review.failure = Conflict;
    }

    // Commit only after every prompt succeeded. Explicitly rejected alternatives
    // are historical; a deferred group remains retryable in its entirety.
    auto &report = options.failures;
    documents.erase(std::remove_if(documents.begin(), documents.end(), [&](const OpenDocument &doc) {
        if (!selected(doc) || !plan.conflicting(doc)) return false;
        const auto &chosen = decisions[plan.indices.at(plan.key(doc.version))];
        if (chosen == doc.position.encoding) return false;
        report.mark(doc.input_index, chosen.empty() ? report.EncodingConflict : report.Skipped);
        return true;
    }), documents.end());
    return 0;
}
