#pragma once

// Private to xdg-open. Use the dispatch journal's locked, checksummed frames,
// but a distinct plan tag: this is a list of operands, never an Exec plan.
struct OpenCollectionReport {
    using Writer = OpenDispatchJournal::Writer;
    using Reader = OpenDispatchJournal::Reader;
    enum Reason : unsigned long {
        Unsent, Recognition, Missing, Denied, Changed, BaseChanged, NoApp, DisplayError,
        LaunchFailed, Encoding, Skipped, Duplicate, Cancel, Unknown, Delivered
    };
    static constexpr const char *labels[] = {
        "not-attempted", "recognition", "missing", "access-denied", "changed", "base-changed",
        "no-application", "display-unavailable", "launch-failed", "encoding", "not-selected",
        "duplicate", "cancelled", "unknown-delivery", "delivered"
    };
    struct Item {
        Reason reason{Unsent};
        std::string path;
        file_version_t file{}, parent{}, base{};
        bool uncertain{}, dirty{};
    };
    OpenDispatchJournal journal;
    const char *name{};
    bool retry{}, inspect{}, accept{}, literal{}, rooted{}, folder{}, created{}, base_ok{};
    std::set<size_t> indices;
    std::string base;
    file_version_t identity{}, report_file{};
    std::vector<Item> items;

    static std::string escaped(std::string_view value) {
        constexpr char hex[] = "0123456789abcdef";
        std::string result;
        for (unsigned char c : value) {
            if (c >= 32 && c != 127 && c != '\\') result += c;
            else { result += "\\x"; result += hex[c >> 4]; result += hex[c & 15]; }
        }
        return result;
    }

    static bool token(Reader &in, file_version_t &v) {
        return in.word(v.filesystem) && in.word(v.inode) && in.word(v.generation) && in.word(v.changes);
    }

    static void show_version(const char *key, const file_version_t &v) {
        if (v.filesystem) printf("\t%s=%lu:%lu:%lu:%lu", key, v.filesystem, v.inode, v.generation, v.changes);
    }

    template<class Options>
    bool decode(Reader &in, bool plan, Options &options) {
        size_t count;
        if (plan) {
            std::string tag;
            size_t flags;
            if (!in.text(tag, 32) || tag != "collection-report/1" || !in.word(flags) || flags > 7 ||
                !in.text(base) || base.front() != '/' || !in.word(count) || count > Options::max_paths) return false;
            literal = flags & 1;
            rooted = flags & 2;
            folder = flags & 4;
            if (rooted && !literal) return false;
            items.resize(count);
            size_t left = Options::max_bytes;
            for (size_t i = 0; i < count; ++i) {
                auto &arg = options.operands.emplace_back();
                if (!in.text(arg, left) || arg.size() >= left || (literal && arg.size() >= PATH_MAX)) return false;
                left -= arg.size() + 1;
            }
        }
        if (!in.word(count) || count > items.size() || (plan && count != items.size())) return false;
        size_t previous = 0;
        for (size_t n = 0; n < count; ++n) {
            size_t index, reason, uncertain, path;
            if (!in.word(index) || index <= previous || index > items.size() || !in.word(reason) || reason > Delivered ||
                !in.word(uncertain) || uncertain > 1 || !in.word(path) || path > 1) return false;
            auto &item = items[index - 1];
            if (item.reason == Delivered) return false;
            item.reason = static_cast<Reason>(reason);
            item.uncertain = uncertain || item.reason == Unknown;
            item.path.clear();
            if ((path && (!in.text(item.path) || item.path.front() != '/')) || !token(in, item.file) ||
                !token(in, item.parent) || !token(in, item.base)) return false;
            previous = index;
        }
        return true;
    }

    bool checkpoint(const std::vector<std::string> &args) {
        if (!name) return true;
        Writer out;
        if (!created) {
            out.text("collection-report/1");
            out.word(literal | (rooted << 1) | (folder << 2));
            out.text(base);
            out.word(args.size());
            for (const auto &arg : args) out.text(arg);
        }
        size_t count = 0;
        for (const auto &item : items) if (!created || item.dirty) ++count;
        if (created && !count) return true;
        out.word(count);
        for (size_t i = 0; i < items.size(); ++i) {
            auto &item = items[i];
            if (created && !item.dirty) continue;
            out.word(i + 1); out.word(item.reason); out.word(item.uncertain);
            out.word(!item.path.empty());
            if (!item.path.empty()) out.text(item.path);
            out.version(item.file); out.version(item.parent); out.version(item.base);
            item.dirty = false;
        }
        if (!(created ? journal.append(out) : journal.create(name, out))) {
            fputs("xdg-open: report write unconfirmed; dispatch stopped; inspect --review-report before retrying\n", stderr);
            return false;
        }
        created = true;
        return true;
    }

