#pragma once

#include "XdgApp.hpp"
#include "LegacyText.hpp"
#include "OpenDirectoryExpansion.hpp"
#include <charconv>
#include <cstring>
#include <map>

namespace SzpontDesktop::XdgCli {

class MimeCollectionInput {
    static constexpr size_t max_records = 4096, max_bytes = 512 * 1024;
    using Expansion = Collection::OpenDirectoryExpansion;
    using Identity = std::tuple<unsigned long, unsigned long, unsigned long>;

    struct Entry : Document {
        Entry() : Document("xdg-mime") {}
        const OpenCollectionRoot *base{};
        std::string relative, encoding;

        bool detect(std::string &type) const {
            if (base && !base->matches(relative, path, directory, version))
                return fail("collection base, parent or document changed");
            if (!probe(type)) return false;
            // An explicit, verified interpretation can identify BOM-less UTF-16
            // or extensionless legacy text missed by the bounded MIME probe.
            if (type.empty() && !encoding.empty()) {
                auto name = path.substr(path.rfind('/') + 1);
                type = XdgRegistry::document_type(name);
                if (type.empty() && (name.size() < 8 || strcasecmp(name.c_str() + name.size() - 8, ".desktop")))
                    type = "text/plain";
            }
            return true;
        }

        // Validate explicit encodings once per revision, independent of how
        // many grep hits reference it. Keep a split surrogate pair together.
        bool check_encoding() const {
            if (encoding.empty()) return true;
            if (encoding == "UTF-8") return require_utf8();
            int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
            if (fd < 0) return false;
            struct stat st{};
            file_version_t opened{};
            auto stable = [&] {
                return !fversion(fd, &opened) && DocumentLaunch::same_object(version, opened) &&
                       opened.changes == version.changes;
            };
            bool ok = stable() && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0;
            const bool little = encoding == "UTF-16LE", wide = little || encoding == "UTF-16BE";
            const auto &page = encoding == "Windows-1250" ? LegacyText::windows1250 : LegacyText::iso88592;
            char block[8194];
            memcpy(block, little ? "\xff\xfe" : "\xfe\xff", 2);
            size_t used = 2;
            for (off_t left = st.st_size; ok && left;) {
                ssize_t n = read(fd, block + used, sizeof(block) - used);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0 || n > left) { ok = false; break; }
                left -= n;
                used += n;
                if (left && used < sizeof(block)) continue;
                size_t end = used;
                if (wide) {
                    unsigned char high = block[used - (little ? 1 : 2)];
                    if (left && high >= 0xd8 && high <= 0xdb) end -= 2;
                    ok = Utf16::read_text({block, end}, end, [](unsigned) { return true; });
                } else {
                    for (size_t i = 2; ok && i < end; ++i) ok = page.decode(block[i]) != 0;
                }
                used -= end - 2;
                if (used > 2) memcpy(block + 2, block + end, used - 2);
            }
            ok = ok && stable();
            return !close(fd) && ok && current();
        }
    };

    bool positions{}, named{};
    std::string base_directory;
    OpenCollectionRoot root;
    std::optional<Expansion> expansion;
    file_version_t snapshot{};
    std::vector<Entry> documents;
    struct Interpretation {
        unsigned long revision;
        std::string encoding;
    };
    std::map<Identity, Interpretation> interpretations;

    int fail(size_t number, const char *message, int status = Usage) const {
        fprintf(stderr, "xdg-mime: --%s-from: record %zu: %s\n", positions ? "positions0" : "files0", number, message);
        return status;
    }

