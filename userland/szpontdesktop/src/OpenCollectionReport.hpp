#pragma once

#include "OpenDispatchJournal.hpp"
#include "OpenCollectionRoot.hpp"
#include "XdgApp.hpp"
#include <algorithm>
#include <charconv>
#include <set>

namespace SzpontDesktop::Collection {
using namespace XdgCli;

enum class Mode { Open, List, Query, Reset, Choose, App, FilterMime, FilterApp, Print0 };
struct Position {
    static constexpr size_t metadata_limit = sizeof("Windows-1250:") - 1 + 4 * 16;
    size_t line{}, column{};
    std::string encoding{};
    std::string line_field{}, column_field{};
    std::string metadata{};
    file_version_t expected{};

    bool parse_metadata(std::string_view field) {
        auto colon = field.find(':');
        if (colon == field.npos || field.size() != colon + 65 ||
            !DocumentLaunch::position_encoding(field.substr(0, colon))) return false;
        auto digits = field.data() + colon + 1;
        for (auto word : {&expected.filesystem, &expected.inode, &expected.generation, &expected.changes}) {
            auto result = std::from_chars(digits, digits + 16, *word, 16);
            if (result.ec != std::errc{} || result.ptr != digits + 16) return false;
            digits += 16;
        }
        if (!expected.filesystem) return false;
        encoding = field.substr(0, colon);
        metadata = field; // Preserve hex case as well as literal decimal coordinates.
        return true;
    }

    bool matches(const file_version_t &file) const {
        return metadata.empty() || (DocumentLaunch::same_object(expected, file) && expected.changes == file.changes);
    }

    bool read_fields(OpenDispatchJournal::Reader &in, size_t &left, bool versioned) {
        auto field = [&](std::string &text, size_t &value) {
            if (!in.text(text, left) || text.size() >= left || !number(text, value)) return false;
            left -= text.size() + 1;
            return true;
        };
        if (!field(line_field, line) || !field(column_field, column)) return false;
        if (!versioned) return true;
        std::string raw;
        if (!in.text(raw, metadata_limit) || raw.size() >= left || !parse_metadata(raw)) return false;
        left -= raw.size() + 1;
        return true;
    }

    void write_fields(OpenDispatchJournal::Writer &out) const {
        out.text(line_field);
        out.text(column_field);
        if (!metadata.empty()) out.text(metadata);
    }

    static bool valid(size_t value) { return value != 0 && value <= LONG_MAX; }
    void print_fields() const {
        if (line) printf("\tline=%zu\tcolumn=%zu", line, column);
        if (!encoding.empty()) printf("\tencoding=%s", encoding.c_str());
        if (!metadata.empty()) printf("\tposition-version=%s", metadata.c_str() + encoding.size() + 1);
    }
    static bool number(std::string_view text, size_t &value) {
        if (value || text.empty()) return false;
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end && valid(value);
    }
    bool parse(std::string_view arg) {
        if (line || column || arg.empty() || arg.front() != '+') return false;
        arg.remove_prefix(1);
        const auto colon = arg.find(':');
        if (!number(arg.substr(0, colon), line)) return false;
        if (colon == arg.npos) column = 1;
        else if (!number(arg.substr(colon + 1), column)) return false;
        return true;
    }
};

// Use the dispatch journal's locked, checksummed frames,
// but a distinct plan tag: this is a list of operands, never an Exec plan.
struct OpenCollectionReport {
    using Writer = OpenDispatchJournal::Writer;
    using Reader = OpenDispatchJournal::Reader;
    enum Reason : unsigned long {
        Unsent, Recognition, Missing, Denied, Changed, BaseChanged, NoApp, DisplayError,
        LaunchFailed, Encoding, Skipped, Duplicate, Cancel, Unknown, Delivered, EncodingConflict
    };
    static constexpr const char *labels[] = {
        "not-attempted", "recognition", "missing", "access-denied", "changed", "base-changed",
        "no-application", "display-unavailable", "launch-failed", "encoding", "not-selected",
        "duplicate", "cancelled", "unknown-delivery", "delivered", "conflicting-encodings"
    };
    struct Item {
        Reason reason{Unsent};
        Position position;
        std::string path, mapped, replacement, mime;
        file_version_t file{}, parent{}, base{};
        bool uncertain{}, dirty{}, remapped{};
    };
    OpenDispatchJournal journal;
    const char *name{};
    const char *relocate{};
    std::map<std::string, OpenCollectionRoot> roots;
    bool retry{}, inspect{}, accept{}, literal{}, rooted{}, folder{}, created{}, base_ok{};
    bool positioned{}, literal_positions{}, versioned{};
    std::string_view matches; // Borrowed from the immutable GrepMatchReview input.
    std::set<size_t> indices;
    std::string base;
    file_version_t identity{}, report_file{};
    std::string expected_revision;
    std::string revision() const {
        std::string result;
        for (auto n : {report_file.filesystem, report_file.inode, report_file.generation, report_file.changes})
            DocumentLaunch::append_word(result, n);
        return result;
    }
    std::vector<Item> items;

