#pragma once

constexpr char realpath_usage[] =
    "Usage: xdg-realpath --get-backend | [OPTIONS] ([--] PATH... | --files0-from=FILE | --positions0-from=FILE)\n"
    "  -0, --zero, --print0   Terminate paths with NUL (automatic for lists; - reads stdin)\n"
    "  --base-directory=DIR   Resolve relative records beneath DIR without following links\n"
    "  --rebase OLD NEW       Map an absolute OLD prefix or relative records to NEW; OLD may be gone\n"
    "                         Equivalent to --rebase-from=OLD --rebase-to=NEW\n"
    "  --accept-replaced[=N]  Explicitly bind replacements to their current version (one-based record N or all)\n"
    "  --accept-changed       Also accept edits to the same document\n"
    "  --output=FILE          Atomically create the verified list instead of writing stdout\n"
    "  --failed0=FILE         Save rejected records in their original input format for review\n"
    "  --replace              Allow replacing unchanged existing output files, never the input\n"
    "Positions: PATH NUL LINE NUL COLUMN NUL or SZPOS1. Successful positions always carry SZPOS1 versions.\n"
    "Batch diagnostics go to stderr. Rejected records produce a nonzero status. Empty results do not overwrite files.";

namespace realpath_batch {
namespace launch = SzpontDesktop::DocumentLaunch;
using SzpontDesktop::OpenCollectionRoot;
using std::string_view;
constexpr size_t byte_limit = 512 * 1024, record_limit = 4096;

bool positive(string_view text, size_t &value) {
    if (text.empty()) return false;
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end && value && value <= LONG_MAX;
}

struct Options {
    string input, base, old, target, output, failed;
    bool positions{}, zero{}, replace{}, accept{}, changed{};
    size_t index{};
    std::vector<string> paths;

    bool parse(int argc, char **argv) {
        bool options = true;
        for (int i = 1; i < argc; ++i) {
            string arg = argv[i];
            if (!options || arg.empty() || arg.front() != '-') { paths.push_back(arg); continue; }
            if (arg == "--") { options = false; continue; }
            auto key = arg.substr(0, arg.find('='));
            auto take = [&](string &out) {
                if (!out.empty()) return false;
                if (arg != key) out = arg.substr(key.size() + 1);
                else if (++i < argc) out = argv[i];
                return !out.empty();
            };
            if (arg == "-0" || arg == "--zero" || arg == "--print0") zero = true;
            else if (key == "--files0-from" || key == "--positions0-from") {
                if (!take(input)) return false;
                positions = key == "--positions0-from";
                zero = true;
            } else if (key == "--base-directory") {
                if (!take(base)) return false;
            } else if (arg == "--rebase") {
                if (!old.empty() || !target.empty() || i + 2 >= argc) return false;
                old = argv[++i]; target = argv[++i];
                if (old.empty() || target.empty()) return false;
            } else if (key == "--rebase-from") {
                if (!take(old)) return false;
            } else if (key == "--rebase-to") {
                if (!take(target)) return false;
            } else if (key == "--output") {
                if (!take(output)) return false;
            } else if (key == "--failed0" || key == "--remaining0") {
                if (!take(failed) || failed == "-") return false;
            } else if (key == "--accept-replaced") {
                if (accept || (arg != key && !positive(string_view(arg).substr(key.size() + 1), index))) return false;
                accept = true;
            } else if (arg == "--accept-changed") changed = true;
            else if (arg == "--replace") replace = true;
            else return false;
        }
        if (output == "-") output.clear();
        if (input.empty() == paths.empty() || paths.size() > record_limit ||
            (replace && output.empty() && failed.empty()) || (changed && !positions)) return false;
        if (old.empty() != target.empty() || (!old.empty() && !base.empty())) return false;
        if (!old.empty()) {
            old = strip_slash(old);
            if (old.front() != '/' || old.size() >= PATH_MAX || old.find("//") != old.npos ||
                (old + '/').find("/../") != old.npos || (old + '/').find("/./") != old.npos) return false;
            base = target;
        }
        return !accept || positions || !old.empty();
    }
};

struct Destination {
    string path, temp;
    OpenCollectionRoot parent;
    Descriptor dir{-1};
    file_version_t before{}, staged{};