    template<class Options>
    int start(Options &options) {
        if (retry || inspect) {
            if (!journal.load(name, retry, [&](Reader &in, bool plan) { return decode(in, plan, options); }) ||
                szpont_lversion(name, &report_file)) {
                fputs("xdg-open: invalid, inaccessible or busy collection report\n", stderr);
                return DocumentError;
            }
            created = true;
            if (inspect) {
                printf("collection-report/1\tbase=%s\t%s\t%s\n", escaped(base).c_str(), rooted ? "rooted" :
                       literal ? "literal" : "arguments", folder ? "folders" : "documents");
                for (size_t i = 0; i < items.size(); ++i) {
                    const auto &item = items[i];
                    printf("%zu\t%s%s\t%s", i + 1, labels[item.reason],
                           item.uncertain && item.reason != Unknown ? ":unknown-delivery" : "",
                           escaped(options.operands[i]).c_str());
                    if (!item.path.empty()) printf("\tpath=%s", escaped(item.path).c_str());
                    show_version("document", item.file);
                    show_version("parent", item.parent);
                    show_version("base", item.base);
                    putchar('\n');
                }
                return fflush(stdout) || ferror(stdout) ? DocumentError : 0;
            }
            if ((!indices.empty() && *indices.rbegin() > items.size()) || (folder && options.mode != Mode::Open))
                return Usage;
            options.folder = folder;
        } else {
            literal = options.files0_from;
            rooted = options.base_directory;
            folder = options.folder;
            char cwd[PATH_MAX];
            if (!getcwd(cwd, sizeof(cwd))) return DocumentError;
            base = cwd;
            if (rooted) {
                if (*options.base_directory == '/') base = options.base_directory;
                else base += std::string(base == "/" ? "" : "/") + options.base_directory;
            }
            if (base.size() >= PATH_MAX) return DocumentError;
        }
        options.base_directory = rooted ? base.c_str() : nullptr;
        char resolved[PATH_MAX];
        base_ok = options.root.prepare(base.c_str()) && realpath(base.c_str(), resolved) &&
                  !szpont_lversion(resolved, &identity) && options.root.current();
        if (!base_ok) perror("xdg-open: collection base unavailable");
        return 0;
    }

    bool select(size_t i, bool retry_unknown) {
        auto &item = items[i];
        if (retry && ((!indices.empty() && !indices.count(i + 1)) || item.reason == Delivered ||
                      item.reason == Skipped || item.reason == Duplicate || item.reason == Cancel)) return false;
        if (item.uncertain && !retry_unknown) {
            fprintf(stderr, "xdg-open: record %zu: unknown delivery; use --retry-unknown\n", i + 1);
            return false;
        }
        return true;
    }

    void mark(size_t i, Reason reason) {
        if (!name) return;
        auto &item = items[i];
        item.reason = reason;
        item.dirty = true;
        if (reason == Delivered) item.uncertain = false;
    }

    static Reason issue(int error, Reason fallback) {
        if (error == EACCES || error == EPERM) return Denied;
        if (error == ENOENT || error == ENOTDIR) return Missing;
        return fallback;
    }

    bool capture(size_t i, const Document &doc, bool ready, int error) {
        auto &item = items[i];
        auto different = [](const auto &old, const auto &now) {
            return old.filesystem && now.filesystem && !DocumentLaunch::same_object(old, now);
        };
        bool moved = different(item.base, identity);
        bool changed = different(item.file, doc.version) || different(item.parent, doc.directory) ||
            (item.file.filesystem && doc.version.filesystem && item.file.changes != doc.version.changes) ||
            (!item.path.empty() && !doc.path.empty() && item.path != doc.path);
        if ((moved || changed) && (!accept || !ready)) {
            mark(i, moved ? BaseChanged : Changed);
            fprintf(stderr, "xdg-open: record %zu changed; review before --index=%zu --accept-changed\n", i + 1, i + 1);
            return false;
        }
        // A failed lookup must never erase the last known good guard.
        if (identity.filesystem) item.base = identity;
        if (doc.version.filesystem) item.file = doc.version;
        if (doc.directory.filesystem) item.parent = doc.directory;
        if (!doc.path.empty()) item.path = doc.path;
        if (doc.version.filesystem && access(doc.path.c_str(), R_OK)) {
            error = errno;
            ready = false;
        } else if (!ready && doc.version.filesystem && !doc.current()) {
            mark(i, Changed);
            return false;
        }
        mark(i, ready ? Unsent : issue(error, Recognition));
        return ready;
    }
};