    int add(size_t number, const std::string &path, std::string_view metadata, const Expansion::Entry *item = nullptr) {
        Entry doc;
        file_version_t expected{};
        std::string_view encoding;
        if (!metadata.empty() && !DocumentLaunch::position_metadata(metadata, encoding, expected))
            return fail(number, "invalid SZPOS1 encoding or version");
        if (item) {
            doc.base = item->root;
            doc.relative = item->relative;
            doc.operand = item->root->join(item->relative);
            doc.path = item->path;
            doc.directory = item->parent;
            doc.version = item->file;
        } else if (!base_directory.empty()) {
            if (!root.valid_record(path)) return fail(number, "expected a relative path beneath --base-directory (no ..)");
            doc.base = &root;
            doc.relative = path;
            if (!root.snapshot(path, doc.path, doc.directory, doc.version, &doc.operand)) {
                int error = errno;
                if (error == EAGAIN || !root.current()) return fail(number, "project changed", Conflict);
                return fail(number, strerror(error), DocumentError);
            }
        } else {
            // NUL records are literal names, even when they contain URI syntax.
            doc.operand = path;
            char resolved[PATH_MAX];
            if (!realpath(path.c_str(), resolved)) return fail(number, strerror(errno), DocumentError);
            doc.path = resolved;
        }
        doc.parent = doc.path.substr(0, std::max<size_t>(1, doc.path.rfind('/')));
        if (!doc.base && (szpont_lversion(doc.parent.c_str(), &doc.directory) || szpont_lversion(doc.path.c_str(), &doc.version)))
            return fail(number, strerror(errno), DocumentError);
        doc.approved = true;
        if (!metadata.empty()) {
            const auto &v = doc.version;
            if (!DocumentLaunch::same_object(expected, v) || expected.changes != v.changes)
                return fail(number, "stale SZPOS1 document; regenerate the report", Conflict);
            doc.encoding = encoding;
            auto [it, first] = interpretations.emplace(Identity{v.filesystem, v.inode, v.generation},
                                                        Interpretation{v.changes, doc.encoding});
            if (it->second.revision != v.changes) return fail(number, "conflicting SZPOS1 revisions", Conflict);
            if (it->second.encoding != encoding) return fail(number, "conflicting SZPOS1 encodings", Conflict);
            if (first && !doc.check_encoding()) return fail(number, "cannot read document in SZPOS1 encoding", DocumentError);
        }
        if (!doc.detect(doc.mime) || doc.mime.empty()) return fail(number, "unsupported or unreadable document", DocumentError);
        if (positions && doc.mime != "text/plain" && XdgRegistry::document_parent(doc.mime) != "text/plain")
            return fail(number, "position requires a text document", DocumentError);
        const auto &types = XdgRegistry::document_types();
        if (std::find(types.begin(), types.end(), doc.mime) == types.end()) return fail(number, "unsupported MIME type", AssociationError);
        ++counts[doc.mime];
        documents.push_back(std::move(doc));
        return 0;
    }

    int parse(std::string_view input) {
        constexpr auto magic = DocumentLaunch::position_header;
        bool versioned = positions && !input.empty() && !input.front();
        if (versioned) {
            if (input.substr(0, magic.size()) != magic) return fail(1, "invalid SZPOS1 header");
            input.remove_prefix(magic.size());
        }
        auto field = [&]() -> std::string_view {
            auto end = input.find('\0');
            if (end == input.npos) return {};
            auto value = input.substr(0, end);
            input.remove_prefix(end + 1);
            return value;
        };
        auto coordinate = [&] {
            auto value = field();
            if (value.empty()) return false;
            size_t n{};
            auto end = value.data() + value.size();
            auto result = std::from_chars(value.data(), end, n);
            return result.ec == std::errc{} && result.ptr == end && n && n <= LONG_MAX;
        };
        for (size_t i = 1; !input.empty(); ++i) {
            if (i > max_records) return fail(i, "more than 4096 records");
            auto path = field();
            if (path.empty() || path.size() >= PATH_MAX) return fail(i, "empty, oversized or unterminated path");
            if (positions && (!coordinate() || !coordinate())) return fail(i, "invalid or incomplete line/column");
            auto metadata = versioned ? field() : std::string_view{};
            if (versioned && metadata.empty()) return fail(i, "missing SZPOS1 metadata");
            if (expansion) {
                if (!base_directory.empty() && path.front() == '/') return fail(i, "expected relative project path");
                while (path.size() > 1 && path.back() == '/') path.remove_suffix(1);
                expansion->sources.emplace_back(path == "." ? root.path() : std::string(path));
            } else if (int error = add(i, std::string(path), metadata)) return error;
        }
        if (expansion) {
            std::vector<std::string> paths;
            // Absolute input was rejected above for a confined list. Only the
            // pinned project itself (the literal dot record) needs an absolute walk.
            if (!expansion->scan(root, false, paths, max_records, max_bytes))
                return fail(1, "project changed, invalid path or scan limit exceeded", Conflict);
            if (!expansion->issues.empty()) {
                const auto &issue = expansion->issues.front();
                return fail(issue.source + 1, strerror(issue.error), DocumentError);
            }
            for (const auto &item : expansion->documents)
                if (int error = add(item.source + 1, item.relative, {}, &item)) return error;
        }
        return documents.empty() ? fail(1, "empty collection") : 0;
    }