    ~Destination() {
        if (staged.filesystem) szpont_publish_file(temp.c_str(), nullptr, 0, &staged, nullptr);
    }

    bool prepare(const string &name, bool replace) {
        if (name.empty()) return true;
        auto slash = name.rfind('/');
        string leaf = name.substr(slash + 1);
        if (leaf.empty() || leaf == "." || leaf == "..") { errno = EINVAL; return false; }
        if (!parent.prepare(slash == name.npos ? "." : name.substr(0, slash + 1).c_str())) return false;
        path = parent.join(leaf);
        dir.fd = open(parent.path().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        file_version_t held{};
        if (dir.fd < 0 || fversion(dir.fd, &held)) return false;
        if (!same(held, parent.version(), false)) { errno = EAGAIN; return false; }
        if (szpont_lversion(path.c_str(), &before)) return errno == ENOENT;
        struct stat st{};
        if (!replace) { errno = EEXIST; return false; }
        if (lstat(path.c_str(), &st)) return false;
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1) { errno = EINVAL; return false; }
        return true;
    }

    int stage(const string &data) {
        if (path.empty() || data.empty()) return 0;
        temp = parent.join(".xdg-realpath.XXXXXX");
        file_version_t token{};
        if (int error = stage_image(data, temp, token)) return error;
        staged = token;
        return 0;
    }

    int publish(unsigned long epoch) {
        file_version_t live{};
        if (!parent.current() || fversion(dir.fd, &live) || !same(live, parent.version(), false)) return EAGAIN;
        if (szpont_publish_sibling(temp.c_str(), path.c_str(), &staged,
                                  before.filesystem ? &before : nullptr, &live, epoch)) return errno;
        staged = {};
        return sync_fd(dir.fd);
    }
};

struct Record {
    string path, coordinates, encoding;
    file_version_t expected{};
    string_view original;
};

struct Snapshot {
    string operand, resolved;
    file_version_t parent{}, file{};

    bool load(const OpenCollectionRoot &base, bool documents) {
        if (!base.path().empty()) {
            if (!base.snapshot(operand, resolved, parent, file)) return false;
        } else {
            char path[PATH_MAX];
            if (!realpath(operand.c_str(), path)) return false;
            resolved = path;
            if (szpont_lversion(parent_of(resolved).c_str(), &parent) || szpont_lversion(path, &file)) return false;
        }
        if (!documents) return true;
        struct stat st{};
        if (lstat(resolved.c_str(), &st)) return false;
        if (!S_ISREG(st.st_mode)) { errno = EINVAL; return false; }
        return !access(resolved.c_str(), R_OK);
    }

    bool current(const OpenCollectionRoot &base, bool documents) const {
        Snapshot live;
        live.operand = operand;
        return live.load(base, documents) && resolved == live.resolved &&
               same(parent, live.parent, false) && same(file, live.file);
    }
};

struct Batch : Options {
    OpenCollectionRoot root, source, list_parent;
    Destination result, review;
    file_version_t manifest{};
    string bytes, good, bad;
    std::vector<Record> records;
    std::vector<Snapshot> verified, originals;
    bool versioned{}, rejected{}, collision{};

    int error(const string &what, int code) const {
        fprintf(stderr, "xdg-realpath: %s: %s\n", what.c_str(), strerror(code));
        return XDG_OPERATION_FAILED;
    }

