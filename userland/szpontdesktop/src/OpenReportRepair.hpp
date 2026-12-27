#pragma once

int OpenCollectionReport::repair(const std::vector<std::string> &args, const std::string &path, bool apply) {
    const size_t index = *indices.begin();
    const auto &item = items[index - 1];
    if (historical(item)) {
        fprintf(stderr, "xdg-open: record %zu is %s; history cannot be edited\n", index, labels[item.reason]);
        return Conflict;
    }
    // Split the literal spelling before resolution: realpath on the whole
    // operand would hide a symlink, and argv URI decoding would alter names.
    auto slash = path.rfind('/');
    const std::string directory = slash == path.npos ? "." : path.substr(0, slash ? slash : 1);
    const std::string leaf = path.substr(slash + 1);
    if (leaf.empty() || path.size() >= PATH_MAX) return Usage;
    OpenCollectionRoot root;
    OpenDocument doc(item.position);
    doc.root = &root;
    doc.mapped_record = &leaf;
    doc.check_access = true;
    doc.input_index = index - 1;
    const auto &old = item.path.empty() ? args[index - 1] : item.path;
    // Older frames and missing operands may only have a name to classify.
    auto expected = item.mime.empty() ? XdgRegistry::document_type(old.substr(old.rfind('/') + 1)) : item.mime;
    auto prepare = [&](Writer &out) {
        if (!root.prepare(directory.c_str(), true) ||
            !root.snapshot(leaf, doc.path, doc.directory, doc.version, &doc.operand)) {
            perror("xdg-open: invalid replacement (links are not allowed)");
            return false;
        }
        if (journal.aliases(doc.version)) return doc.fail("report cannot replace a document");
        doc.parent = root.path();
        if (!doc.probe(doc.mime) || !doc.current()) return false;
        const bool same = DocumentLaunch::same_object(item.file, doc.version);
        const bool unchanged = same && item.file.changes == doc.version.changes;
        const bool same_parent = DocumentLaunch::same_object(item.parent, doc.directory);
        printf("repair/1\t%zu\t%s\t%s\tfrom=%s\tto=%s", index, labels[item.reason],
               escaped(args[index - 1]).c_str(), escaped(old).c_str(), escaped(doc.path).c_str());
        show_position(item);
        if (item.uncertain) printf("\trequires=--retry-unknown");
        show_version("previous", item.file);
        show_version("candidate", doc.version);
        show_version("previous-parent", item.parent);
        show_version("candidate-parent", doc.directory);
        printf("\texpected=%s\tmime=%s", escaped(expected).c_str(), escaped(doc.mime).c_str());
        if (!same) printf("\t%s", item.file.filesystem ? "different-document" : "unverified");
        else if (!unchanged) printf("\tversion-changed");
        if (!same_parent) printf("\tdifferent-parent");
        bool compatible = !doc.mime.empty() && doc.valid_position_type() &&
                          (!folder || doc.mime != "inode/directory") &&
                          (expected.empty() ? unchanged || item.position.line : expected == doc.mime);
        bool approved = (unchanged && same_parent) || accept;
        if (!compatible) puts("\tblocked:incompatible-or-unknown-type");
        else if (!approved) printf("\trequires=--index=%zu --accept-changed\n", index);
        else puts(apply ? "\tready" : "\tpreview only");
        if (fflush(stdout) || ferror(stdout) || !compatible || (apply && !approved)) return false;
        out.word(0); // No status updates, including for unknown delivery.
        out.text("repair/1"); out.word(index); out.text(doc.path); out.text(doc.mime);
        out.version(doc.directory); out.version(doc.version);
        return true;
    };
    auto validate = [&] { return doc.recheck_type() && doc.current() && attached(); };
    if (!apply) {
        Writer preview;
        return prepare(preview) && validate() ? 0 : int(Conflict);
    }
    if (!journal.publish_edit(prepare, validate)) {
        fputs("xdg-open: correction not confirmed; review the report again\n", stderr);
        return Conflict;
    }
    fprintf(stderr, "xdg-open: saved correction for record %zu; no applications launched\n", index);
    return 0;
}