    const char *format() const {
        if (versioned) return "collection-report/5";
        if (literal_positions) return "collection-report/4";
        if (!matches.empty()) return "collection-report/3";
        return positioned ? "collection-report/2" : "collection-report/1";
    }

    static void show_position(const Item &item) {
        item.position.print_fields();
    }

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
            if (!in.text(tag, 32)) return false;
            const bool encoded = tag == "collection-report/3";
            versioned = tag == "collection-report/5";
            literal_positions = versioned || tag == "collection-report/4";
            positioned = literal_positions || encoded || tag == "collection-report/2";
            if ((!encoded && tag != format()) || !in.word(flags) || flags > 7 ||
                !in.text(base) || base.front() != '/' || !in.word(count)) return false;
            literal = flags & 1;
            rooted = flags & 2;
            folder = flags & 4;
            // The folder bit changes delivery only; V2 triples and V3 matches
            // still describe the source documents, including repeated hits.
            if (((rooted || positioned) && !literal) || (literal_positions && !versioned && !folder)) return false;
            // V3 stores the original bounded SZGREP1 stream instead of triples.
            // Reuse its parser so retry checks the same match, range and context.
            if (encoded) {
                if (rooted || base != "/" || count > Options::max_bytes || count > in.data.size()) return false;
                if (!options.restore_matches(in.data.substr(0, count), *this)) return false;
                in.data.remove_prefix(count);
                count = 0; // No separate operand list.
            } else {
                if (count > Options::max_paths) return false;
                items.resize(count);
            }
            size_t left = Options::max_bytes - (versioned ? DocumentLaunch::position_header.size() : 0);
            for (size_t i = 0; i < count; ++i) {
                auto &arg = options.operands.emplace_back();
                if (!in.text(arg, left) || arg.size() >= left || (literal && arg.size() >= PATH_MAX)) return false;
                left -= arg.size() + 1;
                // V2 binds a positive pair to each literal operand in the immutable
                // plan. Status and relocation frames only refer to original indices.
                if (literal_positions) {
                    if (!items[i].position.read_fields(in, left, versioned)) return false;
                } else if (positioned) {
                    auto &pos = items[i].position;
                    if (!in.word(pos.line) || !in.word(pos.column) || !Position::valid(pos.line) ||
                        !Position::valid(pos.column)) return false;
                    size_t bytes = std::to_string(pos.line).size() + std::to_string(pos.column).size() + 2;
                    if (bytes > left) return false;
                    left -= bytes;
                }
            }
        }
        if (!in.word(count) || count > items.size() || (plan && count != items.size())) return false;
        // A correction changes only the effective lookup, never the plan or delivery state.
        if (!plan && !count && !in.data.empty()) {
            std::string tag;
            size_t index;
            if ((!matches.empty() && !folder) || !in.text(tag, 32) || tag != "repair/1" || !in.word(index) || !index || index > items.size()) return false;
            auto &item = items[index - 1];
            OpenCollectionRoot syntax;
            if (historical(item) || !in.text(item.path) || item.path.front() != '/' ||
                !syntax.valid_record(std::string_view(item.path).substr(1)) || !in.text(item.mime) ||
                !in.version(item.parent) || !in.version(item.file) || !item.position.matches(item.file)) return false;
            auto slash = item.path.rfind('/');
            item.mapped = item.path.substr(0, slash ? slash : 1);
            item.replacement = item.path.substr(slash + 1);
            item.base = item.parent;
            return true;
        }
        std::vector<size_t> updated;
        updated.reserve(count);
        size_t previous = 0;
        for (size_t n = 0; n < count; ++n) {
            size_t index, reason, uncertain, path;
            if (!in.word(index) || index <= previous || index > items.size() || !in.word(reason) ||
                reason > (matches.empty() && !versioned ? Delivered : EncodingConflict) ||
                !in.word(uncertain) || uncertain > 1 || !in.word(path) || path > 2) return false;
            auto &item = items[index - 1];
            if (item.reason == Delivered) return false;
            item.reason = static_cast<Reason>(reason);
            item.uncertain = uncertain || item.reason == Unknown;
            item.path.clear();
            // Legacy records carry only a path flag. Flag 2 also saves the probed MIME.
            if ((path && (!in.text(item.path) || item.path.front() != '/')) ||
                (path == 2 && !in.text(item.mime)) || !token(in, item.file) ||
                !token(in, item.parent) || !token(in, item.base)) return false;
            if (item.file.filesystem && !item.position.matches(item.file)) return false;
            updated.push_back(index);
            previous = index;
        }
        // Old frames end after the item list. A relocation adds a single
        // destination and the subset adopting it in this same durable frame.
        if (!in.data.empty()) {
            std::string tag, destination;
            size_t mappings;
            if (plan || !rooted || !in.text(tag, 32) || tag != "relocation/1" ||
                !in.text(destination) || destination.front() != '/' || !in.word(mappings) ||
                !mappings || mappings > count) return false;
            previous = 0;
            for (size_t n = 0; n < mappings; ++n) {
                size_t index;
                if (!in.word(index) || index <= previous || !std::binary_search(updated.begin(), updated.end(), index))
                    return false;
                auto &item = items[index - 1];
                if (item.reason == Delivered || !item.base.filesystem || !item.file.filesystem ||
                    !item.parent.filesystem || item.path.empty()) return false;
                item.mapped = destination;
                item.replacement.clear();
                previous = index;
            }
        }
        return true;
    }

    bool attached() const {
        file_version_t named{};
        return !szpont_lversion(name, &named) && DocumentLaunch::same_object(report_file, named) &&
               report_file.changes == named.changes;
    }

    bool checkpoint(const std::vector<std::string> &args) {
        if (!name) return true;
        Writer out;
        if (!created) {
            out.text(format());
            out.word(literal | (rooted << 1) | (folder << 2));
            out.text(base);
            if (!matches.empty()) out.text(matches);
            else out.word(args.size());
            for (size_t i = 0; matches.empty() && i < args.size(); ++i) {
                out.text(args[i]);
                if (literal_positions || versioned) items[i].position.write_fields(out);
                else if (positioned) {
                    out.word(items[i].position.line);
                    out.word(items[i].position.column);
                }
            }
        }
        size_t count = 0, mappings = 0;
        for (const auto &item : items) {
            if (!created || item.dirty) ++count;
            if (item.remapped) ++mappings;
        }
        if (created && !count) return true;
        out.word(count);
        for (size_t i = 0; i < items.size(); ++i) {
            auto &item = items[i];
            if (created && !item.dirty) continue;
            out.word(i + 1); out.word(item.reason); out.word(item.uncertain);
            out.word(item.path.empty() ? 0 : item.mime.empty() ? 1 : 2);
            if (!item.path.empty()) out.text(item.path);
            if (!item.path.empty() && !item.mime.empty()) out.text(item.mime);
            out.version(item.file); out.version(item.parent); out.version(item.base);
        }
        if (mappings) {
            const auto &root = roots.at(relocate);
            out.text("relocation/1");
            out.text(root.path());
            out.word(mappings);
            for (size_t i = 0; i < items.size(); ++i) if (items[i].remapped) {
                const auto &item = items[i];
                if (!root.matches(args[i], item.path, item.parent, item.file)) {
                    fprintf(stderr, "xdg-open: record %zu changed; relocation not saved\n", i + 1);
                    return false;
                }
                out.word(i + 1);
            }
        }
        file_version_t updated{};
        if (!(created ? attached() && journal.append(out) : journal.create(name, out)) ||
            szpont_lversion(name, &updated) || (created && !DocumentLaunch::same_object(report_file, updated))) {
            fputs("xdg-open: report write unconfirmed; dispatch stopped; inspect --review-report before retrying\n", stderr);
            return false;
        }
        report_file = updated;
        for (auto &item : items) item.dirty = item.remapped = false;
        created = true;
        return true;
    }

    template<class Options>
    int start(Options &options) {
        if (retry || inspect) {
            if (szpont_lversion(name, &report_file) ||
                !journal.load(name, retry || options.apply, [&](Reader &in, bool plan) { return decode(in, plan, options); }) || !attached()) {
                fputs("xdg-open: invalid, inaccessible or busy collection report\n", stderr);
                return DocumentError;
            }
            if (!expected_revision.empty() && revision() != expected_revision) return Conflict;
            created = true;
            options.positioned_list = positioned;
            if (options.review && matches.empty() && !versioned && !(folder && positioned)) return Usage;
            if (!matches.empty() && !folder && (options.replacement || options.export_pending || accept)) {
                fputs("xdg-open: encoded matches require their original source; use --retry-report or regenerate matches\n", stderr);
                return Usage;
            }
            if ((!indices.empty() && *indices.rbegin() > items.size()) || (folder && options.mode != Mode::Open))
                return Usage;
            options.folder = folder;
            // Export resolves only selected roots, after staging the output.
            if (options.export_pending) {
                if (!journal.aliases(report_file)) return Conflict;
                if (relocate && !rooted) {
                    fputs("xdg-open: export relocation requires a rooted report\n", stderr);
                    return Usage;
                }
                return 0;
            }
            if (options.replacement) return repair(options, options.replacement, options.apply);
            if (relocate) {
                if (!rooted) {
                    fputs("xdg-open: relocation requires a collection report with --base-directory\n", stderr);
                    return Usage;
                }
                if (!roots[relocate].prepare(relocate, true)) {
                    perror("xdg-open: relocation directory");
                    return DocumentError;
                }
                options.base_directory = relocate;
                if (inspect) return preview(options.operands);
                return 0;
            }
            if (inspect) {
                printf("%s\tbase=%s\t%s\t%s\n", format(), escaped(base).c_str(), rooted ? "rooted" :
                       literal ? "literal" : "arguments", folder ? "folders" : "documents");
                for (size_t i = 0; i < items.size(); ++i) {
                    const auto &item = items[i];
                    printf("%zu\t%s%s\t%s", i + 1, labels[item.reason],
                           item.uncertain && item.reason != Unknown ? ":unknown-delivery" : "",
                           escaped(options.operands[i]).c_str());
                    show_position(item);
                    if (!item.path.empty()) printf("\tpath=%s", escaped(item.path).c_str());
                    if (!item.mapped.empty()) printf("\tmapped-base=%s", escaped(item.mapped).c_str());
                    show_version("document", item.file);
                    show_version("parent", item.parent);
                    show_version("base", item.base);
                    putchar('\n');
                }
                return fflush(stdout) || ferror(stdout) ? DocumentError : 0;
            }
            if (rooted) {
                options.base_directory = base.c_str();
                return 0;
            }
        } else {
            literal = options.files0_from;
            positioned = options.positioned_list;
            rooted = options.base_directory;
            folder = options.folder;
            literal_positions = folder && positioned && !options.grep;
            char cwd[PATH_MAX];
            if (options.grep) base = "/"; // All SZGREP1 paths are absolute.
            else {
                if (!getcwd(cwd, sizeof(cwd))) return DocumentError;
                base = cwd;
            }
            if (rooted) {
                if (*options.base_directory == '/') base = options.base_directory;
                else base += std::string(base == "/" ? "" : "/") + options.base_directory;
            }
            if (base.size() >= PATH_MAX) return DocumentError;
        }
        options.base_directory = rooted ? base.c_str() : nullptr;
        base_ok = options.root.prepare(base.c_str());
        if (base_ok) identity = options.root.version();
        if (!base_ok) perror("xdg-open: collection base unavailable");
        return 0;
    }

    static bool historical(const Item &item) {
        return item.reason == Delivered || item.reason == Skipped || item.reason == Duplicate || item.reason == Cancel;
    }

    bool select(size_t i, bool retry_unknown) {
        auto &item = items[i];
        if (retry && ((!indices.empty() && !indices.count(i + 1)) || historical(item))) return false;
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

    const OpenCollectionRoot *retry_root(size_t i);
    static const char *conflict(const Item &, const file_version_t &, const file_version_t &, const file_version_t &);
    int preview(const std::vector<std::string> &args) const;
    template<class Options>
    int repair(Options &options, const std::string &path, bool apply);
    bool compatible(const Item &item, const Document &doc, const std::string &expected) const;
    static void write_repair(Writer &out, size_t index, const Document &doc);
    bool capture_mapped(size_t i, const OpenCollectionRoot &root, const Document &doc, bool ready, int error);

    static Reason changed_guard(const Item &item, const file_version_t &root, const Document &doc) {
        auto different = [](const auto &old, const auto &now) {
            return old.filesystem && now.filesystem && !DocumentLaunch::same_object(old, now);
        };
        if (different(item.base, root)) return BaseChanged;
        bool changed = different(item.file, doc.version) || different(item.parent, doc.directory) ||
            (item.file.filesystem && doc.version.filesystem && item.file.changes != doc.version.changes) ||
            (!item.path.empty() && !doc.path.empty() && item.path != doc.path);
        return changed ? Changed : Unsent;
    }

    bool capture(size_t i, const Document &doc, bool ready, int error) {
        auto &item = items[i];
        auto change = changed_guard(item, identity, doc);
        if (change != Unsent && (!accept || !ready)) {
            mark(i, change);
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

#include "OpenReportRelocation.hpp"
#include "OpenReportRepair.hpp"
} // namespace SzpontDesktop::Collection