    int read_list(int fd, std::string &data) {
        struct stat st{};
        if (file != "-") {
            if (fstat(fd, &st)) return fail(1, strerror(errno), DocumentError);
            named = S_ISREG(st.st_mode);
            if (named && fversion(fd, &snapshot)) return fail(1, strerror(errno), DocumentError);
        }
        char buffer[8192];
        for (;;) {
            ssize_t n = read(fd, buffer, sizeof(buffer));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return fail(1, strerror(errno), DocumentError);
            if (!n) break;
            if (data.size() + n > max_bytes) return fail(1, "input exceeds 512 KiB");
            data.append(buffer, n);
        }
        file_version_t end{};
        if (named && (static_cast<off_t>(data.size()) != st.st_size || fversion(fd, &end) || memcmp(&snapshot, &end, sizeof(end))))
            return fail(1, "collection changed or incomplete", Conflict);
        return 0;
    }

public:
    std::string file;
    std::map<std::string, size_t> counts;

    bool option(const std::string &arg) {
        auto take = [&](std::string_view prefix, std::string &value) {
            if (!value.empty() || arg.size() <= prefix.size() || arg.compare(0, prefix.size(), prefix)) return false;
            value = arg.substr(prefix.size());
            return true;
        };
        if (take("--positions0-from=", file)) positions = true;
        else if (arg == "--expand-directories" && !expansion) expansion.emplace();
        else return take("--files0-from=", file) || take("--base-directory=", base_directory);
        return true;
    }

    bool valid() const {
        if (expansion && (positions || file.empty())) fputs("xdg-mime: --expand-directories requires --files0-from\n", stderr);
        else if (!base_directory.empty() && file.empty()) fputs("xdg-mime: --base-directory requires a collection\n", stderr);
        else return true;
        return false;
    }

    int load(const XdgRegistry::Version &profile) {
        const char *base = base_directory.empty() ? "." : base_directory.c_str();
        if ((!base_directory.empty() || expansion) && !root.prepare(base, expansion.has_value())) {
            perror("xdg-mime: collection base");
            return DocumentError;
        }
        if (expansion && (!expansion->base_guard.emplace().prepare(base, true) || !root.current() ||
                          !DocumentLaunch::same_object(root.version(), expansion->base_guard->version())))
            return fail(1, "project base changed", Conflict);
        int fd = STDIN_FILENO;
        if (file != "-") {
            do fd = open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY);
            while (fd < 0 && errno == EINTR);
            if (fd < 0) { perror(file.c_str()); return DocumentError; }
        }
        std::string data;
        int status = read_list(fd, data);
        if (file != "-" && close(fd) && !status) return fail(1, strerror(errno), DocumentError);
        if (status) return status;
        if (int error = parse(data)) return error;
        // Bind every reported type, including healthy or skipped entries, to
        // the account snapshot taken before waiting on the producer.
        for (const auto &[mime, count] : counts) {
            auto &version = associations[mime];
            int error = 0;
            XdgRegistry::read_only_default(mime, version, error);
            if (error || !version.require_profile(profile)) return registry_error("xdg-mime", mime, error ? error : EAGAIN);
        }
        return 0;
    }

    XdgRegistry::Versions associations;

    int recheck(bool publishing = false) const {
        for (const auto &doc : documents) {
            std::string type;
            if (!doc.detect(type) || type != doc.mime) {
                doc.fail("collection document or type changed");
                return EAGAIN;
            }
        }
        if (named) {
            file_version_t current{};
            int fd = open(file.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
            bool stale = fd < 0 || fversion(fd, &current) || memcmp(&current, &snapshot, sizeof(current));
            if (fd >= 0 && close(fd)) stale = true;
            if (stale) {
                fputs("xdg-mime: collection list changed or became unreadable\n", stderr);
                return EAGAIN;
            }
        }
        if (!root.current() || (expansion && !expansion->current())) {
            fputs("xdg-mime: collection base or directory tree changed\n", stderr);
            return EAGAIN;
        }
        for (const auto &[mime, expected] : associations) {
            XdgRegistry::Version current;
            int error = 0;
            XdgRegistry::read_only_default(mime, current, error);
            // transact guards the profile revision under lock and can create
            // a missing config directory. Read-only reports must not do so.
            if (error || !current.same_association(expected) || (!publishing && !current.require_profile(expected))) {
                registry_error("xdg-mime", mime, error ? error : EAGAIN);
                return EAGAIN;
            }
        }
        return 0;
    }

};
} // namespace SzpontDesktop::XdgCli