    bool read_list() {
        auto slash = input.rfind('/');
        if (input != "-" && !list_parent.prepare(slash == input.npos ? "." : input.substr(0, slash + 1).c_str()))
            return false;
        Descriptor in{input == "-" ? STDIN_FILENO : open(input.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
        if (in.fd < 0) return false;
        struct stat st{};
        if (fstat(in.fd, &st)) return false;
        if (input != "-" && !S_ISREG(st.st_mode)) { errno = EINVAL; return false; }
        if (S_ISREG(st.st_mode) && fversion(in.fd, &manifest)) return false;
        char block[8192];
        for (;;) {
            ssize_t n = read(in.fd, block, sizeof(block));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return false;
            if (!n) break;
            if (bytes.size() + n > byte_limit) { errno = EFBIG; return false; }
            bytes.append(block, n);
        }
        if (input == "-") in.fd = -1;
        else if (size_t(st.st_size) != bytes.size()) { errno = EAGAIN; return false; }
        return true;
    }

    bool parse_list() {
        string_view rest(bytes);
        constexpr auto magic = launch::position_header;
        versioned = positions && rest.substr(0, magic.size()) == magic;
        if (versioned) rest.remove_prefix(magic.size());
        auto field = [&]() -> string_view {
            auto end = rest.find('\0');
            if (end == rest.npos) return {};
            auto value = rest.substr(0, end);
            rest.remove_prefix(end + 1);
            return value;
        };
        while (!rest.empty()) {
            if (records.size() == record_limit) return false;
            auto start = rest;
            Record r;
            r.path = field();
            if (r.path.empty() || r.path.size() >= PATH_MAX) return false;
            if (positions) {
                auto coords = rest;
                size_t value{};
                if (!positive(field(), value) || !positive(field(), value)) return false;
                r.coordinates = coords.substr(0, coords.size() - rest.size());
                string_view encoding;
                if (versioned && !launch::position_metadata(field(), encoding, r.expected)) return false;
                r.encoding = encoding;
            }
            r.original = start.substr(0, start.size() - rest.size());
            records.push_back(std::move(r));
        }
        return !records.empty();
    }

    void reject(size_t n, const Record &r, const char *reason, int code = 0) {
        rejected = true;
        fprintf(stderr, "xdg-realpath: record %zu: %s%s%s: %s\n", n, reason, code ? ": " : "",
                code ? strerror(code) : "", r.path.c_str());
        if (failed.empty()) return;
        if (versioned && bad.empty()) bad.append(launch::position_header);
        if (input.empty()) bad.append(r.path).push_back('\0');
        else bad.append(r.original);
    }

    void resolve(size_t n, const Record &r) {
        Snapshot doc;
        doc.operand = r.path;
        if (!old.empty() && !r.path.empty() && r.path.front() == '/') {
            if (!contains(old, r.path) || old == r.path) return reject(n, r, "outside old base");
            doc.operand.erase(0, old.size() + (old != "/"));
        }
        if (!base.empty() && !root.valid_record(doc.operand)) return reject(n, r, "outside base or invalid path");
        // Protect rejected names too: creating a report at a missing document's
        // path would turn that report into a candidate on the next retry.
        if (!output.empty() || !failed.empty()) {
            auto protect = [&](const string &path) {
                auto slash = path.rfind('/');
                char parent[PATH_MAX];
                if (!realpath(slash == path.npos ? "." : path.substr(0, slash + 1).c_str(), parent)) return;
                string name = parent;
                if (name != "/") name += '/';
                name += path.substr(slash + 1);
                if (name == result.path || name == review.path) collision = true;
            };
            protect(base.empty() ? doc.operand : root.join(doc.operand));
            if (!source.path().empty()) protect(source.join(doc.operand));
        }
        if (!doc.load(root, !input.empty())) {
            int code = errno;
            return reject(n, r, code == ELOOP && !base.empty() ? "outside base or symbolic link" :
                          code == EAGAIN ? "concurrent change" : "unavailable", code);
        }
        auto expected = r.expected;
        // A surviving source can also prove identity for unversioned lists.
        if (!expected.filesystem && !source.path().empty()) {
            Snapshot prior;
            prior.operand = doc.operand;
            if (prior.load(source, !input.empty())) {
                expected = prior.file;
                originals.push_back(std::move(prior));
            } else if (errno != ENOENT) return reject(n, r, "unavailable source", errno);
        }
        if (expected.filesystem && !same(expected, doc.file)) {
            bool replaced = !same(expected, doc.file, false);
            if (replaced ? !(accept && (!index || index == n)) : !changed)
                return reject(n, r, replaced ? "replaced" : "changed revision");
            fprintf(stderr, "xdg-realpath: record %zu: explicitly accepted %s\n", n, replaced ? "replacement" : "edit");
        }
        if (positions && good.empty()) good.append(launch::position_header);
        good.append(doc.resolved).push_back(zero ? '\0' : '\n');
        if (positions) {
            good.append(r.coordinates).append(r.encoding).push_back(':');
            auto &v = doc.file;
            for (auto word : {v.filesystem, v.inode, v.generation, v.changes}) launch::append_word(good, word);
            good.push_back('\0');
        }
        verified.push_back(std::move(doc));
    }

    bool current() const {
        file_version_t live{};
        if (manifest.filesystem && ((input == "-" ? fversion(STDIN_FILENO, &live) : szpont_lversion(input.c_str(), &live)) ||
                                    !same(manifest, live))) return false;
        if (!root.current() || !source.current() || !list_parent.current()) return false;
        if (!old.empty() && source.path().empty()) {
            struct stat st{};
            if (!lstat(old.c_str(), &st) || errno != ENOENT) return false;
        }
        for (const auto &doc : verified) if (!doc.current(root, !input.empty())) return false;
        for (const auto &doc : originals) if (!doc.current(source, !input.empty())) return false;
        return true;
    }

    int run() {
        if (!base.empty() && !root.prepare(base.c_str())) return error(base, errno);
        if (!old.empty() && !source.prepare(old.c_str(), true) && errno != ENOENT) return error(old, errno);
        if (!result.prepare(output, replace)) return error(output, errno);
        if (!review.prepare(failed, replace)) return error(failed, errno);
        if (!output.empty() && result.path == review.path) return error(output, EINVAL);
        if (!input.empty()) {
            if (!read_list()) return error(input, errno);
            if (!parse_list()) {
                fprintf(stderr, "xdg-realpath: invalid or incomplete list at record %zu\n", records.size() + 1);
                return XDG_SYNTAX;
            }
        } else for (auto &path : paths) records.emplace_back().path = std::move(path);
        if (index > records.size()) return XDG_SYNTAX;
        for (size_t i = 0; i < records.size(); ++i) {
            resolve(i + 1, records[i]);
            if (collision) return error("output names a listed document", EINVAL);
            if (good.size() > byte_limit || bad.size() > byte_limit) return error("list exceeds 512 KiB", EFBIG);
        }
        for (auto dest : {&result, &review}) {
            auto aliases = [&](const Snapshot &s) { return same(s.file, dest->before, false); };
            if (same(manifest, dest->before, false) || std::any_of(verified.begin(), verified.end(), aliases) ||
                std::any_of(originals.begin(), originals.end(), aliases)) return error(dest->path + " aliases input", EINVAL);
        }
        if (int rc = result.stage(good)) return error(output, rc);
        if (int rc = review.stage(bad)) return error(failed, rc);
        // Publish the retry list first. Each rename changes the epoch, so
        // validate all names again before committing the verified stream.
        for (auto dest : {&review, &result}) {
            if (dest == &review ? bad.empty() : good.empty()) continue;
            auto epoch = szpont_tree_epoch();
            if (!current() || epoch != szpont_tree_epoch()) return error("input or directory changed", EAGAIN);
            if (dest->path.empty()) {
                if (fwrite(good.data(), 1, good.size(), stdout) != good.size() || fflush(stdout)) return error("stdout", EIO);
            } else if (int rc = dest->publish(epoch)) return error(dest->path, rc);
        }
        return rejected ? XDG_FILE_MISSING : 0;
    }
};
} // namespace realpath_batch

int canonicalize(int argc, char **argv) {
    // Preserve xdg-utils' interleaved backend queries and stdout diagnostics
    // for plain argv calls, including paths on filesystems without versions.
    bool plain = true;
    for (int i = 1; i < argc && strcmp(argv[i], "--"); ++i)
        if (argv[i][0] == '-' && strcmp(argv[i], XDG_BACKEND_OPTION)) plain = false;
    if (plain) {
        bool options = true;
        int status = 0;
        for (int i = 1; i < argc; ++i) {
            if (options && !strcmp(argv[i], "--")) { options = false; continue; }
            char path[PATH_MAX];
            if (options && !strcmp(argv[i], XDG_BACKEND_OPTION)) puts("libc");
            else if (realpath(argv[i], path)) puts(path);
            else {
                printf("xdg-realpath: %s: %s\n", argv[i], strerror(errno));
                status = XDG_FILE_MISSING;
            }
        }
        return fflush(stdout) || ferror(stdout) ? XDG_OPERATION_FAILED : status;
    }
    realpath_batch::Batch batch;
    if (!batch.parse(argc, argv)) {
        fprintf(stderr, "%s\n", realpath_usage);
        return XDG_SYNTAX;
    }
    return batch.run();
}
